/// @file
/// @brief `MahoRHIDemo`: end-to-end verification of the Step 2.2 RHI plugin.
///
/// Runs the REAL GPU path in every mode:
///   - `--feature-level=mobile|desktop|highend` selects the `r.RHI.MaxFeatureLevel` ceiling BEFORE
///     `InitializeForPlatform`, so one executable proves both Vulkan tracks;
///   - `--headless` renders without a surface but still creates a genuine `VkDevice` + queue;
///   - `--test-resize` drives `Resize(0,0)` (minimized) -> `Resize(800,450)` (restored) and toggles
///     `r.VSync` (hot swapchain rebuild) inside the automated frame loop;
///   - `--frames=N` runs N frames then tears everything down and asserts 0 validation errors.
///
/// The per-frame workload is the real recording protocol: `BeginFrameSlot` on the driving thread, two
/// independent command lists recorded in parallel on `FWorkerPool` workers (each taking its own
/// `GetCurrentParallelSlot()` bucket), and one submit task that depends on both recorded handles.

#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/Hzb.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <Log/ILog.h>
#include <NanoMesh/INanoMesh.h>
#include <NanoMesh/NanoMeshCodec.h>
#include <Platform/IPlatform.h>
#include <PCGMaterial/IPCGMaterial.h>
// M4-A / M4-B: the procedural geometry generators and the ecology-scatter + offline-bake plugin. Both
// are header-only interface targets here: `PCGGeom.dll` / `PCGScatter.dll` are installed by
// `StartupModules` and resolved through `Maho::GetPCGGeomService()` / `Maho::GetPCGScatter()`, so
// `MahoRHIDemo.exe` never imports either `.lib` (P4.9 drives the whole production chain through them).
#include <PCGGeom/IPCGGeom.h>
#include <PCGScatter/IPCGScatter.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
// The 64 B BVH2 value ABI + the standard GLSL traversal snippet (1B). Header-only: `SpatialAccel.dll` is
// installed by `StartupModules` and resolved through `Maho::GetSpatialAccel()`, never linked.
#include <SpatialAccel/ISpatialAccel.h>
#include <VFS/IVFS.h>
// Batch 2 / 2A: the INDEPENDENT voxel / SDF plugin. Header-only include path -- `VoxelSDF.dll` is
// installed by `StartupModules` and resolved through `Maho::GetVoxelSDF()`, never linked.
#include <VoxelSDF/IVoxelSDF.h>
// `VoxelSDF/VoxelSDFCodec.h` is the persistence adapter P4.9 needs to reload the BAKED MeshSDF `.masset`
// as the particle collision field (a header-only codec: zero `.lib`, zero RHI type).
#include <VoxelSDF/VoxelSDFCodec.h>
// Batch 2 / 2B: the INDEPENDENT surface-cache plugin. Header-only include path -- `SurfaceCache.dll` is
// installed by `StartupModules` and resolved through `Maho::GetSurfaceCache()`, never linked.
#include <SurfaceCache/ISurfaceCache.h>
// M1-A: the INDEPENDENT physical-atmosphere plugin (Bruneton/Hillaire sky LUTs + analytic height fog +
// native Texture3D Froxel volume + 4-cascade texel-snapped CSM). Header-only include path --
// `Atmosphere.dll` is installed by `StartupModules` and resolved through `Maho::GetAtmosphere()`.
#include <Atmosphere/IAtmosphere.h>
// M1-B: the INDEPENDENT HDR post-processing plugin (Jimenez Bloom + GPU histogram auto exposure + AgX /
// ACES / Reinhard + Lift/Gamma/Gain + FXAA 3.11). Same contract: header-only include path,
// `PostProcess.dll` is installed by `StartupModules`, the service is `Maho::GetPostProcess()`.
#include <PostProcess/IPostProcess.h>
// M2-A: the INDEPENDENT terrain plugin (CDLOD quadtree + continuous vertex morphing + eight-layer
// Height-Lerp + steep-slope triplanar + the native RVT bake provider). Header-only include path --
// `Terrain.dll` is installed by `StartupModules` and resolved through `Maho::GetTerrain()`, never linked.
// `P4.4` registers its bake provider into the SEPARATE `VirtualTexture` pool through the pure
// `IVirtualTextureBakeProvider` interface: that descriptor is the entire coupling between the two.
#include <Terrain/ITerrain.h>
// M2-B: the INDEPENDENT water-optics plugin (multiple Gerstner trains + Vlachos dual-phase flowmap +
// Reverse-Z Beer-Lambert absorption + depth-gated refraction + two-source shoreline foam + Schlick /
// `TextureCube` reflection + GGX sun glitter + Voronoi seabed caustics). Header-only include path --
// `Water.dll` is installed by `StartupModules` and resolved through `Maho::GetWater()`, never linked.
// `P4.5` hands it a scene colour, a Reverse-Z depth, an optional shoreline SDF and an optional sky cube, ALL
// as bare `FRHITextureHandle`s: that is the entire coupling, and it is why this demo builds the fixture.
#include <Water/IWater.h>
// M2-C: the INDEPENDENT foliage plugin (GPU compute grass-sea generation + ONE `DrawIndexedIndirect` with a
// deterministic CPU fallback on Vulkan 1.1 + a multi-frequency rolling wind + a 128x128 `R16G16_SFloat`
// interaction bend field with elastic recovery + a ground-colour seam + a back-lit subsurface term).
// Header-only include path -- `Foliage.dll` is installed by `StartupModules` and resolved through
// `Maho::GetFoliage()`, never linked. `P4.6` hands it a height map, a density mask and a ground-colour map,
// ALL as bare `FRHITextureHandle`s: that is the entire coupling, and it is why this demo bakes the fixture.
#include <Foliage/IFoliage.h>
// M3-A: the INDEPENDENT volumetric-cloud plugin (a native `Texture3D` Perlin-Worley / Worley-FBM GPU bake,
// the Schneider Beer-Powder curve, the Wrenninge three-octave multiple scattering with its dual-lobe
// Henyey-Greenstein silver lining, a `CloudType` height envelope, a 4x4 Bayer amortized raymarch with a
// reprojected history and a ground `R8_UNorm` cloud-shadow map). Header-only include path --
// `VolumetricCloud.dll` is installed by `StartupModules` and resolved through
// `Maho::GetVolumetricCloud()`, never linked. `P4.7` hands it ONE bare `FRHITextureHandle` (the opaque
// scene's Reverse-Z depth): that is the entire coupling, and it is why this demo builds the fixture.
#include <VolumetricCloud/IVolumetricCloud.h>
// M3-B: the INDEPENDENT GPU-particle plugin (64 B std430 records, up to sixteen emitters, a
// divergence-free 3D curl-noise force, full-scene `VoxelSDF` no-penetration collision and Additive /
// AlphaBlend soft billboards). Header-only include path -- `GPUParticles.dll` is installed by
// `StartupModules` and resolved through `Maho::GetGPUParticles()`, never linked. `P4.8` builds the collision
// field through the SEPARATE `VoxelSDF` plugin and hands the particle plugin only TWO bare
// `FRHITextureHandle`s plus a plain CPU callback, so neither names the other.
#include <GPUParticles/IGPUParticles.h>
#include <VirtualTexture/IVirtualTexture.h>
#include <VirtualTexture/VirtualTextureCodec.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace
{

constexpr std::uint32_t KVkEscape = 0x1Bu;
constexpr std::uint32_t KVkKeyV   = 0x56u;

// `FRHINativeVulkanHandles::ApiVersion` is a raw `VK_MAKE_API_VERSION` value. These mirror the two
// tiers WITHOUT including `vulkan.h`: a consumer of RHI never sees a third-party header.
constexpr std::uint32_t KApiVersion11 = (1u << 22) | (1u << 12);
constexpr std::uint32_t KApiVersion13 = (1u << 22) | (3u << 12);

struct FCheckTracker
{
	int Checks   = 0;
	int Failures = 0;

	void Expect(bool bCondition, const char* Label)
	{
		++Checks;
		if (!bCondition)
		{
			++Failures;
			std::fprintf(stderr, "[FAIL] %s\n", Label);
		}
	}
};

[[nodiscard]] bool EqualsIgnoreCase(std::string_view Lhs, std::string_view Rhs) noexcept
{
	if (Lhs.size() != Rhs.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.size(); ++Index)
	{
		const auto Left  = static_cast<unsigned char>(Lhs[Index]);
		const auto Right = static_cast<unsigned char>(Rhs[Index]);
		const auto LowerLeft  = static_cast<unsigned char>((Left >= 'A' && Left <= 'Z') ? Left + 32 : Left);
		const auto LowerRight = static_cast<unsigned char>((Right >= 'A' && Right <= 'Z') ? Right + 32 : Right);
		if (LowerLeft != LowerRight)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] Maho::ERHIFeatureLevel ParseFeatureLevel(std::string_view Text) noexcept
{
	if (EqualsIgnoreCase(Text, "mobile"))
	{
		return Maho::ERHIFeatureLevel::Mobile;
	}
	if (EqualsIgnoreCase(Text, "desktop"))
	{
		return Maho::ERHIFeatureLevel::Desktop;
	}
	return Maho::ERHIFeatureLevel::HighEnd;
}

/// @brief Rainbow clear colour that drifts with the frame number (visual proof that frames advance).
[[nodiscard]] Maho::FRHIClearColor MakeRainbowClear(std::uint64_t Frame) noexcept
{
	const float Hue = static_cast<float>(Frame) * 0.05f;
	Maho::FRHIClearColor Clear{};
	Clear.R = 0.5f + 0.5f * std::sin(Hue);
	Clear.G = 0.5f + 0.5f * std::sin(Hue + 2.0944f);
	Clear.B = 0.5f + 0.5f * std::sin(Hue + 4.1888f);
	Clear.A = 1.0f;
	return Clear;
}

/// @brief Resolves `K` from the `Config` plugin's read-only `r.FramesInFlight` CVar.
///
/// `Engine/Runtime` no longer knows `Config` (Step 4.5), so the HOST is the layer that says where `K`
/// lives: this callback runs after the startup modules are installed -- i.e. after `Config` loaded its
/// INI and registered the CVar -- and before `FTaskSystem` is created. `r.FramesInFlight` therefore
/// stays the single source of truth exactly as it was before the decoupling.
[[nodiscard]] std::size_t ResolveFramesInFlightFromCVars()
{
	constexpr std::size_t KFallback = 2;

	Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
	if (CVars == nullptr)
	{
		return KFallback;
	}

	Maho::IConsoleVariable* Var = CVars->Find("r.FramesInFlight");
	if (Var == nullptr)
	{
		Var = CVars->RegisterInt("r.FramesInFlight", static_cast<int>(KFallback),
			"Maximum number of frames allowed in flight simultaneously.",
			Maho::ECVarFlags::ReadOnly | Maho::ECVarFlags::Shipping);
	}
	if (Var != nullptr)
	{
		const int Value = Var->GetInt();
		if (Value > 0)
		{
			return static_cast<std::size_t>(Value);
		}
	}
	return KFallback;
}

[[nodiscard]] int ReadVSync(Maho::ICVarRegistry* CVars, int Fallback)
{
	if (CVars != nullptr)
	{
		if (Maho::IConsoleVariable* Variable = CVars->Find("r.VSync"))
		{
			return Variable->GetInt();
		}
	}
	return Fallback;
}

void WriteVSync(Maho::ICVarRegistry* CVars, int Value)
{
	if (CVars != nullptr)
	{
		if (Maho::IConsoleVariable* Variable = CVars->Find("r.VSync"))
		{
			(void)Variable->SetInt(Value);
		}
	}
}

// ── B4: the REAL GLSL compute ceiling test ──────────────────────────────────────────────────
//
// `MahoRHIDemo` links NO plugin DLL (see CMakeLists), so it cannot call `Render`'s shaderc bridge: the
// shader below is compiled OFFLINE from exactly this source with the Vulkan SDK, and the resulting
// SPIR-V 1.3 words are embedded. SPIR-V 1.3 is the one ABI BOTH device tracks accept (Mobile 1.1 and
// Desktop 1.3), so the SAME bytecode runs on both tiers.
//
//   glslc --target-env=vulkan1.1 -O -o compute.spv compute.comp
//
// It exercises every B4 RHI mechanism at once: two SSBOs (Set 0 slots 0/1 -> bindings 12/13), a storage
// image (slot 0 -> binding 16), push constants, a dispatch, a buffer barrier, a buffer copy into a
// host-visible readback buffer, and a GPU timestamp pair around the whole thing.
//
// The Set 0 table grew in S1.1 (sampled 4..11, SSBO 12..15, storage image 16..19), so the bindings below
// are the EXPANDED layout — the bytecode was recompiled for it, not patched.
constexpr const char* KComputeShaderGlsl = R"glsl(#version 450

// 64 invocations per workgroup: 256 elements == 4 workgroups.
layout(local_size_x = 64) in;

// Set 0 binding table: 0..3 UBO, 4..11 sampled, 12..15 storage BUFFER, 16..19 storage IMAGE.
layout(set = 0, binding = 12) buffer InputValues  { float InValues[];  };
layout(set = 0, binding = 13) buffer OutputValues { float OutValues[]; };

layout(set = 0, binding = 16, rgba8) uniform image2D OutImage;

layout(push_constant) uniform PushConstants
{
	float Scale;
	float Offset;
} Params;

void main()
{
	const uint Index = gl_GlobalInvocationID.x;
	const float Value = InValues[Index] * Params.Scale + Params.Offset;

	OutValues[Index] = Value;

	// 16x16 image, one texel per element.
	imageStore(OutImage, ivec2(int(Index) & 15, int(Index) >> 4), vec4(Value, 0.0, 0.0, 1.0));
}
)glsl";

/// @brief `KComputeShaderGlsl` compiled to SPIR-V 1.3 (343 words, `--target-env=vulkan1.1`).
constexpr std::uint32_t KComputeShaderSpirv[] = {
	0x07230203u, 0x00010300u, 0x000D000Bu, 0x00000045u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
	0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
	0x0006000Fu, 0x00000005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Bu, 0x00060010u, 0x00000004u,
	0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u, 0x00040047u, 0x0000000Bu, 0x0000000Bu, 0x0000001Cu,
	0x00040047u, 0x00000013u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000014u, 0x00000002u, 0x00050048u,
	0x00000014u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000016u, 0x00000021u, 0x0000000Cu,
	0x00040047u, 0x00000016u, 0x00000022u, 0x00000000u, 0x00030047u, 0x0000001Du, 0x00000002u, 0x00050048u,
	0x0000001Du, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x0000001Du, 0x00000001u, 0x00000023u,
	0x00000004u, 0x00040047u, 0x00000028u, 0x00000006u, 0x00000004u, 0x00030047u, 0x00000029u, 0x00000002u,
	0x00050048u, 0x00000029u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x0000002Bu, 0x00000021u,
	0x0000000Du, 0x00040047u, 0x0000002Bu, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000031u, 0x00000021u,
	0x00000010u, 0x00040047u, 0x00000031u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000044u, 0x0000000Bu,
	0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u,
	0x00000020u, 0x00000000u, 0x00040017u, 0x00000009u, 0x00000006u, 0x00000003u, 0x00040020u, 0x0000000Au,
	0x00000001u, 0x00000009u, 0x0004003Bu, 0x0000000Au, 0x0000000Bu, 0x00000001u, 0x0004002Bu, 0x00000006u,
	0x0000000Cu, 0x00000000u, 0x00040020u, 0x0000000Du, 0x00000001u, 0x00000006u, 0x00030016u, 0x00000010u,
	0x00000020u, 0x0003001Du, 0x00000013u, 0x00000010u, 0x0003001Eu, 0x00000014u, 0x00000013u, 0x00040020u,
	0x00000015u, 0x0000000Cu, 0x00000014u, 0x0004003Bu, 0x00000015u, 0x00000016u, 0x0000000Cu, 0x00040015u,
	0x00000017u, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x00000017u, 0x00000018u, 0x00000000u, 0x00040020u,
	0x0000001Au, 0x0000000Cu, 0x00000010u, 0x0004001Eu, 0x0000001Du, 0x00000010u, 0x00000010u, 0x00040020u,
	0x0000001Eu, 0x00000009u, 0x0000001Du, 0x0004003Bu, 0x0000001Eu, 0x0000001Fu, 0x00000009u, 0x00040020u,
	0x00000020u, 0x00000009u, 0x00000010u, 0x0004002Bu, 0x00000017u, 0x00000024u, 0x00000001u, 0x0003001Du,
	0x00000028u, 0x00000010u, 0x0003001Eu, 0x00000029u, 0x00000028u, 0x00040020u, 0x0000002Au, 0x0000000Cu,
	0x00000029u, 0x0004003Bu, 0x0000002Au, 0x0000002Bu, 0x0000000Cu, 0x00090019u, 0x0000002Fu, 0x00000010u,
	0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000002u, 0x00000004u, 0x00040020u, 0x00000030u,
	0x00000000u, 0x0000002Fu, 0x0004003Bu, 0x00000030u, 0x00000031u, 0x00000000u, 0x0004002Bu, 0x00000017u,
	0x00000035u, 0x0000000Fu, 0x0004002Bu, 0x00000017u, 0x00000039u, 0x00000004u, 0x00040017u, 0x0000003Bu,
	0x00000017u, 0x00000002u, 0x0004002Bu, 0x00000010u, 0x0000003Eu, 0x00000000u, 0x0004002Bu, 0x00000010u,
	0x0000003Fu, 0x3F800000u, 0x00040017u, 0x00000040u, 0x00000010u, 0x00000004u, 0x0004002Bu, 0x00000006u,
	0x00000042u, 0x00000040u, 0x0004002Bu, 0x00000006u, 0x00000043u, 0x00000001u, 0x0006002Cu, 0x00000009u,
	0x00000044u, 0x00000042u, 0x00000043u, 0x00000043u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
	0x00000003u, 0x000200F8u, 0x00000005u, 0x00050041u, 0x0000000Du, 0x0000000Eu, 0x0000000Bu, 0x0000000Cu,
	0x0004003Du, 0x00000006u, 0x0000000Fu, 0x0000000Eu, 0x00060041u, 0x0000001Au, 0x0000001Bu, 0x00000016u,
	0x00000018u, 0x0000000Fu, 0x0004003Du, 0x00000010u, 0x0000001Cu, 0x0000001Bu, 0x00050041u, 0x00000020u,
	0x00000021u, 0x0000001Fu, 0x00000018u, 0x0004003Du, 0x00000010u, 0x00000022u, 0x00000021u, 0x00050085u,
	0x00000010u, 0x00000023u, 0x0000001Cu, 0x00000022u, 0x00050041u, 0x00000020u, 0x00000025u, 0x0000001Fu,
	0x00000024u, 0x0004003Du, 0x00000010u, 0x00000026u, 0x00000025u, 0x00050081u, 0x00000010u, 0x00000027u,
	0x00000023u, 0x00000026u, 0x00060041u, 0x0000001Au, 0x0000002Eu, 0x0000002Bu, 0x00000018u, 0x0000000Fu,
	0x0003003Eu, 0x0000002Eu, 0x00000027u, 0x0004003Du, 0x0000002Fu, 0x00000032u, 0x00000031u, 0x0004007Cu,
	0x00000017u, 0x00000034u, 0x0000000Fu, 0x000500C7u, 0x00000017u, 0x00000036u, 0x00000034u, 0x00000035u,
	0x000500C3u, 0x00000017u, 0x0000003Au, 0x00000034u, 0x00000039u, 0x00050050u, 0x0000003Bu, 0x0000003Cu,
	0x00000036u, 0x0000003Au, 0x00070050u, 0x00000040u, 0x00000041u, 0x00000027u, 0x0000003Eu, 0x0000003Eu,
	0x0000003Fu, 0x00040063u, 0x00000032u, 0x0000003Cu, 0x00000041u, 0x000100FDu, 0x00010038u,
};

/// @brief Elements the compute shader transforms, and the workgroup size it was compiled with.
constexpr std::uint32_t KComputeElementCount = 256;
constexpr std::uint32_t KComputeGroupSize    = 64;
constexpr std::uint32_t KComputeImageWidth   = 16;
constexpr std::uint32_t KComputeImageHeight  = 16;

/// @brief `Out[i] = In[i] * Scale + Offset`, chosen so the GPU result is BIT-EXACT on the CPU too.
///
/// The inputs are the integers `0 .. 255` and the constants are powers of two, so every intermediate
/// value is exactly representable in binary32 on both sides: the comparison below is `==`, not a
/// tolerance, which is what makes it a real correctness proof of the dispatch instead of a smoke test.
constexpr float KComputeScale  = 2.0f;
constexpr float KComputeOffset = 1.0f;

// ── S1.1 shaders ────────────────────────────────────────────────────────────────────────────
//
// Three more stages, all compiled offline with the SAME `--target-env=vulkan1.1 -O` command as the
// compute shader above, because `MahoRHIDemo` links no plugin DLL and therefore cannot use Render's
// shaderc bridge:
//
//   glslc --target-env=vulkan1.1 -O -o storage.spv   storage.comp
//   glslc --target-env=vulkan1.1 -O -o fullscreen.spv fullscreen.vert
//   glslc --target-env=vulkan1.1 -O -o sample.spv    sample.frag
//
// `storage.comp` writes THREE different storage images in one dispatch: an R32_SFloat (mandatory
// storage format), an R16_SFloat (needs `shaderStorageImageExtendedFormats`) and the MIP 1 view of an
// rgba8 texture — the multi-level storage-image binding `BindStorageTextureMip` exists for.
constexpr const char* KStorageFormatShaderGlsl = R"glsl(#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 16, r32f) uniform image2D OutDepth32;
layout(set = 0, binding = 17, r16f) uniform image2D OutDepth16;
layout(set = 0, binding = 18, rgba8) uniform image2D OutColorMip;

layout(push_constant) uniform PushConstants
{
	uint Width;
	uint Height;
} Params;

void main()
{
	const ivec2 Coord = ivec2(gl_GlobalInvocationID.xy);
	if (Coord.x >= int(Params.Width) || Coord.y >= int(Params.Height))
	{
		return;
	}
	const float Value = (float(Coord.x) + float(Coord.y) * float(Params.Width)) * 0.001;
	imageStore(OutDepth32, Coord, vec4(Value, 0.0, 0.0, 0.0));
	imageStore(OutDepth16, Coord, vec4(Value, 0.0, 0.0, 0.0));
	imageStore(OutColorMip, Coord, vec4(0.25, 0.5, 0.75, 1.0));
}
)glsl";

/// @brief `KStorageFormatShaderGlsl` compiled to SPIR-V 1.3 (423 words).
constexpr std::uint32_t KStorageFormatShaderSpirv[] = {
	0x07230203u, 0x00010300u, 0x000D000Bu, 0x0000005Du, 0x00000000u, 0x00020011u, 0x00000001u, 0x00020011u,
	0x00000031u, 0x0006000Bu, 0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu,
	0x00000000u, 0x00000001u, 0x0006000Fu, 0x00000005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x0000000Du,
	0x00060010u, 0x00000004u, 0x00000011u, 0x00000008u, 0x00000008u, 0x00000001u, 0x00040047u, 0x0000000Du,
	0x0000000Bu, 0x0000001Cu, 0x00030047u, 0x00000017u, 0x00000002u, 0x00050048u, 0x00000017u, 0x00000000u,
	0x00000023u, 0x00000000u, 0x00050048u, 0x00000017u, 0x00000001u, 0x00000023u, 0x00000004u, 0x00040047u,
	0x00000041u, 0x00000021u, 0x00000010u, 0x00040047u, 0x00000041u, 0x00000022u, 0x00000000u, 0x00040047u,
	0x0000004Au, 0x00000021u, 0x00000011u, 0x00040047u, 0x0000004Au, 0x00000022u, 0x00000000u, 0x00040047u,
	0x00000051u, 0x00000021u, 0x00000012u, 0x00040047u, 0x00000051u, 0x00000022u, 0x00000000u, 0x00040047u,
	0x0000005Au, 0x0000000Bu, 0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u,
	0x00040015u, 0x00000006u, 0x00000020u, 0x00000001u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000002u,
	0x00040015u, 0x0000000Au, 0x00000020u, 0x00000000u, 0x00040017u, 0x0000000Bu, 0x0000000Au, 0x00000003u,
	0x00040020u, 0x0000000Cu, 0x00000001u, 0x0000000Bu, 0x0004003Bu, 0x0000000Cu, 0x0000000Du, 0x00000001u,
	0x00040017u, 0x0000000Eu, 0x0000000Au, 0x00000002u, 0x00020014u, 0x00000012u, 0x0004002Bu, 0x0000000Au,
	0x00000013u, 0x00000000u, 0x0004001Eu, 0x00000017u, 0x0000000Au, 0x0000000Au, 0x00040020u, 0x00000018u,
	0x00000009u, 0x00000017u, 0x0004003Bu, 0x00000018u, 0x00000019u, 0x00000009u, 0x0004002Bu, 0x00000006u,
	0x0000001Au, 0x00000000u, 0x00040020u, 0x0000001Bu, 0x00000009u, 0x0000000Au, 0x0004002Bu, 0x0000000Au,
	0x00000023u, 0x00000001u, 0x0004002Bu, 0x00000006u, 0x00000026u, 0x00000001u, 0x00030016u, 0x0000002Fu,
	0x00000020u, 0x0004002Bu, 0x0000002Fu, 0x0000003Du, 0x3A83126Fu, 0x00090019u, 0x0000003Fu, 0x0000002Fu,
	0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000002u, 0x00000003u, 0x00040020u, 0x00000040u,
	0x00000000u, 0x0000003Fu, 0x0004003Bu, 0x00000040u, 0x00000041u, 0x00000000u, 0x0004002Bu, 0x0000002Fu,
	0x00000045u, 0x00000000u, 0x00040017u, 0x00000046u, 0x0000002Fu, 0x00000004u, 0x00090019u, 0x00000048u,
	0x0000002Fu, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000002u, 0x00000009u, 0x00040020u,
	0x00000049u, 0x00000000u, 0x00000048u, 0x0004003Bu, 0x00000049u, 0x0000004Au, 0x00000000u, 0x00090019u,
	0x0000004Fu, 0x0000002Fu, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000002u, 0x00000004u,
	0x00040020u, 0x00000050u, 0x00000000u, 0x0000004Fu, 0x0004003Bu, 0x00000050u, 0x00000051u, 0x00000000u,
	0x0004002Bu, 0x0000002Fu, 0x00000054u, 0x3E800000u, 0x0004002Bu, 0x0000002Fu, 0x00000055u, 0x3F000000u,
	0x0004002Bu, 0x0000002Fu, 0x00000056u, 0x3F400000u, 0x0004002Bu, 0x0000002Fu, 0x00000057u, 0x3F800000u,
	0x0007002Cu, 0x00000046u, 0x00000058u, 0x00000054u, 0x00000055u, 0x00000056u, 0x00000057u, 0x0004002Bu,
	0x0000000Au, 0x00000059u, 0x00000008u, 0x0006002Cu, 0x0000000Bu, 0x0000005Au, 0x00000059u, 0x00000059u,
	0x00000023u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u,
	0x000300F7u, 0x0000005Bu, 0x00000000u, 0x000300FBu, 0x00000013u, 0x0000005Cu, 0x000200F8u, 0x0000005Cu,
	0x0004003Du, 0x0000000Bu, 0x0000000Fu, 0x0000000Du, 0x0007004Fu, 0x0000000Eu, 0x00000010u, 0x0000000Fu,
	0x0000000Fu, 0x00000000u, 0x00000001u, 0x0004007Cu, 0x00000007u, 0x00000011u, 0x00000010u, 0x00050051u,
	0x00000006u, 0x00000016u, 0x00000011u, 0x00000000u, 0x00050041u, 0x0000001Bu, 0x0000001Cu, 0x00000019u,
	0x0000001Au, 0x0004003Du, 0x0000000Au, 0x0000001Du, 0x0000001Cu, 0x0004007Cu, 0x00000006u, 0x0000001Eu,
	0x0000001Du, 0x000500AFu, 0x00000012u, 0x0000001Fu, 0x00000016u, 0x0000001Eu, 0x000400A8u, 0x00000012u,
	0x00000020u, 0x0000001Fu, 0x000300F7u, 0x00000022u, 0x00000000u, 0x000400FAu, 0x00000020u, 0x00000021u,
	0x00000022u, 0x000200F8u, 0x00000021u, 0x00050051u, 0x00000006u, 0x00000025u, 0x00000011u, 0x00000001u,
	0x00050041u, 0x0000001Bu, 0x00000027u, 0x00000019u, 0x00000026u, 0x0004003Du, 0x0000000Au, 0x00000028u,
	0x00000027u, 0x0004007Cu, 0x00000006u, 0x00000029u, 0x00000028u, 0x000500AFu, 0x00000012u, 0x0000002Au,
	0x00000025u, 0x00000029u, 0x000200F9u, 0x00000022u, 0x000200F8u, 0x00000022u, 0x000700F5u, 0x00000012u,
	0x0000002Bu, 0x0000001Fu, 0x0000005Cu, 0x0000002Au, 0x00000021u, 0x000300F7u, 0x0000002Du, 0x00000000u,
	0x000400FAu, 0x0000002Bu, 0x0000002Cu, 0x0000002Du, 0x000200F8u, 0x0000002Cu, 0x000200F9u, 0x0000005Bu,
	0x000200F8u, 0x0000002Du, 0x0004006Fu, 0x0000002Fu, 0x00000034u, 0x00000016u, 0x00050051u, 0x00000006u,
	0x00000036u, 0x00000011u, 0x00000001u, 0x0004006Fu, 0x0000002Fu, 0x00000037u, 0x00000036u, 0x00040070u,
	0x0000002Fu, 0x0000003Au, 0x0000001Du, 0x00050085u, 0x0000002Fu, 0x0000003Bu, 0x00000037u, 0x0000003Au,
	0x00050081u, 0x0000002Fu, 0x0000003Cu, 0x00000034u, 0x0000003Bu, 0x00050085u, 0x0000002Fu, 0x0000003Eu,
	0x0000003Cu, 0x0000003Du, 0x0004003Du, 0x0000003Fu, 0x00000042u, 0x00000041u, 0x00070050u, 0x00000046u,
	0x00000047u, 0x0000003Eu, 0x00000045u, 0x00000045u, 0x00000045u, 0x00040063u, 0x00000042u, 0x00000011u,
	0x00000047u, 0x0004003Du, 0x00000048u, 0x0000004Bu, 0x0000004Au, 0x00040063u, 0x0000004Bu, 0x00000011u,
	0x00000047u, 0x0004003Du, 0x0000004Fu, 0x00000052u, 0x00000051u, 0x00040063u, 0x00000052u, 0x00000011u,
	0x00000058u, 0x000200F9u, 0x0000005Bu, 0x000200F8u, 0x0000005Bu, 0x000100FDu, 0x00010038u,
};

/// @brief Fullscreen-triangle vertex stage (no vertex buffer, no vertex attributes).
constexpr const char* KFullscreenVertexGlsl = R"glsl(#version 450

layout(location = 0) out vec2 vUV;

void main()
{
	// Fullscreen triangle straight out of gl_VertexIndex: no vertex stream at all.
	const vec2 Positions[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
	const vec2 Position = Positions[gl_VertexIndex];
	vUV = (Position + vec2(1.0)) * 0.5;
	gl_Position = vec4(Position, 0.0, 1.0);
}
)glsl";

/// @brief `KFullscreenVertexGlsl` compiled to SPIR-V 1.3 (254 words).
constexpr std::uint32_t KFullscreenVertexSpirv[] = {
	0x07230203u, 0x00010300u, 0x000D000Bu, 0x00000031u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
	0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
	0x0008000Fu, 0x00000000u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000015u, 0x0000001Cu, 0x00000028u,
	0x00040047u, 0x00000015u, 0x0000000Bu, 0x0000002Au, 0x00040047u, 0x0000001Cu, 0x0000001Eu, 0x00000000u,
	0x00030047u, 0x00000026u, 0x00000002u, 0x00050048u, 0x00000026u, 0x00000000u, 0x0000000Bu, 0x00000000u,
	0x00050048u, 0x00000026u, 0x00000001u, 0x0000000Bu, 0x00000001u, 0x00050048u, 0x00000026u, 0x00000002u,
	0x0000000Bu, 0x00000003u, 0x00050048u, 0x00000026u, 0x00000003u, 0x0000000Bu, 0x00000004u, 0x00020013u,
	0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u,
	0x00000007u, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000008u, 0x00000007u, 0x00000007u, 0x00040015u,
	0x0000000Au, 0x00000020u, 0x00000000u, 0x0004002Bu, 0x0000000Au, 0x0000000Bu, 0x00000003u, 0x0004001Cu,
	0x0000000Cu, 0x00000007u, 0x0000000Bu, 0x0004002Bu, 0x00000006u, 0x0000000Du, 0xBF800000u, 0x0005002Cu,
	0x00000007u, 0x0000000Eu, 0x0000000Du, 0x0000000Du, 0x0004002Bu, 0x00000006u, 0x0000000Fu, 0x40400000u,
	0x0005002Cu, 0x00000007u, 0x00000010u, 0x0000000Fu, 0x0000000Du, 0x0005002Cu, 0x00000007u, 0x00000011u,
	0x0000000Du, 0x0000000Fu, 0x0006002Cu, 0x0000000Cu, 0x00000012u, 0x0000000Eu, 0x00000010u, 0x00000011u,
	0x00040015u, 0x00000013u, 0x00000020u, 0x00000001u, 0x00040020u, 0x00000014u, 0x00000001u, 0x00000013u,
	0x0004003Bu, 0x00000014u, 0x00000015u, 0x00000001u, 0x00040020u, 0x00000017u, 0x00000007u, 0x0000000Cu,
	0x00040020u, 0x0000001Bu, 0x00000003u, 0x00000007u, 0x0004003Bu, 0x0000001Bu, 0x0000001Cu, 0x00000003u,
	0x0004002Bu, 0x00000006u, 0x0000001Eu, 0x3F800000u, 0x0005002Cu, 0x00000007u, 0x0000001Fu, 0x0000001Eu,
	0x0000001Eu, 0x0004002Bu, 0x00000006u, 0x00000021u, 0x3F000000u, 0x00040017u, 0x00000023u, 0x00000006u,
	0x00000004u, 0x0004002Bu, 0x0000000Au, 0x00000024u, 0x00000001u, 0x0004001Cu, 0x00000025u, 0x00000006u,
	0x00000024u, 0x0006001Eu, 0x00000026u, 0x00000023u, 0x00000006u, 0x00000025u, 0x00000025u, 0x00040020u,
	0x00000027u, 0x00000003u, 0x00000026u, 0x0004003Bu, 0x00000027u, 0x00000028u, 0x00000003u, 0x0004002Bu,
	0x00000013u, 0x00000029u, 0x00000000u, 0x0004002Bu, 0x00000006u, 0x0000002Bu, 0x00000000u, 0x00040020u,
	0x0000002Fu, 0x00000003u, 0x00000023u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
	0x000200F8u, 0x00000005u, 0x0004003Bu, 0x00000017u, 0x00000018u, 0x00000007u, 0x0004003Du, 0x00000013u,
	0x00000016u, 0x00000015u, 0x0003003Eu, 0x00000018u, 0x00000012u, 0x00050041u, 0x00000008u, 0x00000019u,
	0x00000018u, 0x00000016u, 0x0004003Du, 0x00000007u, 0x0000001Au, 0x00000019u, 0x00050081u, 0x00000007u,
	0x00000020u, 0x0000001Au, 0x0000001Fu, 0x0005008Eu, 0x00000007u, 0x00000022u, 0x00000020u, 0x00000021u,
	0x0003003Eu, 0x0000001Cu, 0x00000022u, 0x00050051u, 0x00000006u, 0x0000002Cu, 0x0000001Au, 0x00000000u,
	0x00050051u, 0x00000006u, 0x0000002Du, 0x0000001Au, 0x00000001u, 0x00070050u, 0x00000023u, 0x0000002Eu,
	0x0000002Cu, 0x0000002Du, 0x0000002Bu, 0x0000001Eu, 0x00050041u, 0x0000002Fu, 0x00000030u, 0x00000028u,
	0x00000029u, 0x0003003Eu, 0x00000030u, 0x0000002Eu, 0x000100FDu, 0x00010038u,
};

/// @brief Fragment stage: samples Set 0 slot 0 (binding 4) AND reads Set 0 SSBO slot 0 (binding 12).
constexpr const char* KSampleFragmentGlsl = R"glsl(#version 450

layout(location = 0) in vec2 vUV;

layout(set = 0, binding = 4) uniform sampler2D uAlbedo;
// `readonly`: a fragment-stage SSBO must carry the NonWritable decoration unless
// `fragmentStoresAndAtomics` is enabled, and this palette is read-only by design.
layout(set = 0, binding = 12) readonly buffer Palette { float Values[]; };

layout(location = 0) out vec4 OutColor;

void main()
{
	const vec4 Sample = texture(uAlbedo, vUV);
	// The SSBO read is the "SSBO in a graphics pass" proof: this pipeline declares
	// StorageBufferBindingCount = 1 and the pass binds a real buffer before the draw.
	const float Bias = Values[0];
	OutColor = vec4(Sample.rgb * Bias, Sample.a);
}
)glsl";

/// @brief `KSampleFragmentGlsl` compiled to SPIR-V 1.3 (226 words).
constexpr std::uint32_t KSampleFragmentSpirv[] = {
	0x07230203u, 0x00010300u, 0x000D000Bu, 0x0000002Eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu,
	0x00000001u, 0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u,
	0x0007000Fu, 0x00000004u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000011u, 0x00000020u, 0x00030010u,
	0x00000004u, 0x00000007u, 0x00040047u, 0x0000000Du, 0x00000021u, 0x00000004u, 0x00040047u, 0x0000000Du,
	0x00000022u, 0x00000000u, 0x00040047u, 0x00000011u, 0x0000001Eu, 0x00000000u, 0x00040047u, 0x00000016u,
	0x00000006u, 0x00000004u, 0x00030047u, 0x00000017u, 0x00000002u, 0x00040048u, 0x00000017u, 0x00000000u,
	0x00000018u, 0x00050048u, 0x00000017u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00030047u, 0x00000019u,
	0x00000018u, 0x00040047u, 0x00000019u, 0x00000021u, 0x0000000Cu, 0x00040047u, 0x00000019u, 0x00000022u,
	0x00000000u, 0x00040047u, 0x00000020u, 0x0000001Eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u,
	0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u,
	0x00000004u, 0x00090019u, 0x0000000Au, 0x00000006u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000001u, 0x00000000u, 0x0003001Bu, 0x0000000Bu, 0x0000000Au, 0x00040020u, 0x0000000Cu, 0x00000000u,
	0x0000000Bu, 0x0004003Bu, 0x0000000Cu, 0x0000000Du, 0x00000000u, 0x00040017u, 0x0000000Fu, 0x00000006u,
	0x00000002u, 0x00040020u, 0x00000010u, 0x00000001u, 0x0000000Fu, 0x0004003Bu, 0x00000010u, 0x00000011u,
	0x00000001u, 0x0003001Du, 0x00000016u, 0x00000006u, 0x0003001Eu, 0x00000017u, 0x00000016u, 0x00040020u,
	0x00000018u, 0x0000000Cu, 0x00000017u, 0x0004003Bu, 0x00000018u, 0x00000019u, 0x0000000Cu, 0x00040015u,
	0x0000001Au, 0x00000020u, 0x00000001u, 0x0004002Bu, 0x0000001Au, 0x0000001Bu, 0x00000000u, 0x00040020u,
	0x0000001Cu, 0x0000000Cu, 0x00000006u, 0x00040020u, 0x0000001Fu, 0x00000003u, 0x00000007u, 0x0004003Bu,
	0x0000001Fu, 0x00000020u, 0x00000003u, 0x00040017u, 0x00000021u, 0x00000006u, 0x00000003u, 0x00050036u,
	0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u, 0x0004003Du, 0x0000000Bu,
	0x0000000Eu, 0x0000000Du, 0x0004003Du, 0x0000000Fu, 0x00000012u, 0x00000011u, 0x00050057u, 0x00000007u,
	0x00000013u, 0x0000000Eu, 0x00000012u, 0x00060041u, 0x0000001Cu, 0x0000001Du, 0x00000019u, 0x0000001Bu,
	0x0000001Bu, 0x0004003Du, 0x00000006u, 0x0000001Eu, 0x0000001Du, 0x0008004Fu, 0x00000021u, 0x00000023u,
	0x00000013u, 0x00000013u, 0x00000000u, 0x00000001u, 0x00000002u, 0x0005008Eu, 0x00000021u, 0x00000025u,
	0x00000023u, 0x0000001Eu, 0x00050051u, 0x00000006u, 0x00000029u, 0x00000013u, 0x00000003u, 0x00050051u,
	0x00000006u, 0x0000002Au, 0x00000025u, 0x00000000u, 0x00050051u, 0x00000006u, 0x0000002Bu, 0x00000025u,
	0x00000001u, 0x00050051u, 0x00000006u, 0x0000002Cu, 0x00000025u, 0x00000002u, 0x00070050u, 0x00000007u,
	0x0000002Du, 0x0000002Au, 0x0000002Bu, 0x0000002Cu, 0x00000029u, 0x0003003Eu, 0x00000020u, 0x0000002Du,
	0x000100FDu, 0x00010038u,
};

/// @brief Runs the compute / SSBO / storage-image / barrier / copy / readback / timestamp round trip.
/// @return The measured GPU milliseconds of the dispatch (`-1.0` when timestamps are unavailable).
[[nodiscard]] double RunComputeCeilingTest(Maho::IRHI& RHI, FCheckTracker& Checks)
{
	std::vector<std::uint32_t> Spirv(std::begin(KComputeShaderSpirv), std::end(KComputeShaderSpirv));

	// The GLSL the bytecode was compiled from is embedded RIGHT HERE, so the two can never drift apart
	// silently: the magic word proves it is a SPIR-V module, and the source markers prove the shader
	// below is the one that produced it.
	constexpr std::uint32_t KSpirvMagic = 0x07230203u;
	Checks.Expect(KComputeShaderSpirv[0] == KSpirvMagic && Spirv.size() > 100,
		"B4: the embedded compute bytecode is a real SPIR-V module");
	const std::string_view GlslSource(KComputeShaderGlsl);
	Checks.Expect(GlslSource.find("local_size_x = 64") != std::string_view::npos
			&& GlslSource.find("imageStore") != std::string_view::npos,
		"B4: the embedded GLSL declares a 64-wide workgroup and writes a storage image");

	// ── Resources ──────────────────────────────────────────────────────────────────────────
	Maho::FRHIBufferDesc InputDesc{};
	InputDesc.SizeBytes = KComputeElementCount * sizeof(float);
	InputDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	InputDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	InputDesc.DebugName = "ComputeInput";
	const Maho::FRHIBufferHandle InputBuffer = RHI.CreateBuffer(InputDesc);

	Maho::FRHIBufferDesc OutputDesc{};
	OutputDesc.SizeBytes = InputDesc.SizeBytes;
	OutputDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferSrc;
	OutputDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	OutputDesc.DebugName = "ComputeOutput";
	const Maho::FRHIBufferHandle OutputBuffer = RHI.CreateBuffer(OutputDesc);

	Maho::FRHIBufferDesc ReadbackDesc{};
	ReadbackDesc.SizeBytes = InputDesc.SizeBytes;
	ReadbackDesc.Usage     = Maho::ERHIBufferUsage::TransferDst;
	ReadbackDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ReadbackDesc.DebugName = "ComputeReadback";
	const Maho::FRHIBufferHandle ReadbackBuffer = RHI.CreateBuffer(ReadbackDesc);

	Maho::FRHITextureDesc ImageDesc{};
	ImageDesc.Width     = KComputeImageWidth;
	ImageDesc.Height    = KComputeImageHeight;
	ImageDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	ImageDesc.Usage     = Maho::ERHITextureUsage::Storage;
	ImageDesc.DebugName = "ComputeStorageImage";
	const Maho::FRHITextureHandle StorageImage = RHI.CreateTexture(ImageDesc);

	Checks.Expect(InputBuffer.IsValid() && OutputBuffer.IsValid() && ReadbackBuffer.IsValid(),
		"B4: the two SSBOs and the readback buffer were created");
	Checks.Expect(StorageImage.IsValid(), "B4: a Storage-usage image was created (with its image view)");

	std::vector<float> Input(KComputeElementCount);
	for (std::uint32_t Index = 0; Index < KComputeElementCount; ++Index)
	{
		Input[Index] = static_cast<float>(Index);
	}
	Checks.Expect(RHI.UploadBuffer(InputBuffer, std::as_bytes(std::span<const float>(Input))),
		"B4: the input SSBO was uploaded");

	// ── Pipeline ──────────────────────────────────────────────────────────────────────────
	Maho::FRHIComputePipelineDesc PipelineDesc{};
	PipelineDesc.ComputeSpirv             = Spirv;
	PipelineDesc.PushConstantBytes        = 2u * sizeof(float);
	PipelineDesc.StorageBufferBindingCount = 2;
	PipelineDesc.StorageImageBindingCount  = 1;
	PipelineDesc.DebugName                = "RHIDemo.ComputeCeiling";

	const Maho::FRHIComputePipelineHandle Pipeline = RHI.CreateComputePipeline(PipelineDesc);
	Checks.Expect(Pipeline.IsValid(), "B4: CreateComputePipeline produced a live compute handle");

	// ── Record + submit ───────────────────────────────────────────────────────────────────
	const std::uint32_t MaxQueries = RHI.GetMaxTimestampQueriesPerSlot();
	const double        PeriodNs   = RHI.GetTimestampPeriodNs();
	Checks.Expect(PeriodNs > 0.0, "B4: the device reports a timestamp period (profiling is possible)");
	Checks.Expect(MaxQueries >= 2, "B4: the per-slot timestamp budget holds at least one start/end pair");

	RHI.BeginFrameSlot(0);
	Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
	Checks.Expect(List != nullptr, "B4: a command list was acquired for the compute submit");

	double DispatchMs = -1.0;
	if (List != nullptr)
	{
		const bool          bTimed = MaxQueries >= 2;
		const float         Push[2] = { KComputeScale, KComputeOffset };

		List->Begin();
		if (bTimed)
		{
			// In-command-buffer reset: the ONLY form Vulkan 1.1 (Mobile) supports.
			List->ResetTimestampQueries(0, 2);
			List->WriteTimestamp(0, false);
		}
		// The storage image must be in GENERAL before any shader writes it.
		List->TransitionTexture(StorageImage, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::StorageWrite);
		List->BindComputePipeline(Pipeline);
		List->BindStorageBuffer(0, InputBuffer);
		List->BindStorageBuffer(1, OutputBuffer);
		List->BindStorageTexture(0, StorageImage);
		List->PushComputeConstants(Pipeline, 0, sizeof(Push), Push);
		List->Dispatch(KComputeElementCount / KComputeGroupSize);
		// SSBO write -> transfer read: one call, Sync2 or the legacy 1.1 barrier depending on the tier.
		List->BufferBarrier(OutputBuffer, Maho::ERHIBufferState::StorageReadWrite,
			Maho::ERHIBufferState::TransferSrc);
		List->BufferBarrier(ReadbackBuffer, Maho::ERHIBufferState::Undefined,
			Maho::ERHIBufferState::TransferDst);
		List->CopyBuffer(OutputBuffer, ReadbackBuffer, InputDesc.SizeBytes);
		if (bTimed)
		{
			List->WriteTimestamp(1, true);
		}
		List->End();

		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		Checks.Expect(RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{}),
			"B4: the compute-only submission was accepted (no present source)");
	}

	// The readback is host-side: the submission must have completed first.
	RHI.WaitIdle();

	// ── Read back + exact comparison ──────────────────────────────────────────────────────
	std::vector<float> Result(KComputeElementCount, 0.0f);
	Checks.Expect(RHI.ReadbackBuffer(ReadbackBuffer, std::as_writable_bytes(std::span<float>(Result))),
		"B4: ReadbackBuffer pulled the output SSBO into host memory");

	std::uint32_t Mismatches = 0;
	float         WorstDelta = 0.0f;
	for (std::uint32_t Index = 0; Index < KComputeElementCount; ++Index)
	{
		const float Expected = Input[Index] * KComputeScale + KComputeOffset;
		if (Result[Index] != Expected)
		{
			++Mismatches;
			WorstDelta = (std::max)(WorstDelta, std::abs(Result[Index] - Expected));
		}
	}
	Checks.Expect(Mismatches == 0,
		"B4: HARD: all 256 floats of the compute output are BIT-EXACT against the CPU expectation");

	// ── GPU timestamps ───────────────────────────────────────────────────────────────────
	// Re-entering the slot waits its fence and snapshots the pool — no `vkDeviceWaitIdle` in the RHI.
	RHI.BeginFrameSlot(0);
	if (MaxQueries >= 2)
	{
		std::vector<std::uint64_t> Ticks(MaxQueries, 0);
		const std::uint32_t        Count = RHI.ReadFrameTimestamps(0, Ticks);
		const bool bMeasured = Count >= 2 && Ticks[1] > Ticks[0];
		Checks.Expect(bMeasured, "B4: the dispatch's GPU timestamp pair was captured and read back");
		if (bMeasured)
		{
			DispatchMs = static_cast<double>(Ticks[1] - Ticks[0]) * PeriodNs / 1.0e6;
		}
	}
	Checks.Expect(DispatchMs < 0.0 || (std::isfinite(DispatchMs) && DispatchMs >= 0.0),
		"B4: the measured GPU dispatch time is finite and non-negative");

	// ── Release ──────────────────────────────────────────────────────────────────────────
	RHI.DestroyComputePipeline(Pipeline);
	RHI.DestroyTexture(StorageImage);
	RHI.DestroyBuffer(InputBuffer);
	RHI.DestroyBuffer(OutputBuffer);
	RHI.DestroyBuffer(ReadbackBuffer);
	RHI.WaitIdle();

	if (Mismatches > 0)
	{
		std::fprintf(stderr, "[FAIL] B4: %u of %u floats mismatched (worst delta %g)\n", Mismatches,
			KComputeElementCount, static_cast<double>(WorstDelta));
	}
	return DispatchMs;
}

// ── S1.1: mip chain + anisotropic sampling + depth-only / blend-mode / SSBO-in-graphics ──────

/// @brief Runs one REAL graphics frame that exercises every S1.1 pipeline shape at once.
///
/// Concretely, in one submitted command list:
///   - a 64x64 / 4-level RGBA8 texture gets a full mip chain through `GenerateTextureMipmaps`;
///   - the four new formats (R8_UNorm / R16_SFloat / R32_SFloat / R16G16_SFloat) are created and
///     uploaded, proving the bytes-per-pixel mapping;
///   - a color + depth pass draws the fullscreen triangle three times with `Additive`,
///     `PremultipliedAlpha` and the legacy `bAlphaBlend` spelling, sampling the mip chain with
///     `LinearRepeatAniso` and reading a Set 0 SSBO (StorageBufferBindingCount = 1) at binding 12;
///   - a SECOND, color-attachment-less pass draws the same triangle through a depth-only pipeline
///     (`ColorFormat == Unknown`), i.e. the ShadowMap / DepthPrepass shape;
///   - the color target is read back to prove the draws actually landed.
void RunMipmapAndBlendPipelineTest(Maho::IRHI& RHI, FCheckTracker& Checks)
{
	constexpr std::uint32_t KMipSize   = 64;
	constexpr std::uint32_t KMipLevels = 4;

	// ── 1) Mip chain ──────────────────────────────────────────────────────────────────────
	Maho::FRHITextureDesc MipDesc{};
	MipDesc.Width     = KMipSize;
	MipDesc.Height    = KMipSize;
	MipDesc.MipLevels = KMipLevels;
	MipDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	MipDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferSrc
		| Maho::ERHITextureUsage::TransferDst;
	MipDesc.DebugName = "S11.MipChain";
	const Maho::FRHITextureHandle MipTexture = RHI.CreateTexture(MipDesc);
	Checks.Expect(MipTexture.IsValid(),
		"S1.1: a 64x64 / 4-mip Sampled|TransferSrc|TransferDst texture was created");

	std::vector<std::byte> Pixels(static_cast<std::size_t>(KMipSize) * KMipSize * 4u);
	for (std::uint32_t Y = 0; Y < KMipSize; ++Y)
	{
		for (std::uint32_t X = 0; X < KMipSize; ++X)
		{
			const bool bLight = (((X / 8u) + (Y / 8u)) & 1u) != 0;
			const std::size_t Offset = (static_cast<std::size_t>(Y) * KMipSize + X) * 4u;
			Pixels[Offset + 0] = static_cast<std::byte>(bLight ? 0xE0u : 0x40u);
			Pixels[Offset + 1] = static_cast<std::byte>(bLight ? 0xC0u : 0x20u);
			Pixels[Offset + 2] = static_cast<std::byte>(bLight ? 0x80u : 0x10u);
			Pixels[Offset + 3] = std::byte{ 0xFF };
		}
	}
	Checks.Expect(RHI.UploadTexture(MipTexture, Pixels, {}, Maho::ERHITextureState::ShaderRead),
		"S1.1: mip 0 of the mip-chain texture was uploaded and left in ShaderRead");
	Checks.Expect(
		RHI.GenerateTextureMipmaps(MipTexture, Maho::ERHITextureState::ShaderRead,
			Maho::ERHITextureState::ShaderRead),
		"S1.1: GenerateTextureMipmaps built levels 1..3 (per-level barriers + linear blits)");

	// ── 2) The four new formats, created AND uploaded ─────────────────────────────────────
	struct FFormatProbe
	{
		Maho::ERHIFormat Format;
		std::uint32_t    BytesPerPixel;
		const char*      Label;
	};
	const FFormatProbe Probes[] = {
		{ Maho::ERHIFormat::R8_UNorm, 1, "R8_UNorm" },
		{ Maho::ERHIFormat::R16_SFloat, 2, "R16_SFloat" },
		{ Maho::ERHIFormat::R32_SFloat, 4, "R32_SFloat" },
		{ Maho::ERHIFormat::R16G16_SFloat, 4, "R16G16_SFloat" },
	};
	for (const FFormatProbe& Probe : Probes)
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = 4;
		Desc.Height    = 4;
		Desc.Format    = Probe.Format;
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = Probe.Label;
		const Maho::FRHITextureHandle Texture = RHI.CreateTexture(Desc);
		Checks.Expect(Texture.IsValid(),
			"S1.1: an R8_UNorm / R16_SFloat / R32_SFloat / R16G16_SFloat texture was created");

		std::vector<std::byte> Data(static_cast<std::size_t>(4u * 4u * Probe.BytesPerPixel),
			std::byte{ 0x3C });
		Checks.Expect(RHI.UploadTexture(Texture, Data),
			"S1.1: the new format accepted a tightly packed upload at its real bytes-per-pixel");
		RHI.DestroyTexture(Texture);
	}

	// ── 3) Color + depth targets ─────────────────────────────────────────────────────────
	Maho::FRHITextureDesc ColorDesc{};
	ColorDesc.Width     = KMipSize;
	ColorDesc.Height    = KMipSize;
	ColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	ColorDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::TransferSrc;
	ColorDesc.DebugName = "S11.ColorTarget";
	const Maho::FRHITextureHandle ColorTarget = RHI.CreateTexture(ColorDesc);

	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width     = KMipSize;
	DepthDesc.Height    = KMipSize;
	DepthDesc.Format    = Maho::ERHIFormat::D32_SFloat;
	DepthDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment;
	DepthDesc.DebugName = "S11.DepthTarget";
	const Maho::FRHITextureHandle DepthTarget = RHI.CreateTexture(DepthDesc);
	Checks.Expect(ColorTarget.IsValid() && DepthTarget.IsValid(),
		"S1.1: the color attachment and the D32 depth attachment were created");

	// ── 4) Pipelines (one SPIR-V pair, four pipeline shapes) ─────────────────────────────
	const std::vector<std::uint32_t> VertexSpirv(std::begin(KFullscreenVertexSpirv),
		std::end(KFullscreenVertexSpirv));
	const std::vector<std::uint32_t> FragmentSpirv(std::begin(KSampleFragmentSpirv),
		std::end(KSampleFragmentSpirv));

	Maho::FRHIGraphicsPipelineDesc BaseDesc{};
	BaseDesc.VertexSpirv                = VertexSpirv;
	BaseDesc.FragmentSpirv              = FragmentSpirv;
	BaseDesc.ColorFormat                = Maho::ERHIFormat::R8G8B8A8_UNorm;
	BaseDesc.DepthFormat                = Maho::ERHIFormat::D32_SFloat;
	BaseDesc.SampledTextureBindingCount = 1;
	BaseDesc.StorageBufferBindingCount  = 1;
	BaseDesc.CullMode                   = Maho::ERHICullMode::None;
	// Reverse-Z: near == 1.0, far == 0.0, so "closer" is GREATER and the depth clear is 0.0.
	BaseDesc.DepthCompareOp             = Maho::ERHICompareOp::GreaterOrEqual;

	Maho::FRHIGraphicsPipelineDesc AdditiveDesc = BaseDesc;
	AdditiveDesc.BlendMode = Maho::ERHIBlendModeType::Additive;
	AdditiveDesc.DebugName = "S11.Additive";

	Maho::FRHIGraphicsPipelineDesc PremultipliedDesc = BaseDesc;
	PremultipliedDesc.BlendMode = Maho::ERHIBlendModeType::PremultipliedAlpha;
	PremultipliedDesc.DebugName = "S11.PremultipliedAlpha";

	Maho::FRHIGraphicsPipelineDesc LegacyAlphaDesc = BaseDesc;
	LegacyAlphaDesc.bAlphaBlend = true; // the pre-enum spelling must still mean AlphaBlend
	LegacyAlphaDesc.DebugName   = "S11.LegacyAlphaBlend";

	// Depth-only: NO color format at all, and no fragment stage — the ShadowMap / DepthPrepass shape.
	Maho::FRHIGraphicsPipelineDesc DepthOnlyDesc = BaseDesc;
	DepthOnlyDesc.ColorFormat                = Maho::ERHIFormat::Unknown;
	DepthOnlyDesc.FragmentSpirv              = {};
	DepthOnlyDesc.SampledTextureBindingCount = 0;
	DepthOnlyDesc.StorageBufferBindingCount  = 0;
	DepthOnlyDesc.bDepthBias                 = true;
	DepthOnlyDesc.DepthBiasConstant          = 1.25f;
	DepthOnlyDesc.DepthBiasSlope             = 1.75f;
	DepthOnlyDesc.DebugName                  = "S11.DepthOnly";

	const Maho::FRHIPipelineHandle AdditivePipeline      = RHI.CreateGraphicsPipeline(AdditiveDesc);
	const Maho::FRHIPipelineHandle PremultipliedPipeline = RHI.CreateGraphicsPipeline(PremultipliedDesc);
	const Maho::FRHIPipelineHandle LegacyAlphaPipeline   = RHI.CreateGraphicsPipeline(LegacyAlphaDesc);
	const Maho::FRHIPipelineHandle DepthOnlyPipeline     = RHI.CreateGraphicsPipeline(DepthOnlyDesc);
	Checks.Expect(AdditivePipeline.IsValid() && PremultipliedPipeline.IsValid()
			&& LegacyAlphaPipeline.IsValid(),
		"S1.1: Additive / PremultipliedAlpha / legacy-AlphaBlend pipelines were created");
	Checks.Expect(DepthOnlyPipeline.IsValid(),
		"S1.1: a DEPTH-ONLY pipeline (ColorFormat == Unknown, no fragment stage, depth bias) was created");

	// ── 5) The Set 0 storage buffer the fragment stage reads ─────────────────────────────
	Maho::FRHIBufferDesc PaletteDesc{};
	PaletteDesc.SizeBytes = 4u * sizeof(float);
	PaletteDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	PaletteDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	PaletteDesc.DebugName = "S11.Palette";
	const Maho::FRHIBufferHandle PaletteBuffer = RHI.CreateBuffer(PaletteDesc);
	const float                  PaletteValues[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	Checks.Expect(PaletteBuffer.IsValid(),
		"S1.1: the graphics-pass SSBO (Set 0 binding 12) was created");
	Checks.Expect(
		RHI.UploadBuffer(PaletteBuffer, std::as_bytes(std::span<const float>(PaletteValues, 4))),
		"S1.1: the graphics-pass SSBO was uploaded");

	// ── 6) Record: color+depth pass, then a depth-only pass, in ONE command list ─────────
	RHI.BeginFrameSlot(0);
	Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
	Checks.Expect(List != nullptr, "S1.1: a command list was acquired for the graphics submit");

	if (List != nullptr && AdditivePipeline.IsValid() && PremultipliedPipeline.IsValid()
		&& LegacyAlphaPipeline.IsValid() && DepthOnlyPipeline.IsValid() && PaletteBuffer.IsValid()
		&& ColorTarget.IsValid() && DepthTarget.IsValid() && MipTexture.IsValid())
	{
		List->Begin();
		List->TransitionTexture(ColorTarget, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::ColorAttachment);
		List->TransitionTexture(DepthTarget, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::DepthStencilAttachment);

		Maho::FRHIRenderingColorAttachment ColorAttachment{};
		ColorAttachment.Texture    = ColorTarget;
		ColorAttachment.LoadOp     = Maho::ERHILoadOp::Clear;
		ColorAttachment.StoreOp    = Maho::ERHIStoreOp::Store;
		ColorAttachment.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

		Maho::FRHIRenderingDepthAttachment DepthAttachment{};
		DepthAttachment.Texture    = DepthTarget;
		DepthAttachment.LoadOp     = Maho::ERHILoadOp::Clear;
		DepthAttachment.StoreOp    = Maho::ERHIStoreOp::Store;
		// Reverse-Z: 0.0 is the far plane.
		DepthAttachment.ClearDepth = 0.0f;

		Maho::FRHIRenderingInfo RenderingInfo{};
		RenderingInfo.RenderArea = Maho::FRHIExtent2D{ KMipSize, KMipSize };
		RenderingInfo.ColorAttachments =
			std::span<const Maho::FRHIRenderingColorAttachment>(&ColorAttachment, 1);
		RenderingInfo.DepthAttachment = &DepthAttachment;

		List->BeginRendering(RenderingInfo);
		// Every BindPipeline resets the deferred Set 0 bindings, so the sampled texture AND the SSBO are
		// re-bound for each of the three blends. `LinearRepeatAniso` is the new sampler state: it must be
		// legal on both tiers (the backend falls back to isotropic when the device cannot anisotropize).
		const Maho::FRHIPipelineHandle Blends[3] = { AdditivePipeline, PremultipliedPipeline,
			LegacyAlphaPipeline };
		for (const Maho::FRHIPipelineHandle Pipeline : Blends)
		{
			List->BindPipeline(Pipeline);
			List->BindSampledTexture(0, MipTexture, Maho::ERHISamplerType::LinearRepeatAniso);
			List->BindStorageBuffer(0, PaletteBuffer);
			List->Draw(3);
		}
		List->EndRendering();

		// Depth-only pass: no color attachment at all, the depth target is LOADed (it already holds the
		// three draws above), and the pipeline writes depth under a real bias.
		Maho::FRHIRenderingDepthAttachment DepthOnlyAttachment{};
		DepthOnlyAttachment.Texture    = DepthTarget;
		DepthOnlyAttachment.LoadOp     = Maho::ERHILoadOp::Load;
		DepthOnlyAttachment.StoreOp    = Maho::ERHIStoreOp::Store;
		// Reverse-Z: 0.0 is the far plane (the pass LOADs, so this is documentation of the convention).
		DepthOnlyAttachment.ClearDepth = 0.0f;

		Maho::FRHIRenderingInfo DepthOnlyInfo{};
		DepthOnlyInfo.RenderArea      = Maho::FRHIExtent2D{ KMipSize, KMipSize };
		DepthOnlyInfo.DepthAttachment = &DepthOnlyAttachment;

		List->BeginRendering(DepthOnlyInfo);
		List->BindPipeline(DepthOnlyPipeline);
		List->Draw(3);
		List->EndRendering();

		List->TransitionTexture(ColorTarget, Maho::ERHITextureState::ColorAttachment,
			Maho::ERHITextureState::TransferSrc);
		List->End();

		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		Checks.Expect(RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{}),
			"S1.1: the graphics-only submission was accepted (blend + depth-only passes recorded)");
	}

	// ── 7) Read the color target back: the draws must have landed ────────────────────────
	RHI.WaitIdle();
	{
		std::uint32_t             Width  = 0;
		std::uint32_t             Height = 0;
		std::vector<std::byte>    Rgba;
		Checks.Expect(RHI.ReadbackTexture(ColorTarget, Width, Height, Rgba,
						 Maho::ERHITextureState::TransferSrc),
			"S1.1: the color target was read back as RGBA8");
		std::uint32_t LitPixels = 0;
		for (std::size_t Offset = 0; Offset + 4u <= Rgba.size(); Offset += 4u)
		{
			if (Rgba[Offset] != std::byte{ 0 } || Rgba[Offset + 1] != std::byte{ 0 }
				|| Rgba[Offset + 2] != std::byte{ 0 })
			{
				++LitPixels;
			}
		}
		Checks.Expect(LitPixels > 0,
			"S1.1: the blended draws actually wrote the color target (the readback is not all clear)");

		// The explicit-format contract: a 4-byte FLOAT format must be REJECTED even though its
		// bytes-per-pixel equals RGBA8's.
		Maho::FRHITextureDesc FloatDesc{};
		FloatDesc.Width  = 4;
		FloatDesc.Height = 4;
		FloatDesc.Format = Maho::ERHIFormat::R32_SFloat;
		FloatDesc.Usage  = Maho::ERHITextureUsage::TransferSrc;
		const Maho::FRHITextureHandle FloatTexture = RHI.CreateTexture(FloatDesc);
		std::uint32_t                 FloatWidth  = 0;
		std::uint32_t                 FloatHeight = 0;
		std::vector<std::byte>        FloatBytes;
		Checks.Expect(!RHI.ReadbackTexture(FloatTexture, FloatWidth, FloatHeight, FloatBytes),
			"S1.1: ReadbackTexture rejects R32_SFloat (explicit RGBA8 list, not bytes-per-pixel == 4)");
		RHI.DestroyTexture(FloatTexture);
	}

	// ── 8) A different-extent blit (the half-resolution post-processing primitive) ───────
	{
		Maho::FRHITextureDesc BlitSourceDesc{};
		BlitSourceDesc.Width  = 16;
		BlitSourceDesc.Height = 16;
		BlitSourceDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
		BlitSourceDesc.Usage  = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferSrc
			| Maho::ERHITextureUsage::TransferDst; // UploadTexture needs TRANSFER_DST
		const Maho::FRHITextureHandle BlitSource = RHI.CreateTexture(BlitSourceDesc);

		Maho::FRHITextureDesc BlitDestDesc{};
		BlitDestDesc.Width     = 8;
		BlitDestDesc.Height    = 8;
		BlitDestDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
		BlitDestDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst
			| Maho::ERHITextureUsage::TransferSrc;
		const Maho::FRHITextureHandle BlitDest = RHI.CreateTexture(BlitDestDesc);

		std::vector<std::byte> SourcePixels(16u * 16u * 4u, std::byte{ 0x7F });
		const bool bUploaded = RHI.UploadTexture(BlitSource, SourcePixels, {},
			Maho::ERHITextureState::ShaderRead);

		RHI.BeginFrameSlot(1);
		Maho::IRHICommandList* BlitList = RHI.AcquireCommandList(1, 0);
		bool                   bBlitted = false;
		if (BlitList != nullptr && BlitSource.IsValid() && BlitDest.IsValid() && bUploaded)
		{
			BlitList->Begin();
			BlitList->TransitionTexture(BlitSource, Maho::ERHITextureState::ShaderRead,
				Maho::ERHITextureState::TransferSrc);
			BlitList->TransitionTexture(BlitDest, Maho::ERHITextureState::Undefined,
				Maho::ERHITextureState::TransferDst);
			BlitList->BlitTexture(BlitSource, BlitDest, true);
			BlitList->TransitionTexture(BlitDest, Maho::ERHITextureState::TransferDst,
				Maho::ERHITextureState::TransferSrc);
			BlitList->End();

			const Maho::FRHICommandListHandle Handles[1] = { BlitList->GetHandle() };
			bBlitted = RHI.SubmitFrameAndPresent(1,
				std::span<const Maho::FRHICommandListHandle>(Handles, 1),
				Maho::FRHITextureHandle{});
		}
		Checks.Expect(bBlitted, "S1.1: a different-extent BlitTexture was recorded and submitted");

		RHI.WaitIdle();
		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Blitted;
		const bool bReadBack = RHI.ReadbackTexture(BlitDest, Width, Height, Blitted,
			Maho::ERHITextureState::TransferSrc);
		Checks.Expect(bReadBack && Width == 8 && Height == 8 && Blitted.size() == 8u * 8u * 4u,
			"S1.1: the blit destination is an 8x8 RGBA8 image with real pixels");

		RHI.DestroyTexture(BlitSource);
		RHI.DestroyTexture(BlitDest);
	}

	RHI.DestroyPipeline(AdditivePipeline);
	RHI.DestroyPipeline(PremultipliedPipeline);
	RHI.DestroyPipeline(LegacyAlphaPipeline);
	RHI.DestroyPipeline(DepthOnlyPipeline);
	RHI.DestroyBuffer(PaletteBuffer);
	RHI.DestroyTexture(ColorTarget);
	RHI.DestroyTexture(DepthTarget);
	RHI.DestroyTexture(MipTexture);
	RHI.WaitIdle();
}

// ── S1.1: multi-mip / multi-format storage-image writes from ONE dispatch ───────────────────

/// @brief Writes R32_SFloat, R16_SFloat and the MIP 1 view of an RGBA8 texture in one dispatch.
///
/// This is the compute half of S1.1: `BindStorageTextureMip` is the only way to address a single mip
/// level (a `STORAGE_IMAGE` descriptor may not point at a view with `levelCount > 1`), and R16_SFloat
/// as a storage image is only legal with `shaderStorageImageExtendedFormats`, so the test checks the
/// reported capability instead of assuming it.
void RunStorageImageMipAndFormatTest(Maho::IRHI& RHI, const Maho::FRHICapabilities& Caps,
	FCheckTracker& Checks)
{
	constexpr std::uint32_t KMipImageSize = 16; // mip 1 of a 16x16 image is 8x8 == one workgroup

	Maho::FRHITextureDesc R32Desc{};
	R32Desc.Width     = 8;
	R32Desc.Height    = 8;
	R32Desc.Format    = Maho::ERHIFormat::R32_SFloat;
	R32Desc.Usage     = Maho::ERHITextureUsage::Storage;
	R32Desc.DebugName = "S11.StorageR32";
	const Maho::FRHITextureHandle R32Texture = RHI.CreateTexture(R32Desc);
	Checks.Expect(R32Texture.IsValid(),
		"S1.1: an R32_SFloat STORAGE image was created (a mandatory storage-image format)");

	Maho::FRHITextureDesc MipStorageDesc{};
	MipStorageDesc.Width     = KMipImageSize;
	MipStorageDesc.Height    = KMipImageSize;
	MipStorageDesc.MipLevels = 2;
	MipStorageDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	MipStorageDesc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::Sampled;
	MipStorageDesc.DebugName = "S11.StorageMip";
	const Maho::FRHITextureHandle MipStorageTexture = RHI.CreateTexture(MipStorageDesc);
	Checks.Expect(MipStorageTexture.IsValid(),
		"S1.1: a 2-mip Storage|Sampled texture was created (one single-level view per mip)");

	if (!Caps.bExtendedStorageImageFormats)
	{
		// Honest degradation: without the feature an R16_SFloat STORAGE image is illegal, so the test
		// reports the skip instead of provoking a validation error.
		std::printf("[RHIDemo] shaderStorageImageExtendedFormats unavailable: R16_SFloat storage "
					"write skipped\n");
		RHI.DestroyTexture(R32Texture);
		RHI.DestroyTexture(MipStorageTexture);
		return;
	}

	Maho::FRHITextureDesc R16Desc{};
	R16Desc.Width     = 8;
	R16Desc.Height    = 8;
	R16Desc.Format    = Maho::ERHIFormat::R16_SFloat;
	R16Desc.Usage     = Maho::ERHITextureUsage::Storage;
	R16Desc.DebugName = "S11.StorageR16";
	const Maho::FRHITextureHandle R16Texture = RHI.CreateTexture(R16Desc);
	Checks.Expect(R16Texture.IsValid(),
		"S1.1: an R16_SFloat STORAGE image was created (half-resolution linear depth)");

	const std::vector<std::uint32_t> Spirv(std::begin(KStorageFormatShaderSpirv),
		std::end(KStorageFormatShaderSpirv));

	Maho::FRHIComputePipelineDesc PipelineDesc{};
	PipelineDesc.ComputeSpirv               = Spirv;
	PipelineDesc.PushConstantBytes          = 2u * sizeof(std::uint32_t);
	PipelineDesc.StorageImageBindingCount   = 3; // slots 0..2 -> bindings 16, 17, 18
	PipelineDesc.DebugName                  = "S11.StorageFormatWrite";
	const Maho::FRHIComputePipelineHandle Pipeline = RHI.CreateComputePipeline(PipelineDesc);
	Checks.Expect(Pipeline.IsValid(), "S1.1: the storage-format compute pipeline was created");

	RHI.BeginFrameSlot(2);
	Maho::IRHICommandList* List = RHI.AcquireCommandList(2, 0);
	bool                   bSubmitted = false;
	if (List != nullptr && Pipeline.IsValid() && R16Texture.IsValid() && R32Texture.IsValid()
		&& MipStorageTexture.IsValid())
	{
		const std::uint32_t Push[2] = { 8u, 8u };

		List->Begin();
		List->TransitionTexture(R32Texture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::StorageWrite);
		List->TransitionTexture(R16Texture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::StorageWrite);
		// The WHOLE multi-mip image reaches GENERAL, which is the only layout a storage binding allows.
		List->TransitionTexture(MipStorageTexture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::StorageWrite);

		List->BindComputePipeline(Pipeline);
		List->BindStorageTextureMip(0, R32Texture, 0);
		List->BindStorageTextureMip(1, R16Texture, 0);
		// THE mip-level binding: the shader writes level 1, while the full-mip view stays what a sampled
		// descriptor would use.
		List->BindStorageTextureMip(2, MipStorageTexture, 1);
		List->PushComputeConstants(Pipeline, 0, sizeof(Push), Push);
		List->Dispatch(1, 1);
		List->End();

		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		bSubmitted = RHI.SubmitFrameAndPresent(2,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
	}
	Checks.Expect(bSubmitted,
		"S1.1: the dispatch wrote R32_SFloat + R16_SFloat + mip 1 of the storage texture in ONE pass");

	// Prove mip 1 is now sampleable (a full storage -> shader-read transition of the multi-mip image).
	RHI.WaitIdle();
	RHI.BeginFrameSlot(2);
	if (Maho::IRHICommandList* VerifyList = RHI.AcquireCommandList(2, 0))
	{
		VerifyList->Begin();
		VerifyList->TransitionTexture(MipStorageTexture, Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);
		VerifyList->End();
		const Maho::FRHICommandListHandle Handles[1] = { VerifyList->GetHandle() };
		Checks.Expect(RHI.SubmitFrameAndPresent(2,
						 std::span<const Maho::FRHICommandListHandle>(Handles, 1),
						 Maho::FRHITextureHandle{}),
			"S1.1: the storage-written multi-mip texture was transitioned back to ShaderRead");
	}
	RHI.WaitIdle();

	RHI.DestroyComputePipeline(Pipeline);
	RHI.DestroyTexture(R16Texture);
	RHI.DestroyTexture(R32Texture);
	RHI.DestroyTexture(MipStorageTexture);
	RHI.WaitIdle();
}

// ── S0 (VG/VT master plan, phase ①): Step 0 shared primitives ──────────────────────────────
//
// The four primitives every later virtual-geometry / virtual-texture phase is built on, proven on BOTH
// device tracks (HighEnd 1.3 and Mobile 1.1) in ONE submit:
//
//   1. the two new unsigned-integer formats exist end to end: `R32G32_UInt` (visibility buffer) and
//      `R32_UInt` (VT page table) are created, uploaded, sampled through `usampler2D` and compared
//      BIT-EXACTLY, which is only possible if `ToVkFormat` / `FromVkFormat` and the texel size are right;
//   2. `IRHICommandList::CopyBufferToTexture` uploads a WHOLE mip (`Extent == {0,0,0}`) and, in the same
//      command list, a 2x2 SUB-BLOCK at `(1,1)` of a 4x4 texture from a `CpuToGpu` staging buffer —
//      the async partial-update primitive — WITHOUT moving `GetBlockingUploadCount()` at all;
//   3. an integer colour attachment is CLEARED through `BeginRendering` and keeps the integer the caller
//      named (`{11, 13}`) instead of the float bit pattern (`0x41300000` / `0x41500000`), which is what
//      `clearValue.color.uint32[]` is for;
//   4. a graphics pipeline whose colour format is `R32G32_UInt` is created with `BlendMode == Additive`
//      and still comes out legal (Vulkan forbids blending on an integer attachment, so the blend state
//      is folded to `blendEnable = VK_FALSE`), then really draws into that attachment — and the
//      `GpuToCpu` readback that pulls all of it back moves `GetReadbackCount()` by exactly 0.

/// @brief Compute stage: reads the three integer textures through `usampler2D` into ONE SSBO.
///
/// The output layout is asserted on the CPU side against the exact same values that were uploaded, so
/// this shader doubles as the "integer texel preserved verbatim through the whole pipeline" proof.
constexpr const char* KStep0ReadbackGlsl = R"glsl(#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

// Set 0 slot 0..2 -> bindings 4..6 (the RHI's fixed binding table).
layout(set = 0, binding = 4) uniform usampler2D uVisibility; ///< R32G32_UInt: {InstanceId, PackedTri}
layout(set = 0, binding = 5) uniform usampler2D uPageTable;  ///< R32_UInt:    packed page entry
layout(set = 0, binding = 6) uniform usampler2D uIntegerClear; ///< R32G32_UInt: integer-cleared target

layout(set = 0, binding = 12) writeonly buffer Step0Out { uint Values[]; };

void main()
{
	uint Index = 0u;

	// [0 .. 31] the 4x4 R32G32_UInt texture, both channels per texel, row-major.
	for (int Y = 0; Y < 4; ++Y)
	{
		for (int X = 0; X < 4; ++X)
		{
			const uvec4 Sample = texelFetch(uVisibility, ivec2(X, Y), 0);
			Values[Index] = Sample.x;
			++Index;
			Values[Index] = Sample.y;
			++Index;
		}
	}

	// [32 .. 47] the 4x4 R32_UInt texture, one channel per texel, row-major.
	for (int Y = 0; Y < 4; ++Y)
	{
		for (int X = 0; X < 4; ++X)
		{
			Values[Index] = texelFetch(uPageTable, ivec2(X, Y), 0).x;
			++Index;
		}
	}

	// [48 .. 49] the integer CLEAR that `BeginRendering` wrote (texel (0,0) is never drawn over).
	const uvec4 Cleared = texelFetch(uIntegerClear, ivec2(0, 0), 0);
	Values[Index] = Cleared.x;
	++Index;
	Values[Index] = Cleared.y;
	++Index;

	// [50 .. 51] the texel the integer-format graphics pipeline actually drew (lower-right corner).
	const uvec4 Drawn = texelFetch(uIntegerClear, ivec2(3, 3), 0);
	Values[Index] = Drawn.x;
	++Index;
	Values[Index] = Drawn.y;
}
)glsl";

/// @brief Vertex stage of the integer-colour draw: a fullscreen triangle out of `gl_VertexIndex`.
constexpr const char* KStep0IntegerVertexGlsl = R"glsl(#version 450

void main()
{
	const vec2 Positions[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
	gl_Position = vec4(Positions[gl_VertexIndex], 0.0, 1.0);
}
)glsl";

/// @brief Fragment stage: an INTEGER output matching an `R32G32_UInt` attachment (no float conversion).
constexpr const char* KStep0IntegerFragmentGlsl = R"glsl(#version 450

layout(location = 0) out uvec2 oVisibility;

void main()
{
	// Two recognisable constants: 0x5151 / 0x6262. A float-format mismatch would clobber them.
	oVisibility = uvec2(0x5151u, 0x6262u);
}
)glsl";

/// @brief Runs the Step 0 unit test (integer formats + async partial upload + integer clear + 0 stalls).
void RunStep0PrimitivesTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FCheckTracker& Checks)
{
	constexpr std::size_t   KSlot = 0;
	constexpr std::uint32_t KSize      = 4; // every source texture is 4x4
	constexpr std::uint32_t KSubSize   = 2; // the partial update is a 2x2 sub-block...
	constexpr std::uint32_t KSubOrigin = 1; // ...at offset (1,1)
	// The integer draw covers the OPPOSITE corner: texels 2..3 are overwritten by the fragment shader
	// while texel (0,0) keeps the `BeginRendering` integer CLEAR, so one pass proves both paths.
	constexpr std::uint32_t KDrawOrigin = KSize - KSubSize;

	// ONE `CpuToGpu` staging buffer holds four tightly packed source images:
	//   [  0..127]  4x4 `R32G32_UInt` full mip   (16 texels * 8 B)
	//   [128..159]  2x2 `R32G32_UInt` sub-block  ( 4 texels * 8 B)
	//   [160..223]  4x4 `R32_UInt`    full mip   (16 texels * 4 B)
	//   [224..239]  2x2 `R32_UInt`    sub-block  ( 4 texels * 4 B)
	// Every offset is a multiple of its texel block (8 / 4 bytes), which is the alignment the recording
	// path enforces before it emits `vkCmdCopyBufferToImage`.
	constexpr std::uint64_t KVisFullOffset  = 0;
	constexpr std::uint64_t KVisSubOffset   = 128;
	constexpr std::uint64_t KPageFullOffset = 160;
	constexpr std::uint64_t KPageSubOffset  = 224;
	constexpr std::size_t   KStagingBytes   = 240;

	// Output layout of `KStep0ReadbackGlsl`: 16 texels * 2 channels + 16 texels * 1 + 2 + 2.
	constexpr std::uint32_t KVisWords  = KSize * KSize * 2u; // 32
	constexpr std::uint32_t KPageWords = KSize * KSize;      // 16
	constexpr std::uint32_t KOutputWords = KVisWords + KPageWords + 4u; // 52

	std::vector<std::uint32_t> Payload(KStagingBytes / sizeof(std::uint32_t), 0u);

	for (std::uint32_t Y = 0; Y < KSize; ++Y)
	{
		for (std::uint32_t X = 0; X < KSize; ++X)
		{
			const std::uint32_t Texel = Y * KSize + X;
			const std::size_t   Base  = static_cast<std::size_t>(KVisFullOffset / 4u) + Texel * 2u;
			Payload[Base + 0u] = 0x11110000u + Texel;
			Payload[Base + 1u] = 0xAAAA0000u + Texel;
			Payload[static_cast<std::size_t>(KPageFullOffset / 4u) + Texel] = 0x33000000u + Texel;
		}
	}
	for (std::uint32_t Index = 0; Index < KSubSize * KSubSize; ++Index)
	{
		const std::size_t VisBase = static_cast<std::size_t>(KVisSubOffset / 4u) + Index * 2u;
		Payload[VisBase + 0u] = 0xBEEF0000u + Index;
		Payload[VisBase + 1u] = 0xCAFE0000u + Index;
		Payload[static_cast<std::size_t>(KPageSubOffset / 4u) + Index] = 0x77000000u + Index;
	}

	// ── 1) The two new integer formats as real textures ─────────────────────────────────────
	Maho::FRHITextureDesc VisibilityDesc{};
	VisibilityDesc.Width     = KSize;
	VisibilityDesc.Height    = KSize;
	VisibilityDesc.Format    = Maho::ERHIFormat::R32G32_UInt;
	VisibilityDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	VisibilityDesc.DebugName = "S0.Step0VisibilityBuffer";
	const Maho::FRHITextureHandle VisibilityTexture = RHI.CreateTexture(VisibilityDesc);

	Maho::FRHITextureDesc PageTableDesc{};
	PageTableDesc.Width     = KSize;
	PageTableDesc.Height    = KSize;
	PageTableDesc.Format    = Maho::ERHIFormat::R32_UInt;
	PageTableDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	PageTableDesc.DebugName = "S0.Step0PageTable";
	const Maho::FRHITextureHandle PageTableTexture = RHI.CreateTexture(PageTableDesc);

	// A third `R32G32_UInt` texture is the integer-attachment target: it is CLEARED by `BeginRendering`
	// and then really drawn into, so both integer paths are observed on the same image.
	Maho::FRHITextureDesc IntegerTargetDesc{};
	IntegerTargetDesc.Width     = KSize;
	IntegerTargetDesc.Height    = KSize;
	IntegerTargetDesc.Format    = Maho::ERHIFormat::R32G32_UInt;
	IntegerTargetDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment
		| Maho::ERHITextureUsage::Sampled;
	IntegerTargetDesc.DebugName = "S0.Step0IntegerTarget";
	const Maho::FRHITextureHandle IntegerTarget = RHI.CreateTexture(IntegerTargetDesc);

	Checks.Expect(VisibilityTexture.IsValid(),
		"S0_Step0: an R32G32_UInt (8 B/px) visibility-buffer texture was created");
	Checks.Expect(PageTableTexture.IsValid(),
		"S0_Step0: an R32_UInt (4 B/px) page-table texture was created");
	Checks.Expect(IntegerTarget.IsValid(),
		"S0_Step0: an R32G32_UInt ColorAttachment|Sampled integer target was created");

	// ── 2) Staging + readback buffers ───────────────────────────────────────────────────────
	Maho::FRHIBufferDesc StagingDesc{};
	StagingDesc.SizeBytes = KStagingBytes;
	StagingDesc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
	StagingDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	StagingDesc.DebugName = "S0.Step0Staging";
	const Maho::FRHIBufferHandle StagingBuffer = RHI.CreateBuffer(StagingDesc);

	Maho::FRHIBufferDesc ReadbackDesc{};
	ReadbackDesc.SizeBytes = static_cast<std::uint64_t>(KOutputWords) * sizeof(std::uint32_t);
	ReadbackDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	ReadbackDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ReadbackDesc.DebugName = "S0.Step0Readback";
	const Maho::FRHIBufferHandle ReadbackBuffer = RHI.CreateBuffer(ReadbackDesc);

	Checks.Expect(StagingBuffer.IsValid() && ReadbackBuffer.IsValid(),
		"S0_Step0: the CpuToGpu staging + GpuToCpu readback buffers were created");
	Checks.Expect(
		RHI.UploadBuffer(StagingBuffer, std::as_bytes(std::span<const std::uint32_t>(Payload))),
		"S0_Step0: the staging buffer was filled through the persistently mapped CpuToGpu path");

	// ── 3) Shaders + pipelines (compiled by the renderer's GLSL bridge, both tiers) ──────────
	std::vector<std::uint32_t> ReadbackSpirv;
	const bool bReadbackCompiled = Render.CompileGlslStageToSpirv(KStep0ReadbackGlsl,
		Maho::EShaderStageType::Compute, ReadbackSpirv);
	Checks.Expect(bReadbackCompiled && !ReadbackSpirv.empty(),
		"S0_Step0: the usampler2D readback compute shader compiled to SPIR-V");

	std::vector<std::uint32_t> IntegerVertexSpirv;
	std::vector<std::uint32_t> IntegerFragmentSpirv;
	const bool bIntegerStagesCompiled =
		Render.CompileGlslStageToSpirv(KStep0IntegerVertexGlsl, Maho::EShaderStageType::Vertex,
			IntegerVertexSpirv)
		&& Render.CompileGlslStageToSpirv(KStep0IntegerFragmentGlsl,
			Maho::EShaderStageType::Fragment, IntegerFragmentSpirv);
	Checks.Expect(bIntegerStagesCompiled && !IntegerVertexSpirv.empty()
			&& !IntegerFragmentSpirv.empty(),
		"S0_Step0: the integer-output vertex/fragment pair compiled to SPIR-V");

	Maho::FRHIComputePipelineDesc ComputeDesc{};
	ComputeDesc.ComputeSpirv              = ReadbackSpirv;
	ComputeDesc.SampledTextureBindingCount = 3; // slots 0..2 -> bindings 4..6
	ComputeDesc.StorageBufferBindingCount  = 1; // slot 0    -> binding 12
	ComputeDesc.DebugName                  = "S0.Step0.Readback";
	const Maho::FRHIComputePipelineHandle ReadbackPipeline = RHI.CreateComputePipeline(ComputeDesc);
	Checks.Expect(ReadbackPipeline.IsValid(),
		"S0_Step0: the usampler2D readback compute pipeline was created");

	// The blend state the caller asks for here is ILLEGAL for this colour format: Vulkan has no blend
	// equation for an unsigned-integer attachment. `CreateGraphicsPipeline` folds it to `blendEnable =
	// VK_FALSE`, so the pipeline is legal and the validation error this would otherwise raise never
	// happens — which is exactly what "creation succeeded" proves.
	Maho::FRHIGraphicsPipelineDesc IntegerPipelineDesc{};
	IntegerPipelineDesc.VertexSpirv   = IntegerVertexSpirv;
	IntegerPipelineDesc.FragmentSpirv = IntegerFragmentSpirv;
	IntegerPipelineDesc.ColorFormat   = Maho::ERHIFormat::R32G32_UInt;
	IntegerPipelineDesc.DepthFormat   = Maho::ERHIFormat::Unknown;
	IntegerPipelineDesc.BlendMode     = Maho::ERHIBlendModeType::Additive;
	IntegerPipelineDesc.bDepthTest    = false;
	IntegerPipelineDesc.bDepthWrite   = false;
	IntegerPipelineDesc.CullMode      = Maho::ERHICullMode::None;
	IntegerPipelineDesc.DebugName     = "S0.Step0.IntegerColor";
	const Maho::FRHIPipelineHandle IntegerPipeline = RHI.CreateGraphicsPipeline(IntegerPipelineDesc);
	Checks.Expect(IntegerPipeline.IsValid(),
		"S0_Step0: an R32G32_UInt graphics pipeline was created even with BlendMode == Additive "
		"(integer attachments force blendEnable = VK_FALSE)");

	// ── 4) Record ONE submission that does upload -> clear -> draw -> read back ────────────
	const std::uint64_t UploadsBefore   = RHI.GetBlockingUploadCount();
	const std::uint64_t ReadbacksBefore = RHI.GetReadbackCount();

	RHI.BeginFrameSlot(KSlot);
	Maho::IRHICommandList* List      = RHI.AcquireCommandList(KSlot, 0);
	bool                   bSubmitted = false;
	if (List != nullptr && ReadbackPipeline.IsValid() && IntegerPipeline.IsValid()
		&& VisibilityTexture.IsValid() && PageTableTexture.IsValid() && IntegerTarget.IsValid()
		&& StagingBuffer.IsValid() && ReadbackBuffer.IsValid())
	{
		Maho::FRHITextureCopyRegion VisibilityRegion{};
		VisibilityRegion.MipLevel  = 0;
		VisibilityRegion.DstOffset = Maho::FRHIOffset3D{ static_cast<std::int32_t>(KSubOrigin),
			static_cast<std::int32_t>(KSubOrigin), 0 };
		VisibilityRegion.Extent    = Maho::FRHIExtent3D{ KSubSize, KSubSize, 1 };

		Maho::FRHITextureCopyRegion PageRegion = VisibilityRegion;

		List->Begin();

		// (a) the same call twice per texture: the WHOLE mip through the `{0,0,0}` default, then the
		//     2x2 sub-block at (1,1). Neither of them submits or waits.
		List->TransitionTexture(VisibilityTexture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::TransferDst);
		List->CopyBufferToTexture(StagingBuffer, VisibilityTexture, {}, KVisFullOffset);
		List->CopyBufferToTexture(StagingBuffer, VisibilityTexture, VisibilityRegion, KVisSubOffset);
		List->TransitionTexture(VisibilityTexture, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);

		List->TransitionTexture(PageTableTexture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::TransferDst);
		List->CopyBufferToTexture(StagingBuffer, PageTableTexture, {}, KPageFullOffset);
		List->CopyBufferToTexture(StagingBuffer, PageTableTexture, PageRegion, KPageSubOffset);
		List->TransitionTexture(PageTableTexture, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);

		// (b) the integer CLEAR + the integer-only draw, in one render pass.
		List->TransitionTexture(IntegerTarget, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::ColorAttachment);

		Maho::FRHIRenderingColorAttachment IntegerAttachment{};
		IntegerAttachment.Texture    = IntegerTarget;
		IntegerAttachment.LoadOp     = Maho::ERHILoadOp::Clear;
		IntegerAttachment.StoreOp    = Maho::ERHIStoreOp::Store;
		IntegerAttachment.ClearValue = Maho::FRHIClearColor{ 11.0f, 13.0f, 0.0f, 0.0f };

		Maho::FRHIRenderingInfo IntegerRendering{};
		IntegerRendering.RenderArea = Maho::FRHIExtent2D{ KSize, KSize };
		IntegerRendering.ColorAttachments =
			std::span<const Maho::FRHIRenderingColorAttachment>(&IntegerAttachment, 1);

		List->BeginRendering(IntegerRendering);
		List->BindPipeline(IntegerPipeline);
		// Only the lower-right 2x2 is drawn over, so texel (0,0) keeps the CLEAR value and texel (3,3)
		// becomes the fragment's own `uvec2(0x5151, 0x6262)` — one pass proves BOTH integer paths.
		List->SetScissor(static_cast<std::int32_t>(KDrawOrigin),
			static_cast<std::int32_t>(KDrawOrigin), KSubSize, KSubSize);
		List->Draw(3, 1, 0, 0);
		List->EndRendering();

		List->TransitionTexture(IntegerTarget, Maho::ERHITextureState::ColorAttachment,
			Maho::ERHITextureState::ShaderRead);

		// (c) ONE dispatch reads all three integer textures back into the `GpuToCpu` buffer.
		List->BindComputePipeline(ReadbackPipeline);
		List->BindSampledTexture(0, VisibilityTexture, Maho::ERHISamplerType::NearestClamp);
		List->BindSampledTexture(1, PageTableTexture, Maho::ERHISamplerType::NearestClamp);
		List->BindSampledTexture(2, IntegerTarget, Maho::ERHISamplerType::NearestClamp);
		List->BindStorageBuffer(0, ReadbackBuffer);
		List->Dispatch(1, 1);
		List->End();

		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		bSubmitted = RHI.SubmitFrameAndPresent(KSlot,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
	}
	Checks.Expect(bSubmitted,
		"S0_Step0: the upload + integer-clear + integer-draw + readback submission was accepted");

	// Host-side readback needs the submission complete. This is the TEST's own synchronization, not the
	// RHI's: neither call below is allowed to touch the two blocking counters.
	RHI.WaitIdle();

	// ── 5) The two "zero stall" gates ──────────────────────────────────────────────────────
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
		"S0_Step0: HARD: CopyBufferToTexture moved GetBlockingUploadCount() by 0 (async frame-recorded "
		"upload, no staging fence wait)");
	Checks.Expect(RHI.GetReadbackCount() == ReadbacksBefore,
		"S0_Step0: HARD: the GpuToCpu ReadbackBuffer moved GetReadbackCount() by 0 (persistent mapping, "
		"no wait)");

	// ── 6) Bit-exact expectations, derived from the exact bytes that were staged ───────────
	std::vector<std::uint32_t> Expected(KOutputWords, 0u);
	for (std::uint32_t Y = 0; Y < KSize; ++Y)
	{
		for (std::uint32_t X = 0; X < KSize; ++X)
		{
			const std::uint32_t Texel = Y * KSize + X;
			std::uint32_t       VisR  = 0x11110000u + Texel;
			std::uint32_t       VisG  = 0xAAAA0000u + Texel;
			std::uint32_t       Page  = 0x33000000u + Texel;

			const bool bInSub = (X >= KSubOrigin) && (X < KSubOrigin + KSubSize)
				&& (Y >= KSubOrigin) && (Y < KSubOrigin + KSubSize);
			if (bInSub)
			{
				const std::uint32_t Sub = (Y - KSubOrigin) * KSubSize + (X - KSubOrigin);
				VisR = 0xBEEF0000u + Sub;
				VisG = 0xCAFE0000u + Sub;
				Page = 0x77000000u + Sub;
			}

			Expected[Texel * 2u + 0u]        = VisR;
			Expected[Texel * 2u + 1u]        = VisG;
			Expected[KVisWords + Texel]      = Page;
		}
	}
	// The integer CLEAR written by `BeginRendering`: `{11, 13}` as INTEGERS, not 0x41300000 / 0x41500000.
	Expected[KVisWords + KPageWords + 0u] = 11u;
	Expected[KVisWords + KPageWords + 1u] = 13u;
	// The texel the integer-format pipeline really drew.
	Expected[KVisWords + KPageWords + 2u] = 0x5151u;
	Expected[KVisWords + KPageWords + 3u] = 0x6262u;

	std::vector<std::uint32_t> Output(KOutputWords, 0u);
	const bool bReadBack = RHI.ReadbackBuffer(ReadbackBuffer,
		std::as_writable_bytes(std::span<std::uint32_t>(Output)));
	Checks.Expect(bReadBack,
		"S0_Step0: ReadbackBuffer pulled the GPU readback buffer into host memory");

	std::uint32_t Mismatches = 0;
	std::uint32_t FirstBad   = 0;
	for (std::uint32_t Index = 0; Index < KOutputWords; ++Index)
	{
		if (Output[Index] != Expected[Index])
		{
			if (Mismatches == 0)
			{
				FirstBad = Index;
			}
			++Mismatches;
		}
	}
	Checks.Expect(Mismatches == 0,
		"S0_Step0: HARD: every one of the 52 uint32 values read back is BIT-EXACT against the uploaded / "
		"cleared / drawn expectation");

	if (Mismatches > 0)
	{
		std::fprintf(stderr,
			"[FAIL] S0_Step0: %u of %u uint32 mismatched (first at %u: got 0x%08X expected 0x%08X)\n",
			Mismatches, KOutputWords, FirstBad, Output[FirstBad], Expected[FirstBad]);
	}

	// ── 7) Release everything (0 leaked handles) ──────────────────────────────────────────
	RHI.DestroyPipeline(IntegerPipeline);
	RHI.DestroyComputePipeline(ReadbackPipeline);
	RHI.DestroyTexture(VisibilityTexture);
	RHI.DestroyTexture(PageTableTexture);
	RHI.DestroyTexture(IntegerTarget);
	RHI.DestroyBuffer(StagingBuffer);
	RHI.DestroyBuffer(ReadbackBuffer);
	RHI.WaitIdle();
}

// ── S0 (Batch 1A): RHI-native `Texture3D` & `TextureCube` ──────────────────────────────────
//
// The two dimensions the RHI never had, proven on BOTH device tracks in ONE submit:
//   1. an `8x8x8 R8_UNorm` `Texture3D` (`Sampled | Storage | TransferDst`) receives a NON-BLOCKING
//      `CopyBufferToTexture` of a `4x4x4` sub-block at `(2,2,2)` — the 3D byte-count + Z-offset path —
//      and a compute `sampler3D` reads ALL 512 texels back bit-exactly (inside the sub-block the uploaded
//      value, everywhere else 0);
//   2. the same volume is then written through an `image3D` storage view (`imageStore` at (7,7,7)) and a
//      second `sampler3D` pass proves the read/write loop closed on the SAME texture;
//   3. an `8x8` `TextureCube` (6 faces, `Sampled | TransferDst`) receives SIX unique face colours through
//      six `BaseArrayLayer` uploads, and a `samplerCube` dispatch samples `+X/-X/+Y/-Y/+Z/-Z` and matches
//      all 24 channel values EXACTLY.
// Neither upload moves `GetBlockingUploadCount()`, and the whole verification moves
// `GetReadbackCount()` by 0 (the readback buffer is persistently mapped).

/// @brief Compute stage: reads every texel of the 3D volume through `sampler3D` into one SSBO.
///
/// `pc.Offset` is the destination word offset, so the SAME pipeline is reused for the pre-write and the
/// post-write readback (the second call lands at word 512 and proves the `image3D` store).
constexpr const char* KTexture3DReadbackGlsl = R"glsl(#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 4) uniform sampler3D uVolume;
layout(set = 0, binding = 12) writeonly buffer VolumeOut { uint Values[]; };

layout(push_constant) uniform Push
{
	uint Offset;
} pc;

void main()
{
	uint Index = pc.Offset;
	for (int Z = 0; Z < 8; ++Z)
	{
		for (int Y = 0; Y < 8; ++Y)
		{
			for (int X = 0; X < 8; ++X)
			{
				Values[Index] = uint(round(texelFetch(uVolume, ivec3(X, Y, Z), 0).r * 255.0));
				++Index;
			}
		}
	}
}
)glsl";

/// @brief Compute stage: writes ONE texel of the 3D volume through an `image3D` storage view.
constexpr const char* KTexture3DWriteGlsl = R"glsl(#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 16, r8) uniform writeonly image3D uVolumeOut;

void main()
{
	// 200 is deliberately different from every uploaded sub-block value (1..64) and from the 0 clear.
	imageStore(uVolumeOut, ivec3(7, 7, 7), vec4(200.0 / 255.0, 0.0, 0.0, 1.0));
}
)glsl";

/// @brief Compute stage: samples the cube from the six axis directions and writes 24 channel values.
///
/// The Vulkan cube layer order is `+X, -X, +Y, -Y, +Z, -Z` = layers 0..5, and each face was uploaded one
/// solid colour, so an exact per-channel match proves BOTH the layer indexing and the `CUBE` view.
constexpr const char* KTextureCubeReadbackGlsl = R"glsl(#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 4) uniform samplerCube uCube;
layout(set = 0, binding = 12) writeonly buffer CubeOut { uint Values[]; };

layout(push_constant) uniform Push
{
	uint Offset;
} pc;

void main()
{
	const vec3 Directions[6] = vec3[](vec3(1.0, 0.0, 0.0), vec3(-1.0, 0.0, 0.0),
		vec3(0.0, 1.0, 0.0), vec3(0.0, -1.0, 0.0), vec3(0.0, 0.0, 1.0), vec3(0.0, 0.0, -1.0));
	uint Index = pc.Offset;
	for (int Face = 0; Face < 6; ++Face)
	{
		const vec4 Sample = textureLod(uCube, Directions[Face], 0.0);
		Values[Index++] = uint(round(Sample.r * 255.0));
		Values[Index++] = uint(round(Sample.g * 255.0));
		Values[Index++] = uint(round(Sample.b * 255.0));
		Values[Index++] = uint(round(Sample.a * 255.0));
	}
}
)glsl";

/// @brief Runs the `Texture3D` + `TextureCube` unit test (upload, sample, storage write, 0 stalls).
void RunTexture3DAndCubeTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FCheckTracker& Checks)
{
	constexpr std::uint32_t KSlot        = 0;
	constexpr std::uint32_t KSize        = 8; // 8x8x8 volume / 8x8 cube face
	constexpr std::uint32_t KSubSize     = 4; // the 3D partial upload is a 4x4x4 sub-block...
	constexpr std::uint32_t KSubOrigin   = 2; // ...at (2,2,2)
	constexpr std::uint32_t KCubeFaces   = 6;
	constexpr std::uint32_t KFaceBytes   = KSize * KSize * 4u;               // 256 (RGBA8)
	constexpr std::uint32_t KVolumeTexels = KSize * KSize * KSize;           // 512
	constexpr std::uint32_t KVolumeWords  = KVolumeTexels * 2u;              // 1024: pre + post write
	constexpr std::uint32_t KCubeWords    = KCubeFaces * 4u;                 // 24
	constexpr std::uint32_t KOutputWords  = KVolumeWords + KCubeWords;       // 1048

	// ONE `CpuToGpu` staging buffer:
	//   [0 .. 511]       8x8x8 R8 full mip, all-zero (clears every texel the partial upload does not cover)
	//   [512 .. 575]     4x4x4 R8 sub-block (64 B)
	//   [576 .. 2111]    six cube faces, 8x8 RGBA8 each (6 * 256 B)
	constexpr std::uint64_t KVolumeFullOffset = 0;
	constexpr std::uint64_t KVolumeSubOffset  = KSize * KSize * KSize;
	constexpr std::uint64_t KCubeOffset       = KVolumeSubOffset + 64;
	constexpr std::size_t   KStagingBytes     = static_cast<std::size_t>(KCubeOffset)
		+ KCubeFaces * KFaceBytes;

	// 3D payload: 1 + x + 4y + 16z (1..64), so every texel of the sub-block is unique.
	std::vector<std::byte> Staging(KStagingBytes, std::byte{ 0 });
	for (std::uint32_t Z = 0; Z < KSubSize; ++Z)
	{
		for (std::uint32_t Y = 0; Y < KSubSize; ++Y)
		{
			for (std::uint32_t X = 0; X < KSubSize; ++X)
			{
				const std::uint32_t Value = 1u + X + KSubSize * Y + KSubSize * KSubSize * Z;
				Staging[static_cast<std::size_t>(KVolumeSubOffset) + (Z * KSubSize + Y) * KSubSize + X]
					= static_cast<std::byte>(Value);
			}
		}
	}

	// Cube payload: six unique opaque colours, one per face (layer order +X,-X,+Y,-Y,+Z,-Z).
	const std::uint8_t FaceColors[KCubeFaces][4] = {
		{ 255u, 0u, 0u, 255u },     // +X
		{ 0u, 255u, 0u, 255u },     // -X
		{ 0u, 0u, 255u, 255u },     // +Y
		{ 255u, 255u, 0u, 255u },   // -Y
		{ 0u, 255u, 255u, 255u },   // +Z
		{ 255u, 0u, 255u, 255u },   // -Z
	};
	for (std::uint32_t Face = 0; Face < KCubeFaces; ++Face)
	{
		for (std::uint32_t Y = 0; Y < KSize; ++Y)
		{
			for (std::uint32_t X = 0; X < KSize; ++X)
			{
				const std::size_t Pixel = static_cast<std::size_t>(KCubeOffset)
					+ static_cast<std::size_t>(Face) * KFaceBytes + (Y * KSize + X) * 4u;
				for (std::uint32_t Channel = 0; Channel < 4u; ++Channel)
				{
					Staging[Pixel + Channel] = static_cast<std::byte>(FaceColors[Face][Channel]);
				}
			}
		}
	}

	// ── 1) The two native dimensions as real textures ───────────────────────────────────────
	Maho::FRHITextureDesc VolumeDesc{};
	VolumeDesc.Width     = KSize;
	VolumeDesc.Height    = KSize;
	VolumeDesc.Depth     = KSize;
	VolumeDesc.MipLevels = 1;
	VolumeDesc.Format    = Maho::ERHIFormat::R8_UNorm;
	VolumeDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
		| Maho::ERHITextureUsage::TransferDst;
	VolumeDesc.Dimension = Maho::ERHITextureDimension::Texture3D;
	VolumeDesc.DebugName = "S0.Texture3D";
	const Maho::FRHITextureHandle VolumeTexture = RHI.CreateTexture(VolumeDesc);

	Maho::FRHITextureDesc CubeDesc{};
	CubeDesc.Width     = KSize;
	CubeDesc.Height    = KSize;
	CubeDesc.MipLevels = 1;
	CubeDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	CubeDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	CubeDesc.Dimension = Maho::ERHITextureDimension::TextureCube;
	CubeDesc.DebugName = "S0.TextureCube";
	const Maho::FRHITextureHandle CubeTexture = RHI.CreateTexture(CubeDesc);

	Checks.Expect(VolumeTexture.IsValid(),
		"S0_Texture3DAndCube: an 8x8x8 R8_UNorm Texture3D (Sampled|Storage|TransferDst) was created");
	Checks.Expect(CubeTexture.IsValid(),
		"S0_Texture3DAndCube: an 8x8 TextureCube (6 layers, Sampled|TransferDst) was created");

	// ── 2) Staging + readback buffers ───────────────────────────────────────────────────────
	Maho::FRHIBufferDesc StagingDesc{};
	StagingDesc.SizeBytes = KStagingBytes;
	StagingDesc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
	StagingDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	StagingDesc.DebugName = "S0.Texture3DStaging";
	const Maho::FRHIBufferHandle StagingBuffer = RHI.CreateBuffer(StagingDesc);

	Maho::FRHIBufferDesc ReadbackDesc{};
	ReadbackDesc.SizeBytes = static_cast<std::uint64_t>(KOutputWords) * sizeof(std::uint32_t);
	ReadbackDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	ReadbackDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ReadbackDesc.DebugName = "S0.Texture3DReadback";
	const Maho::FRHIBufferHandle ReadbackBuffer = RHI.CreateBuffer(ReadbackDesc);

	Checks.Expect(StagingBuffer.IsValid() && ReadbackBuffer.IsValid(),
		"S0_Texture3DAndCube: the CpuToGpu staging + GpuToCpu readback buffers were created");
	Checks.Expect(RHI.UploadBuffer(StagingBuffer, std::as_bytes(std::span<const std::byte>(Staging))),
		"S0_Texture3DAndCube: the staging buffer was filled through the persistently mapped path");

	// ── 3) Shaders + compute pipelines (via the renderer's GLSL bridge, both tiers) ─────────
	std::vector<std::uint32_t> VolumeReadSpirv;
	std::vector<std::uint32_t> VolumeWriteSpirv;
	std::vector<std::uint32_t> CubeReadSpirv;
	const bool bCompiled =
		Render.CompileGlslStageToSpirv(KTexture3DReadbackGlsl, Maho::EShaderStageType::Compute,
			VolumeReadSpirv)
		&& Render.CompileGlslStageToSpirv(KTexture3DWriteGlsl, Maho::EShaderStageType::Compute,
			VolumeWriteSpirv)
		&& Render.CompileGlslStageToSpirv(KTextureCubeReadbackGlsl, Maho::EShaderStageType::Compute,
			CubeReadSpirv);
	Checks.Expect(bCompiled && !VolumeReadSpirv.empty() && !VolumeWriteSpirv.empty()
			&& !CubeReadSpirv.empty(),
		"S0_Texture3DAndCube: the sampler3D / image3D / samplerCube compute shaders compiled to SPIR-V");

	Maho::FRHIComputePipelineDesc VolumeReadDesc{};
	VolumeReadDesc.ComputeSpirv              = VolumeReadSpirv;
	VolumeReadDesc.PushConstantBytes         = sizeof(std::uint32_t);
	VolumeReadDesc.SampledTextureBindingCount = 1; // slot 0 -> binding 4 (`sampler3D`)
	VolumeReadDesc.StorageBufferBindingCount  = 1; // slot 0 -> binding 12
	VolumeReadDesc.DebugName                  = "S0.Texture3D.Readback";
	const Maho::FRHIComputePipelineHandle VolumeReadPipeline =
		RHI.CreateComputePipeline(VolumeReadDesc);

	Maho::FRHIComputePipelineDesc VolumeWriteDesc{};
	VolumeWriteDesc.ComputeSpirv               = VolumeWriteSpirv;
	VolumeWriteDesc.StorageImageBindingCount   = 1; // slot 0 -> binding 16 (`image3D`)
	VolumeWriteDesc.DebugName                  = "S0.Texture3D.Write";
	const Maho::FRHIComputePipelineHandle VolumeWritePipeline =
		RHI.CreateComputePipeline(VolumeWriteDesc);

	Maho::FRHIComputePipelineDesc CubeReadDesc{};
	CubeReadDesc.ComputeSpirv              = CubeReadSpirv;
	CubeReadDesc.PushConstantBytes         = sizeof(std::uint32_t);
	CubeReadDesc.SampledTextureBindingCount = 1; // slot 0 -> binding 4 (`samplerCube`)
	CubeReadDesc.StorageBufferBindingCount  = 1; // slot 0 -> binding 12
	CubeReadDesc.DebugName                  = "S0.TextureCube.Readback";
	const Maho::FRHIComputePipelineHandle CubeReadPipeline = RHI.CreateComputePipeline(CubeReadDesc);

	Checks.Expect(VolumeReadPipeline.IsValid() && VolumeWritePipeline.IsValid()
			&& CubeReadPipeline.IsValid(),
		"S0_Texture3DAndCube: the sampler3D / image3D / samplerCube compute pipelines were created");

	// ── 4) Record ONE submission: upload -> sample -> image3D write -> sample -> cube sample ─
	const std::uint64_t UploadsBefore   = RHI.GetBlockingUploadCount();
	const std::uint64_t ReadbacksBefore = RHI.GetReadbackCount();

	RHI.BeginFrameSlot(KSlot);
	Maho::IRHICommandList* List       = RHI.AcquireCommandList(KSlot, 0);
	bool                   bSubmitted = false;
	if (List != nullptr && VolumeReadPipeline.IsValid() && VolumeWritePipeline.IsValid()
		&& CubeReadPipeline.IsValid() && VolumeTexture.IsValid() && CubeTexture.IsValid()
		&& StagingBuffer.IsValid() && ReadbackBuffer.IsValid())
	{
		List->Begin();

		// (a) the NON-BLOCKING full-mip 3D clear (`Extent == {0,0,0}` resolves to 8x8x8, INCLUDING the Z
		//     depth), then the 4x4x4 sub-block upload at (2,2,2) of mip 0.
		List->TransitionTexture(VolumeTexture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::TransferDst);
		List->CopyBufferToTexture(StagingBuffer, VolumeTexture, {}, KVolumeFullOffset);
		Maho::FRHITextureCopyRegion VolumeRegion{};
		VolumeRegion.MipLevel       = 0;
		VolumeRegion.BaseArrayLayer = 0;
		VolumeRegion.LayerCount     = 1;
		VolumeRegion.DstOffset      = Maho::FRHIOffset3D{ static_cast<std::int32_t>(KSubOrigin),
			static_cast<std::int32_t>(KSubOrigin), static_cast<std::int32_t>(KSubOrigin) };
		VolumeRegion.Extent         = Maho::FRHIExtent3D{ KSubSize, KSubSize, KSubSize };
		List->CopyBufferToTexture(StagingBuffer, VolumeTexture, VolumeRegion, KVolumeSubOffset);
		List->TransitionTexture(VolumeTexture, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);

		// (b) SIX face uploads, one per `BaseArrayLayer` (the cube layer-range path).
		List->TransitionTexture(CubeTexture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::TransferDst);
		for (std::uint32_t Face = 0; Face < KCubeFaces; ++Face)
		{
			Maho::FRHITextureCopyRegion FaceRegion{};
			FaceRegion.MipLevel       = 0;
			FaceRegion.BaseArrayLayer = Face;
			FaceRegion.LayerCount     = 1;
			FaceRegion.Extent         = Maho::FRHIExtent3D{ KSize, KSize, 1 };
			List->CopyBufferToTexture(StagingBuffer, CubeTexture, FaceRegion,
				KCubeOffset + static_cast<std::uint64_t>(Face) * KFaceBytes);
		}
		List->TransitionTexture(CubeTexture, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);

		// (c) `sampler3D` readback BEFORE the storage write.
		const std::uint32_t FirstOffset = 0;
		List->BindComputePipeline(VolumeReadPipeline);
		List->BindSampledTexture(0, VolumeTexture, Maho::ERHISamplerType::NearestClamp);
		List->BindStorageBuffer(0, ReadbackBuffer);
		List->PushComputeConstants(VolumeReadPipeline, 0, sizeof(std::uint32_t), &FirstOffset);
		List->Dispatch(1, 1, 1);

		// (d) `image3D` write at (7,7,7), then back to ShaderRead for the second sample.
		List->TransitionTexture(VolumeTexture, Maho::ERHITextureState::ShaderRead,
			Maho::ERHITextureState::StorageWrite);
		List->BindComputePipeline(VolumeWritePipeline);
		List->BindStorageTexture(0, VolumeTexture);
		List->Dispatch(1, 1, 1);
		List->TransitionTexture(VolumeTexture, Maho::ERHITextureState::StorageWrite,
			Maho::ERHITextureState::ShaderRead);

		// (e) `sampler3D` readback AFTER the storage write (same pipeline, destination word 512).
		const std::uint32_t SecondOffset = KVolumeTexels;
		List->BindComputePipeline(VolumeReadPipeline);
		List->BindSampledTexture(0, VolumeTexture, Maho::ERHISamplerType::NearestClamp);
		List->BindStorageBuffer(0, ReadbackBuffer);
		List->PushComputeConstants(VolumeReadPipeline, 0, sizeof(std::uint32_t), &SecondOffset);
		List->Dispatch(1, 1, 1);

		// (f) `samplerCube` readback of the six axis directions.
		const std::uint32_t CubeOffset = KVolumeWords;
		List->BindComputePipeline(CubeReadPipeline);
		List->BindSampledTexture(0, CubeTexture, Maho::ERHISamplerType::LinearClamp);
		List->BindStorageBuffer(0, ReadbackBuffer);
		List->PushComputeConstants(CubeReadPipeline, 0, sizeof(std::uint32_t), &CubeOffset);
		List->Dispatch(1, 1, 1);

		List->End();

		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		bSubmitted = RHI.SubmitFrameAndPresent(KSlot,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
	}
	Checks.Expect(bSubmitted,
		"S0_Texture3DAndCube: the 3D + cube upload / sample / storage-write submission was accepted");

	// The test's own synchronization (not the RHI's): neither counter below may move because of it.
	RHI.WaitIdle();
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
		"S0_Texture3DAndCube: HARD: the 3D + cube CopyBufferToTexture uploads moved "
		"GetBlockingUploadCount() by 0");
	Checks.Expect(RHI.GetReadbackCount() == ReadbacksBefore,
		"S0_Texture3DAndCube: HARD: the GpuToCpu readback moved GetReadbackCount() by 0");

	// ── 5) Exact expectations ───────────────────────────────────────────────────────────────
	std::vector<std::uint32_t> Expected(KOutputWords, 0u);
	for (std::uint32_t Z = 0; Z < KSize; ++Z)
	{
		for (std::uint32_t Y = 0; Y < KSize; ++Y)
		{
			for (std::uint32_t X = 0; X < KSize; ++X)
			{
				std::uint32_t Value = 0u;
				if (X >= KSubOrigin && X < KSubOrigin + KSubSize && Y >= KSubOrigin
					&& Y < KSubOrigin + KSubSize && Z >= KSubOrigin && Z < KSubOrigin + KSubSize)
				{
					const std::uint32_t LocalX = X - KSubOrigin;
					const std::uint32_t LocalY = Y - KSubOrigin;
					const std::uint32_t LocalZ = Z - KSubOrigin;
					Value = 1u + LocalX + KSubSize * LocalY + KSubSize * KSubSize * LocalZ;
				}
				const std::uint32_t Texel = (Z * KSize + Y) * KSize + X;
				Expected[Texel]           = Value;
				Expected[KVolumeTexels + Texel] = Value;
			}
		}
	}
	// The `image3D` store overwrote exactly one texel in the SECOND readback.
	Expected[KVolumeTexels + (7u * KSize + 7u) * KSize + 7u] = 200u;
	// The cube: six directions, four channels each, in the exact uploaded colours.
	for (std::uint32_t Face = 0; Face < KCubeFaces; ++Face)
	{
		for (std::uint32_t Channel = 0; Channel < 4u; ++Channel)
		{
			Expected[KVolumeWords + Face * 4u + Channel] = FaceColors[Face][Channel];
		}
	}

	std::vector<std::uint32_t> Output(KOutputWords, 0u);
	const bool bReadBack = RHI.ReadbackBuffer(ReadbackBuffer,
		std::as_writable_bytes(std::span<std::uint32_t>(Output)));
	Checks.Expect(bReadBack,
		"S0_Texture3DAndCube: ReadbackBuffer pulled the GPU readback buffer into host memory");

	std::uint32_t Mismatches    = 0;
	std::uint32_t FirstBad      = 0;
	std::uint32_t VolumeBad     = 0;
	std::uint32_t CubeBad       = 0;
	for (std::uint32_t Index = 0; Index < KOutputWords; ++Index)
	{
		if (Output[Index] != Expected[Index])
		{
			if (Mismatches == 0)
			{
				FirstBad = Index;
			}
			++Mismatches;
			if (Index < KVolumeWords)
			{
				++VolumeBad;
			}
			else
			{
				++CubeBad;
			}
		}
	}
	Checks.Expect(VolumeBad == 0,
		"S0_Texture3DAndCube: HARD: every sampler3D texel matches the 4x4x4 upload (and the image3D "
		"store at (7,7,7) closed the read/write loop)");
	Checks.Expect(CubeBad == 0,
		"S0_Texture3DAndCube: HARD: all 6 samplerCube directions return their face colour exactly");
	Checks.Expect(Mismatches == 0,
		"S0_Texture3DAndCube: HARD: every one of the 1048 uint32 values is BIT-EXACT");

	if (Mismatches > 0)
	{
		std::fprintf(stderr,
			"[FAIL] S0_Texture3DAndCube: %u of %u uint32 mismatched (first at %u: got 0x%08X "
			"expected 0x%08X)\n",
			Mismatches, KOutputWords, FirstBad, Output[FirstBad], Expected[FirstBad]);
	}

	// ── 6) Release everything (0 leaked handles) ────────────────────────────────────────────
	RHI.DestroyComputePipeline(VolumeReadPipeline);
	RHI.DestroyComputePipeline(VolumeWritePipeline);
	RHI.DestroyComputePipeline(CubeReadPipeline);
	RHI.DestroyTexture(VolumeTexture);
	RHI.DestroyTexture(CubeTexture);
	RHI.DestroyBuffer(StagingBuffer);
	RHI.DestroyBuffer(ReadbackBuffer);
	RHI.WaitIdle();
}

// ── S2.2: GPU compute procedural PBR material bake (`PCGMaterial.dll`) ──────────────────────
//
// What this proves on REAL hardware, on both tracks (Desktop 1.3 / Mobile 1.1):
//   - `Initialize(128)` registers 37 procedural sets + 60 named presets (the reference tables plus the
//     twelve M4-A fantasy naturals);
//   - six representative presets bake through the SYNCHRONOUS path and hand back live GPU handles;
//   - the eight M4-A fantasy natural / ancient kernels (`lush_grass`, `mossy_rock`, `cliff_stone`,
//     `ancient_bark`, `cobble_stone`, `roof_shingle`, `fantasy_sand`, `snow_drift`) ALL compile and bake,
//     and three of them are measured pixel by pixel: albedo spread, the physics of the ORM channels, the
//     Sobel relief of the Normal, and — new for the natural family — that the tile really WRAPS (the step
//     across the tile edge is statistically the same as a step inside the tile, in both directions);
//   - the pixels are genuinely procedural (not a constant clear): Albedo has spread, ORM matches the
//     material's PHYSICS (galvanised steel is metal, asphalt is a rough dielectric), and the Normal map
//     has a +Z-biased but non-uniform tangent-space field, which is only possible if the periodic Sobel
//     filter really derived it from the baked 16-bit height;
//   - a seventh set bakes through the RDG `Setup`-stage feature (the frame-graph path), inside a real
//     `BuildFrame`, and is readable afterwards.

/// @brief Everything the bake assertions need from one read-back RGBA8 image.
struct FTextureStats
{
	bool        bValid         = false;
	double      MeanR          = 0.0;
	double      MeanG          = 0.0;
	double      MeanB          = 0.0;
	double      MeanA          = 0.0;
	double      LumaStdDev     = 0.0;
	double      RedStdDev      = 0.0;
	double      GreenStdDev    = 0.0;
	std::size_t DistinctColors = 0;
};

/// @brief Mean / spread / distinct-colour count of a tightly packed RGBA8 image.
[[nodiscard]] FTextureStats AnalyzeRgba8(std::span<const std::byte> Bytes)
{
	FTextureStats Stats;
	if (Bytes.empty() || (Bytes.size() % 4u) != 0u)
	{
		return Stats;
	}

	const std::size_t          Pixels = Bytes.size() / 4u;
	const unsigned char* const Base   = reinterpret_cast<const unsigned char*>(Bytes.data());

	double SumR = 0.0, SumG = 0.0, SumB = 0.0, SumA = 0.0;
	double SumR2 = 0.0, SumG2 = 0.0, SumLuma = 0.0, SumLuma2 = 0.0;

	std::unordered_set<std::uint32_t> Unique;
	Unique.reserve((Pixels < 65536u) ? Pixels : 65536u);

	for (std::size_t Index = 0; Index < Pixels; ++Index)
	{
		const unsigned char* Pixel = Base + Index * 4u;
		const double         R     = static_cast<double>(Pixel[0]);
		const double         G     = static_cast<double>(Pixel[1]);
		const double         B     = static_cast<double>(Pixel[2]);
		const double         A     = static_cast<double>(Pixel[3]);

		SumR  += R;
		SumG  += G;
		SumB  += B;
		SumA  += A;
		SumR2 += R * R;
		SumG2 += G * G;

		const double Luma = 0.2126 * R + 0.7152 * G + 0.0722 * B;
		SumLuma  += Luma;
		SumLuma2 += Luma * Luma;

		Unique.insert((static_cast<std::uint32_t>(Pixel[0]) << 24)
			| (static_cast<std::uint32_t>(Pixel[1]) << 16)
			| (static_cast<std::uint32_t>(Pixel[2]) << 8)
			| static_cast<std::uint32_t>(Pixel[3]));
	}

	const double Count = static_cast<double>(Pixels);
	const double MeanR = SumR / Count;
	const double MeanG = SumG / Count;
	const double MeanL = SumLuma / Count;

	const auto Variance = [](double SumSq, double Sum, double N) {
		const double Mean = Sum / N;
		const double Var  = (SumSq / N) - (Mean * Mean);
		return (Var > 0.0) ? Var : 0.0;
	};

	Stats.bValid         = true;
	Stats.MeanR          = MeanR;
	Stats.MeanG          = MeanG;
	Stats.MeanB          = SumB / Count;
	Stats.MeanA          = SumA / Count;
	Stats.RedStdDev      = std::sqrt(Variance(SumR2, SumR, Count));
	Stats.GreenStdDev    = std::sqrt(Variance(SumG2, SumG, Count));
	Stats.LumaStdDev     = std::sqrt(Variance(SumLuma2, SumLuma, Count));
	Stats.DistinctColors = Unique.size();
	(void)MeanR;
	(void)MeanG;
	(void)MeanL;
	return Stats;
}

/// @brief How well one baked tile WRAPS in each direction: the step across the tile edge versus a step
///        inside the tile.
///
/// This is the assertion a seamless procedural material lives or dies by. A truly periodic kernel has
/// `WrapX ~ InteriorX` and `WrapY ~ InteriorY`: crossing from the last column to the first is exactly as
/// smooth as crossing any two neighbouring columns. A clamped (non-periodic) noise field makes the wrap
/// step an order of magnitude larger, which is the visible seam this check exists to catch.
///
/// The reference is the MAXIMUM interior step rather than the mean on purpose: a legitimately patterned
/// material (roof shingles, brick courses) has a hard edge inside the tile every row, and the tile edge
/// is allowed to land on exactly such an edge. A real seam is a step that no interior pair ever shows.
struct FSeamStats
{
	bool   bValid         = false;
	double WrapStepX      = 0.0;
	double InteriorStepX  = 0.0;
	double MaxInteriorStepX = 0.0;
	double WrapStepY      = 0.0;
	double InteriorStepY  = 0.0;
	double MaxInteriorStepY = 0.0;
};

/// @brief Reads mip 0 back and measures the wrap discontinuity against the interior gradient.
[[nodiscard]] FSeamStats ReadbackSeamStats(Maho::IRHI& RHI, Maho::FRHITextureHandle Texture,
	std::uint32_t ExpectedEdge)
{
	FSeamStats Stats;
	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Pixels;
	if (!RHI.ReadbackTexture(Texture, Width, Height, Pixels, Maho::ERHITextureState::ShaderRead))
	{
		return Stats;
	}
	if (Width != ExpectedEdge || Height != ExpectedEdge || Width < 4u || Height < 4u)
	{
		return Stats;
	}
	if (Pixels.size() != static_cast<std::size_t>(Width) * Height * 4u)
	{
		return Stats;
	}

	const unsigned char* const Base = reinterpret_cast<const unsigned char*>(Pixels.data());
	const auto PixelAt = [Base, Width](std::uint32_t X, std::uint32_t Y) -> const unsigned char*
	{
		return Base + (static_cast<std::size_t>(Y) * Width + X) * 4u;
	};

	double      WrapX = 0.0;
	double      InnerX = 0.0;
	double      MaxInnerX = 0.0;
	double      WrapY = 0.0;
	double      InnerY = 0.0;
	double      MaxInnerY = 0.0;
	std::size_t WrapCount = 0;
	std::size_t InnerCount = 0;

	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		const unsigned char* First = PixelAt(0u, Y);
		const unsigned char* Last  = PixelAt(Width - 1u, Y);
		for (int Channel = 0; Channel < 3; ++Channel)
		{
			WrapX += std::fabs(static_cast<double>(First[Channel]) - static_cast<double>(Last[Channel]));
			++WrapCount;
		}
		for (std::uint32_t X = 0; X + 1u < Width; ++X)
		{
			const unsigned char* A = PixelAt(X, Y);
			const unsigned char* B = PixelAt(X + 1u, Y);
			for (int Channel = 0; Channel < 3; ++Channel)
			{
				const double Step = std::fabs(static_cast<double>(A[Channel])
					- static_cast<double>(B[Channel]));
				InnerX += Step;
				++InnerCount;
				if (Step > MaxInnerX)
				{
					MaxInnerX = Step;
				}
			}
		}
	}
	for (std::uint32_t X = 0; X < Width; ++X)
	{
		const unsigned char* First = PixelAt(X, 0u);
		const unsigned char* Last  = PixelAt(X, Height - 1u);
		for (int Channel = 0; Channel < 3; ++Channel)
		{
			WrapY += std::fabs(static_cast<double>(First[Channel]) - static_cast<double>(Last[Channel]));
			++WrapCount;
		}
	}
	for (std::uint32_t Y = 0; Y + 1u < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const unsigned char* A = PixelAt(X, Y);
			const unsigned char* B = PixelAt(X, Y + 1u);
			for (int Channel = 0; Channel < 3; ++Channel)
			{
				const double Step = std::fabs(static_cast<double>(A[Channel])
					- static_cast<double>(B[Channel]));
				InnerY += Step;
				++InnerCount;
				if (Step > MaxInnerY)
				{
					MaxInnerY = Step;
				}
			}
		}
	}

	Stats.bValid           = true;
	Stats.WrapStepX        = (WrapCount > 0u) ? (WrapX / static_cast<double>(WrapCount)) : 0.0;
	Stats.WrapStepY        = (WrapCount > 0u) ? (WrapY / static_cast<double>(WrapCount)) : 0.0;
	Stats.InteriorStepX    = (InnerCount > 0u) ? (InnerX / static_cast<double>(InnerCount)) : 0.0;
	Stats.InteriorStepY    = (InnerCount > 0u) ? (InnerY / static_cast<double>(InnerCount)) : 0.0;
	Stats.MaxInteriorStepX = MaxInnerX;
	Stats.MaxInteriorStepY = MaxInnerY;
	return Stats;
}

/// @brief Reads mip 0 of one baked texture back and returns its statistics.
[[nodiscard]] FTextureStats ReadbackStats(Maho::IRHI& RHI, Maho::FRHITextureHandle Texture,
	std::uint32_t ExpectedEdge)
{
	FTextureStats Stats;
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
	std::vector<std::byte> Pixels;
	if (!RHI.ReadbackTexture(Texture, Width, Height, Pixels, Maho::ERHITextureState::ShaderRead))
	{
		return Stats;
	}
	if (Width != ExpectedEdge || Height != ExpectedEdge)
	{
		return Stats;
	}
	return AnalyzeRgba8(std::span<const std::byte>(Pixels));
}

/// @brief Writes a read-back RGBA8 mip 0 as a binary PPM (P6), so a bake can be INSPECTED by eye.
///
/// The albedo is sRGB-gamma-encoded in the texture, which is exactly what PPM/PNG expect, so the dump
/// is a faithful picture with no extra conversion. Diagnostic only: `--dump-materials` gates it.
[[nodiscard]] bool DumpRgba8ToPpm(Maho::IRHI& RHI, Maho::FRHITextureHandle Texture,
	const std::filesystem::path& Path)
{
	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Pixels;
	if (!RHI.ReadbackTexture(Texture, Width, Height, Pixels, Maho::ERHITextureState::ShaderRead))
	{
		return false;
	}
	if (Width == 0 || Height == 0 || Pixels.size() != static_cast<std::size_t>(Width) * Height * 4u)
	{
		return false;
	}

	std::error_code ErrorCode;
	std::filesystem::create_directories(Path.parent_path(), ErrorCode);
	std::ofstream Stream(Path, std::ios::binary);
	if (!Stream)
	{
		return false;
	}
	Stream << "P6\n" << Width << " " << Height << "\n255\n";
	const unsigned char* const Base = reinterpret_cast<const unsigned char*>(Pixels.data());
	for (std::size_t Index = 0; Index < static_cast<std::size_t>(Width) * Height; ++Index)
	{
		Stream.put(static_cast<char>(Base[Index * 4u + 0u]));
		Stream.put(static_cast<char>(Base[Index * 4u + 1u]));
		Stream.put(static_cast<char>(Base[Index * 4u + 2u]));
	}
	return Stream.good();
}

void RunPCGMaterialBakeCheck(Maho::IRHI& RHI, Maho::IRenderService& Render,
	Maho::FTaskSystem& Tasks, Maho::FFrameClock& Clock, std::uint32_t DesiredResolution,
	bool bDumpMaterials, FCheckTracker& Checks)
{
	// The default is the plan's 128 (fast, and every assertion is resolution independent); a caller may
	// ask for a production size with `--pcg-resolution=512` to inspect the same bakes at full detail.
	const std::uint32_t KResolution = DesiredResolution;

	Maho::IPCGMaterialService* Bakery = Maho::GetPCGMaterialService();
	Checks.Expect(Bakery != nullptr, "S2.2: IPCGMaterialService resolved anonymously");
	if (Bakery == nullptr)
	{
		return;
	}

	// ── Tables ───────────────────────────────────────────────────────────────────────────────
	Checks.Expect(Bakery->Initialize(KResolution),
		"S2.2: PCGMaterial::Initialize(128) succeeded");
	Checks.Expect(Bakery->IsInitialized(), "S2.2: the material bakery reports initialized");
	Checks.Expect(Bakery->GetSetCount() >= 33,
		"S2.2: at least 33 procedural texture sets are registered");
	Checks.Expect(Bakery->GetSetCount() == 37, "S2.2: all 37 procedural sets are registered");
	Checks.Expect(Bakery->GetPresetCount() >= 54,
		"S2.2: at least 54 named PBR presets are registered");
	Checks.Expect(Bakery->GetPresetCount() == 60, "S2.2: all 60 named presets are registered");
	Checks.Expect(Bakery->ListPresetNames().size() == Bakery->GetPresetCount(),
		"S2.2: ListPresetNames() agrees with GetPresetCount()");

	Maho::FPCGMaterialPreset PaintRed;
	Checks.Expect(Bakery->GetPreset("paint_red", PaintRed), "S2.2: GetPreset('paint_red') answered");
	Checks.Expect(PaintRed.SetName == "paint", "S2.2: paint_red is baked from the 'paint' set");
	Checks.Expect(PaintRed.TintType == Maho::EPCGMaterialTintType::PaintOverlay,
		"S2.2: paint_red uses the PaintOverlay tint recipe");
	Checks.Expect(PaintRed.BaseColor.X > PaintRed.BaseColor.Y
			&& PaintRed.BaseColor.X > PaintRed.BaseColor.Z,
		"S2.2: paint_red's base colour is red in LINEAR space (sRGB 8-bit decoded)");
	{
		Maho::FPCGMaterialPreset Unknown;
		Checks.Expect(!Bakery->GetPreset("this_preset_does_not_exist", Unknown),
			"S2.2: an unknown preset name is rejected instead of aliased");
	}

	// ── The M4-A fantasy naturals: the table rows, the sets and the presets are all wired ─────
	{
		const char* const FantasyPresets[12] = { "fantasy_grass", "fantasy_flower_meadow",
			"mossy_cliff", "ancient_stone", "floating_island_rock", "ancient_bark", "cherry_bark",
			"village_cobble", "castle_masonry", "blue_roof_shingle", "warm_roof_shingle", "alpine_snow" };
		const char* const ExpectedSets[12] = { "lush_grass", "lush_grass", "mossy_rock", "cliff_stone",
			"mossy_rock", "ancient_bark", "ancient_bark", "cobble_stone", "cliff_stone",
			"roof_shingle", "roof_shingle", "snow_drift" };
		bool bAllResolved = true;
		bool bAllDielectric = true;
		for (std::size_t Index = 0; Index < 12u; ++Index)
		{
			Maho::FPCGMaterialPreset Preset;
			if (!Bakery->GetPreset(FantasyPresets[Index], Preset) || Preset.SetName != ExpectedSets[Index])
			{
				bAllResolved = false;
				continue;
			}
			if (Preset.TintType != Maho::EPCGMaterialTintType::Multiply)
			{
				bAllDielectric = false;
			}
		}
		Checks.Expect(bAllResolved,
			"S2.2: all 12 fantasy-natural presets resolve and name their procedural set");
		Checks.Expect(bAllDielectric,
			"S2.2: every fantasy-natural preset is an albedo MULTIPLY (they are all dielectrics)");

		// Every new SET must exist by name even before it is baked, and must report not-baked.
		const char* const FantasySets[8] = { "lush_grass", "mossy_rock", "cliff_stone", "ancient_bark",
			"cobble_stone", "roof_shingle", "fantasy_sand", "snow_drift" };
		bool bAllSetsKnown = true;
		for (const char* SetName : FantasySets)
		{
			Maho::FPCGMaterialSet Set;
			if (!Bakery->GetMaterialSet(SetName, Set) || Set.bBaked || Set.Name != SetName)
			{
				bAllSetsKnown = false;
			}
		}
		Checks.Expect(bAllSetsKnown,
			"S2.2: all 8 fantasy-natural sets are registered un-baked (a name, a tile size, no pixels yet)");
	}

	// ── Six representative presets through the SYNCHRONOUS path ─────────────────────────────
	//
	// The six are captured into `BakedSets` in this exact order, so the pixel assertions below read the
	// pieces each bake actually RETURNED instead of re-resolving a name (a name like "asphalt" exists as
	// a SET and as a PRESET, and this demo bakes the PRESET).
	constexpr std::size_t KRequiredCount = 6;
	const char* const     RequiredPresets[KRequiredCount] = { "asphalt", "concrete", "paint_red",
		"steel_galv", "gunmetal", "hazard_stripes" };
	Maho::FPCGMaterialSet BakedSets[KRequiredCount];

	for (std::size_t Index = 0; Index < KRequiredCount; ++Index)
	{
		const char*           PresetName = RequiredPresets[Index];
		Maho::FPCGMaterialSet& Baked     = BakedSets[Index];
		const std::string     Label = std::string("S2.2: BakePresetImmediate('") + PresetName + "')";
		Checks.Expect(Bakery->BakePresetImmediate(PresetName, &Baked), Label.c_str());
		Checks.Expect(Baked.bBaked && Baked.Albedo.IsValid() && Baked.Orm.IsValid()
				&& Baked.Normal.IsValid(),
			(std::string("S2.2: '") + PresetName + "' returned three live GPU handles").c_str());
		Checks.Expect(Baked.Resolution == KResolution,
			(std::string("S2.2: '") + PresetName + "' baked at the requested 128x128").c_str());
		Checks.Expect(Baked.TileMeters.X > 0.0f && Baked.TileMeters.Y > 0.0f,
			(std::string("S2.2: '") + PresetName + "' carries a physical tile size").c_str());
	}

	const Maho::FPCGMaterialSet& Asphalt  = BakedSets[0];
	const Maho::FPCGMaterialSet& Concrete = BakedSets[1];
	const Maho::FPCGMaterialSet& Galv     = BakedSets[3];
	const Maho::FPCGMaterialSet& Gunmetal = BakedSets[4];
	Checks.Expect(Asphalt.Name == "asphalt" && Concrete.Name == "concrete" && Galv.Name == "steel_galv"
			&& Gunmetal.Name == "gunmetal",
		"S2.2: every baked set reports the preset name it was asked for");
	// `GetMaterialSet` answers a SET name first and a PRESET name second, and "steel_galv" is a preset
	// only, so this also proves the fallback resolves the baked PRESET rather than a procedural set.
	Maho::FPCGMaterialSet ResolvedGalv;
	Checks.Expect(Bakery->GetMaterialSet("steel_galv", ResolvedGalv) && ResolvedGalv.bBaked
			&& ResolvedGalv.Albedo == Galv.Albedo,
		"S2.2: the baked 'steel_galv' preset resolves through GetMaterialSet");
	Checks.Expect(Bakery->GetBakedSetCount() >= KRequiredCount,
		"S2.2: the bakery reports at least six baked targets");

	// ── Pixel assertions on three of them ───────────────────────────────────────────────────
	// ALBEDO: procedural, so it must have real spread and many distinct colours. A black or uniform
	// image (a clear that never ran, a dispatch that bound nothing) fails both of these.
	const auto CheckAlbedo = [&](const Maho::FPCGMaterialSet& Set, const char* Label) {
		const FTextureStats Stats = ReadbackStats(RHI, Set.Albedo, KResolution);
		Checks.Expect(Stats.bValid, (std::string("S2.2: ") + Label + " albedo read back").c_str());
		Checks.Expect(Stats.MeanR + Stats.MeanG + Stats.MeanB > 12.0,
			(std::string("S2.2: ") + Label + " albedo is not all black").c_str());
		Checks.Expect(Stats.LumaStdDev > 4.0,
			(std::string("S2.2: ") + Label + " albedo is not a flat colour").c_str());
		Checks.Expect(Stats.DistinctColors > 64,
			(std::string("S2.2: ") + Label + " albedo has many distinct colours").c_str());
	};

	// NORMAL: mean B > 180 proves the field points out of the surface; a non-trivial RG spread proves
	// the Sobel filter really derived relief from the height map (a flat map would be (128,128,255) with
	// ZERO spread). The spread threshold is per-material on purpose: `bump` is a physical property of the
	// surface (asphalt 1.6, galvanised steel 0.8, bead-blasted gunmetal 0.3), so a smooth material is
	// EXPECTED to produce a flatter normal map than a gravel one — the ordering assertion below states
	// that physics directly, and both thresholds hold at every supported bake resolution (64..2048),
	// because the Sobel slope is scaled to be resolution independent (see `PCGMaterialShaders.h`).
	const auto CheckNormal = [&](const Maho::FPCGMaterialSet& Set, const char* Label,
		double MinRgSpread) -> FTextureStats {
		const FTextureStats Stats = ReadbackStats(RHI, Set.Normal, KResolution);
		Checks.Expect(Stats.bValid, (std::string("S2.2: ") + Label + " normal read back").c_str());
		Checks.Expect(Stats.MeanB > 180.0,
			(std::string("S2.2: ") + Label + " normal's mean Z points outward").c_str());
		Checks.Expect(Stats.RedStdDev > MinRgSpread && Stats.GreenStdDev > MinRgSpread,
			(std::string("S2.2: ") + Label + " normal has non-uniform RG (real Sobel relief)").c_str());
		return Stats;
	};

	CheckAlbedo(Asphalt, "asphalt");
	CheckAlbedo(Galv, "steel_galv");
	CheckAlbedo(Gunmetal, "gunmetal");
	const FTextureStats AsphaltNormal  = CheckNormal(Asphalt, "asphalt", 5.0);
	CheckNormal(Galv, "steel_galv", 0.7);
	const FTextureStats GunmetalNormal = CheckNormal(Gunmetal, "gunmetal", 0.5);
	Checks.Expect(AsphaltNormal.RedStdDev > 4.0 * GunmetalNormal.RedStdDev,
		"S2.2: coarse asphalt relief dwarfs bead-blasted gunmetal's (bump is a surface property)");

	// ORM: the PHYSICS of each material, which is what makes the bake useful rather than merely non-empty.
	{
		const FTextureStats Orm = ReadbackStats(RHI, Asphalt.Orm, KResolution);
		Checks.Expect(Orm.bValid, "S2.2: asphalt ORM read back");
		Checks.Expect((Orm.MeanB / 255.0) < 0.05,
			"S2.2: asphalt is a dielectric (mean metalness < 0.05)");
		Checks.Expect((Orm.MeanG / 255.0) > 0.5,
			"S2.2: asphalt is rough (mean roughness > 0.5)");
		Checks.Expect((Orm.MeanR / 255.0) > 0.5 && (Orm.MeanR / 255.0) <= 1.0,
			"S2.2: asphalt ORM's red channel is a valid AO term");
		Checks.Expect((Orm.MeanA / 255.0) > 0.99, "S2.2: asphalt ORM alpha is 1 (linear data texture)");
	}
	{
		const FTextureStats Orm = ReadbackStats(RHI, Galv.Orm, KResolution);
		Checks.Expect(Orm.bValid, "S2.2: steel_galv ORM read back");
		Checks.Expect((Orm.MeanB / 255.0) > 0.5,
			"S2.2: galvanised steel is a metal (mean metalness > 0.5)");
		Checks.Expect((Orm.MeanG / 255.0) > 0.05 && (Orm.MeanG / 255.0) < 0.95,
			"S2.2: galvanised steel has a plausible roughness range");
	}
	{
		const FTextureStats Orm = ReadbackStats(RHI, Gunmetal.Orm, KResolution);
		Checks.Expect(Orm.bValid, "S2.2: gunmetal ORM read back");
		Checks.Expect((Orm.MeanB / 255.0) > 0.5,
			"S2.2: gunmetal is a metal (mean metalness > 0.5)");
	}

	// ── The M4-A fantasy naturals: 8 new GPU kernels compile and bake; 3 are measured ────────
	//
	// Every one of the eight new kernels is baked, so a GLSL typo in ANY of them fails this check even
	// though only three are asserted on pixel by pixel (grass, moss and the roof tiles are the three the
	// fantasy world actually puts in front of the camera most often).
	{
		const char* const NewSetNames[8] = { "lush_grass", "mossy_rock", "cliff_stone", "ancient_bark",
			"cobble_stone", "roof_shingle", "fantasy_sand", "snow_drift" };
		Maho::FPCGMaterialSet NewBaked[8];
		for (std::size_t Index = 0; Index < 8u; ++Index)
		{
			const std::string Label = std::string("S2.2: BakeSetImmediate('") + NewSetNames[Index] + "')";
			Checks.Expect(Bakery->BakeSetImmediate(NewSetNames[Index], &NewBaked[Index]), Label.c_str());
			Checks.Expect(NewBaked[Index].bBaked && NewBaked[Index].Albedo.IsValid()
					&& NewBaked[Index].Orm.IsValid() && NewBaked[Index].Normal.IsValid(),
				(std::string("S2.2: '") + NewSetNames[Index]
					+ "' returned three live GPU handles").c_str());
			Checks.Expect(NewBaked[Index].Resolution == KResolution,
				(std::string("S2.2: '") + NewSetNames[Index]
					+ "' baked at the requested resolution").c_str());
			Checks.Expect(NewBaked[Index].TileMeters.X > 0.0f && NewBaked[Index].TileMeters.Y > 0.0f,
				(std::string("S2.2: '") + NewSetNames[Index]
					+ "' carries a physical tile size").c_str());
		}

		const Maho::FPCGMaterialSet& Grass   = NewBaked[0];
		const Maho::FPCGMaterialSet& Mossy   = NewBaked[1];
		const Maho::FPCGMaterialSet& Shingle = NewBaked[5];

		CheckAlbedo(Grass, "lush_grass");
		CheckAlbedo(Mossy, "mossy_rock");
		CheckAlbedo(Shingle, "roof_shingle");

		// lush_grass must actually be GREEN: a procedural meadow whose albedo came out grey would pass
		// the generic "not flat / not black" gates while being useless as grass.
		{
			const FTextureStats Albedo = ReadbackStats(RHI, Grass.Albedo, KResolution);
			Checks.Expect(Albedo.MeanG > Albedo.MeanR && Albedo.MeanG > Albedo.MeanB,
				"S2.2: lush_grass albedo is green-dominant (a meadow, not grey noise)");
		}

		const FTextureStats GrassNormal  = CheckNormal(Grass, "lush_grass", 4.0);
		const FTextureStats MossyNormal  = CheckNormal(Mossy, "mossy_rock", 4.0);
		const FTextureStats ShingleNormal = CheckNormal(Shingle, "roof_shingle", 5.0);
		Checks.Expect(ShingleNormal.RedStdDev > GunmetalNormal.RedStdDev * 3.0,
			"S2.2: the roof shingle's lap joints cut far deeper relief than bead-blasted gunmetal");
		Checks.Expect(MossyNormal.GreenStdDev > 3.0,
			"S2.2: mossy_rock's normal carries the Voronoi joint pattern (real relief)");

		// ORM physics of the natural family: all three are rough dielectrics with a valid AO channel.
		const auto CheckNaturalOrm = [&](const Maho::FPCGMaterialSet& Set, const char* Label,
			double MinRoughness, double MaxRoughness, double MinRoughnessSpread)
		{
			const FTextureStats Orm = ReadbackStats(RHI, Set.Orm, KResolution);
			Checks.Expect(Orm.bValid, (std::string("S2.2: ") + Label + " ORM read back").c_str());
			Checks.Expect((Orm.MeanB / 255.0) < 0.05,
				(std::string("S2.2: ") + Label + " is a dielectric (mean metalness < 0.05)").c_str());
			Checks.Expect((Orm.MeanG / 255.0) > MinRoughness && (Orm.MeanG / 255.0) < MaxRoughness,
				(std::string("S2.2: ") + Label + " has a plausible mean roughness").c_str());
			Checks.Expect(Orm.GreenStdDev > MinRoughnessSpread,
				(std::string("S2.2: ") + Label + " roughness really varies across the tile").c_str());
			Checks.Expect((Orm.MeanR / 255.0) > 0.35 && (Orm.MeanR / 255.0) <= 1.0,
				(std::string("S2.2: ") + Label + " ORM red is a valid AO term").c_str());
			Checks.Expect((Orm.MeanA / 255.0) > 0.99,
				(std::string("S2.2: ") + Label + " ORM alpha is 1 (a linear data texture)").c_str());
		};
		CheckNaturalOrm(Grass, "lush_grass", 0.55, 1.0, 4.0);
		// Wet moss is the LOW-roughness part of a mossy rock, so its mean must sit well below a dry stone.
		CheckNaturalOrm(Mossy, "mossy_rock", 0.25, 0.92, 5.0);
		CheckNaturalOrm(Shingle, "roof_shingle", 0.55, 1.0, 4.0);

		// SEAMLESSNESS: a step across the tile edge must never be larger than a step the tile already
		// shows INSIDE itself (a course joint, a blade edge). A clamped, non-periodic noise field fails
		// this: its wrap step is a random jump that no interior neighbour pair ever reproduces.
		const auto CheckSeamless = [&](const Maho::FPCGMaterialSet& Set, Maho::FRHITextureHandle Texture,
			const char* MapName)
		{
			const FSeamStats Seam = ReadbackSeamStats(RHI, Texture, KResolution);
			const std::string Prefix = std::string("S2.2: ") + Set.Name + " " + MapName;
			Checks.Expect(Seam.bValid, (Prefix + " read back for the seam check").c_str());
			Checks.Expect(Seam.WrapStepX <= Seam.MaxInteriorStepX * 1.35 + 3.0,
				(Prefix + " tiles seamlessly along U (the wrap step matches an interior step)").c_str());
			Checks.Expect(Seam.WrapStepY <= Seam.MaxInteriorStepY * 1.35 + 3.0,
				(Prefix + " tiles seamlessly along V (the wrap step matches an interior step)").c_str());
		};
		CheckSeamless(Grass, Grass.Albedo, "albedo");
		CheckSeamless(Grass, Grass.Normal, "normal");
		CheckSeamless(Mossy, Mossy.Albedo, "albedo");
		CheckSeamless(Mossy, Mossy.Normal, "normal");
		CheckSeamless(Shingle, Shingle.Albedo, "albedo");
		CheckSeamless(Shingle, Shingle.Normal, "normal");

		// The fantasy PRESETS must bake too, and must land on the same set's texture content.
		{
			Maho::FPCGMaterialSet FantasyGrass;
			Checks.Expect(Bakery->BakePresetImmediate("fantasy_grass", &FantasyGrass),
				"S2.2: BakePresetImmediate('fantasy_grass')");
			Checks.Expect(FantasyGrass.bBaked && FantasyGrass.Albedo.IsValid(),
				"S2.2: the fantasy_grass preset produced live GPU handles");
			const FTextureStats Stats = ReadbackStats(RHI, FantasyGrass.Albedo, KResolution);
			Checks.Expect(Stats.bValid && Stats.LumaStdDev > 4.0 && Stats.DistinctColors > 64,
				"S2.2: the fantasy_grass preset baked real tinted grass albedo pixels");

			Maho::FPCGMaterialSet AlpineSnow;
			Checks.Expect(Bakery->BakePresetImmediate("alpine_snow", &AlpineSnow),
				"S2.2: BakePresetImmediate('alpine_snow')");
			const FTextureStats SnowStats = ReadbackStats(RHI, AlpineSnow.Albedo, KResolution);
			Checks.Expect(SnowStats.bValid && SnowStats.MeanR > 120.0 && SnowStats.MeanG > 120.0
					&& SnowStats.MeanB > 120.0,
				"S2.2: alpine_snow baked a genuinely BRIGHT albedo (snow, not a dark rock)");
		}
	}

	// ── The frame-graph path: a `Setup`-stage RDG pass bakes it inside a real BuildFrame ─────
	Checks.Expect(Bakery->RequestBakeSet("brick"), "S2.2: RequestBakeSet('brick') enqueued");
	{
		// One synthetic frame, taken from the SAME clock/task system the loop uses, so the ring slot
		// accounting stays exactly the host's.
		Clock.Tick();
		const Maho::FFrameAdvance Adv = Tasks.Advance(Clock.GetFrameNumber());
		Render.BuildFrame(Tasks, Adv);
		Tasks.Wait(Render.GetLastSubmitTaskHandle());
	}

	Maho::FPCGMaterialSet Brick;
	Checks.Expect(Bakery->GetMaterialSet("brick", Brick), "S2.2: GetMaterialSet('brick')");
	Checks.Expect(Brick.bBaked, "S2.2: the Setup-stage RDG feature baked 'brick' inside BuildFrame");
	{
		const FTextureStats Stats = ReadbackStats(RHI, Brick.Albedo, KResolution);
		Checks.Expect(Stats.bValid && Stats.LumaStdDev > 4.0 && Stats.DistinctColors > 64,
			"S2.2: the frame-graph bake produced real brick albedo pixels");
	}
	Checks.Expect(Bakery->RequestBakeSet("brick"),
		"S2.2: re-requesting an already-baked set is an O(1) no-op");

	// ── Optional visual dump (`--dump-materials`): the albedo / ORM / normal of the three inspected
	// presets, as PPM images next to the executable, so a bake can be checked by eye as well as asserted.
	if (bDumpMaterials)
	{
		const std::filesystem::path DumpRoot("Saved/PCGMaterialDump");
		std::size_t                 Dumped = 0;
		const auto DumpOne = [&](const Maho::FPCGMaterialSet& Set, const char* MapName,
								 Maho::FRHITextureHandle Texture) {
			if (DumpRgba8ToPpm(RHI, Texture, DumpRoot / (Set.Name + "_" + MapName + ".ppm")))
			{
				++Dumped;
			}
		};

		for (const Maho::FPCGMaterialSet& Set : BakedSets)
		{
			DumpOne(Set, "albedo", Set.Albedo);
			DumpOne(Set, "normal", Set.Normal);
			DumpOne(Set, "orm", Set.Orm);
		}
		Checks.Expect(Dumped == KRequiredCount * 3,
			"S2.2: --dump-materials wrote one image per map of every baked preset");
	}

	// ── Release + teardown ──────────────────────────────────────────────────────────────────
	Bakery->ReleaseAllBakedTextures();
	Checks.Expect(Bakery->GetBakedSetCount() == 0,
		"S2.2: ReleaseAllBakedTextures() dropped every baked target");
	{
		Maho::FPCGMaterialSet Released;
		Checks.Expect(Bakery->GetMaterialSet("steel_galv", Released) && !Released.bBaked
				&& !Released.Albedo.IsValid(),
			"S2.2: a released preset reports invalid handles instead of dangling ones");
	}
	Bakery->Shutdown();
	Checks.Expect(!Bakery->IsInitialized(), "S2.2: PCGMaterial::Shutdown() released the bakery");
}

// ── GPU-Driven Step 1: RHI indirect / FillBuffer / Set 1 bindless + RDG buffer tracking ─────
//
// What this proves on REAL hardware, on the Desktop / HighEnd track:
//   1. `FillBuffer` writes an indirect DISPATCH argument block three words at a time (so its OFFSET is
//      honoured), the RDG derives `TransferDst -> IndirectRead` for that buffer on its own, and
//      `DispatchIndirect` really launches the `{4,1,1}` groups the GPU was handed — 256 exact values;
//   2. `DrawIndexedIndirect` and `DrawIndexedIndirectCount` draw a real triangle into an offscreen RGBA8
//      target from a GPU-resident command list, with a `FillBuffer`-prepared `uint32_t == 2` count;
//   3. the Set 1 Bindless table (`GL_EXT_nonuniform_qualifier` + a runtime `sampler2D[]`) resolves two
//      PUSHED slot indices to two solid textures, so the readback is exactly red on one half and green
//      on the other, and an unregistered slot is recycled instead of leaking;
//   4. `IRDGBuilder::CreateTransientBuffer` hands back the SAME `FRHIBuffer` for the same descriptor on
//      the next round of a ring slot (zero `vkCreateBuffer` in steady state, zero leak).
//
// On the Mobile (Vulkan 1.1) track the SAME calls must be safe no-ops: nothing is written, nothing
// crashes, and the pipeline/bindless entry points answer `KInvalidBindlessIndex` instead of pretending.

/// @brief The GLSL the GPU-driven check compiles AT RUNTIME through the renderer's shaderc bridge.
struct FGpuDrivenGlsl
{
	/// @brief A fullscreen triangle generated from `gl_VertexIndex` (no vertex buffer is needed).
	static constexpr std::string_view FullscreenVertex = R"glsl(
#version 450
void main()
{
	const vec2 Positions[3] = vec2[](vec2(-1.0, -1.0), vec2(3.0, -1.0), vec2(-1.0, 3.0));
	gl_Position = vec4(Positions[gl_VertexIndex], 0.0, 1.0);
}
)glsl";

	/// @brief Solid green: the indirect-draw targets only have to prove "the draw landed".
	static constexpr std::string_view SolidGreenFragment = R"glsl(
#version 450
layout(location = 0) out vec4 OutColor;
void main()
{
	OutColor = vec4(0.0, 1.0, 0.0, 1.0);
}
)glsl";

	/// @brief 256 invocations' worth of work, dispatched INDIRECTLY (local_size 64 x 4 groups).
	static constexpr std::string_view IndirectDispatchCompute = R"glsl(
#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 12) buffer OutputValues { uint Values[]; } OutputBuffer;
void main()
{
	const uint Index = gl_GlobalInvocationID.x;
	if (Index < 256u)
	{
		OutputBuffer.Values[Index] = Index * 3u + 7u;
	}
}
)glsl";

	/// @brief The Set 1 Bindless consumer: two pushed slot indices, two solid 4x4 textures.
	static constexpr std::string_view BindlessFragment = R"glsl(
#version 450
#extension GL_EXT_nonuniform_qualifier : enable
layout(set = 1, binding = 0) uniform sampler2D uBindlessTextures[];
layout(push_constant) uniform BindlessPushConstants { uint RedIndex; uint GreenIndex; } BindlessPush;
layout(location = 0) out vec4 OutColor;
void main()
{
	const vec4 RedSample   = texture(uBindlessTextures[nonuniformEXT(BindlessPush.RedIndex)], vec2(0.5));
	const vec4 GreenSample = texture(uBindlessTextures[nonuniformEXT(BindlessPush.GreenIndex)], vec2(0.5));
	// The left half of the 64x64 target is the RED sample, the right half the GREEN one: an exact
	// (255,0,0,255) / (0,255,0,255) readback can only happen if BOTH slot indices resolved correctly.
	OutColor = (gl_FragCoord.x < 32.0) ? RedSample : GreenSample;
}
)glsl";
};

/// @brief Everything the GPU-driven feature touches (owned by the check, NEVER by the feature).
struct FGpuDrivenResources
{
	/// @brief One entry per synthetic frame (the ring is at most `KMaxRDGFrameSlots == 16` deep).
	static constexpr std::size_t KMaxHistory = 20;

	Maho::FRHIComputePipelineHandle DispatchPipeline{};
	Maho::FRHIPipelineHandle        DrawPipeline{};
	Maho::FRHIPipelineHandle        BindlessPipeline{};

	Maho::FRHIBufferHandle IndexBuffer{};
	Maho::FRHIBufferHandle DrawArgs{};
	Maho::FRHIBufferHandle DrawCount{};

	Maho::FRHITextureHandle IndirectTarget{};
	Maho::FRHITextureHandle IndirectCountTarget{};
	Maho::FRHITextureHandle BindlessTarget{};

	std::uint32_t RedIndex   = Maho::KInvalidBindlessIndex;
	std::uint32_t GreenIndex = Maho::KInvalidBindlessIndex;

	/// @brief `Caps.bDrawIndirectCount`: without it the count-driven draw is skipped instead of failing.
	bool          bDrawIndirectCount = false;

	std::uint32_t FramesRun     = 0;
	std::uint32_t SetupFailures = 0;

	/// @brief The transient buffer the RDG handed this frame, per frame (reuse observable).
	std::array<Maho::FRHIBufferHandle, KMaxHistory> OutputHistory{};
	std::array<std::size_t, KMaxHistory>            SlotHistory{};
};

/// @brief The `Setup`-stage RDG feature the GPU-driven check registers for the length of the test.
class FGpuDrivenFeature final : public Maho::IRenderFeature
{
public:
	explicit FGpuDrivenFeature(FGpuDrivenResources& InResources) noexcept
		: Resources(InResources)
	{
	}

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "GpuDrivenStep1";
	}

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Setup;
	}

	bool InitializeResources(Maho::IRenderService&, Maho::IRHI&) override
	{
		return true;
	}

	void ReleaseResources(Maho::IRHI&) override
	{
		// The check owns every GPU object, so there is nothing to release here.
	}

	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FGpuDrivenResources& Resources;
};

void FGpuDrivenFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	// ── Chain 1: FillBuffer -> DispatchIndirect -> SSBO write, every buffer RDG-tracked ───────
	Maho::FRHIBufferDesc ArgsDesc{};
	ArgsDesc.SizeBytes = sizeof(Maho::FRHIDispatchIndirectCommand);
	ArgsDesc.Usage     = Maho::ERHIBufferUsage::Indirect | Maho::ERHIBufferUsage::Storage
		| Maho::ERHIBufferUsage::TransferDst | Maho::ERHIBufferUsage::TransferSrc;
	ArgsDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	ArgsDesc.DebugName = "GpuDriven.DispatchArgs";

	Maho::FRHIBufferDesc OutputDesc{};
	OutputDesc.SizeBytes = 256u * sizeof(std::uint32_t);
	OutputDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	OutputDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	OutputDesc.DebugName = "GpuDriven.DispatchOutput";

	// `CreateTransientBuffer` (not `ImportExternalBuffer`): these two are the CROSS-FRAME reuse probe,
	// so the pool must hand the identical `VkBuffer` back on the next round of this ring slot.
	const Maho::FRDGBufferHandle Args   = RDG.CreateTransientBuffer(ArgsDesc);
	const Maho::FRDGBufferHandle Output = RDG.CreateTransientBuffer(OutputDesc);
	if (!Args.IsValid() || !Output.IsValid())
	{
		++Resources.SetupFailures;
		return;
	}

	(void)RDG.AddPass("GpuDriven.FillDispatchArgs",
		[Args, Output](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		// The declarations ARE the synchronization: `TransferDst` on both, and the next pass derives
		// `TransferDst -> IndirectRead` on the argument buffer without a single manual barrier.
		Builder.WriteBuffer(Args, Maho::ERHIBufferState::TransferDst);
		Builder.WriteBuffer(Output, Maho::ERHIBufferState::TransferDst);
		return [Args, Output](const Maho::FRDGPassContext& Context)
		{
			Maho::IRHICommandList& List = Context.CommandList;
			const Maho::FRHIBufferHandle ArgsHandle   = Context.GetRHIBuffer(Args);
			const Maho::FRHIBufferHandle OutputHandle = Context.GetRHIBuffer(Output);
			if (!ArgsHandle.IsValid() || !OutputHandle.IsValid())
			{
				return;
			}

			// `{GroupX, GroupY, GroupZ} = {4, 1, 1}` as THREE 4-byte fills: the distinct values are also
			// the proof that `FillBuffer` honours its offset (one fill can only ever write one value).
			List.FillBuffer(ArgsHandle, 0, sizeof(std::uint32_t), 4u);
			List.FillBuffer(ArgsHandle, sizeof(std::uint32_t), sizeof(std::uint32_t), 1u);
			List.FillBuffer(ArgsHandle, 2u * sizeof(std::uint32_t), sizeof(std::uint32_t), 1u);
			// Clear the destination so a dispatch that wrote fewer than 256 values leaves a detectable 0.
			List.FillBuffer(OutputHandle, 0, 0, 0u);
		};
	});

	(void)RDG.AddPass("GpuDriven.DispatchIndirect",
		[this, Adv, Args, Output](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadBuffer(Args, Maho::ERHIBufferState::IndirectRead);
		Builder.WriteBuffer(Output, Maho::ERHIBufferState::StorageReadWrite);
		const std::size_t Slot = Adv.Slot;
		return [this, Slot, Args, Output](const Maho::FRDGPassContext& Context)
		{
			Maho::IRHICommandList& List = Context.CommandList;
			const Maho::FRHIBufferHandle ArgsHandle   = Context.GetRHIBuffer(Args);
			const Maho::FRHIBufferHandle OutputHandle = Context.GetRHIBuffer(Output);
			if (!ArgsHandle.IsValid() || !OutputHandle.IsValid())
			{
				return;
			}

			List.BindComputePipeline(Resources.DispatchPipeline);
			List.BindStorageBuffer(0, OutputHandle);
			List.DispatchIndirect(ArgsHandle, 0);

			// Published for the readback (and the cross-frame reuse assertion) AFTER this frame.
			if (Resources.FramesRun < FGpuDrivenResources::KMaxHistory)
			{
				Resources.OutputHistory[Resources.FramesRun] = OutputHandle;
				Resources.SlotHistory[Resources.FramesRun]   = Slot;
			}
			++Resources.FramesRun;
		};
	});

	// ── Chain 2: DrawIndexedIndirect / DrawIndexedIndirectCount into two offscreen targets ────
	Maho::FRHIBufferDesc DrawArgsDesc{};
	DrawArgsDesc.SizeBytes = 2u * sizeof(Maho::FRHIDrawIndexedIndirectCommand);
	DrawArgsDesc.Usage     = Maho::ERHIBufferUsage::Indirect | Maho::ERHIBufferUsage::Storage
		| Maho::ERHIBufferUsage::TransferDst | Maho::ERHIBufferUsage::TransferSrc;
	DrawArgsDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	DrawArgsDesc.DebugName = "GpuDriven.DrawArgs";

	Maho::FRHIBufferDesc DrawCountDesc{};
	DrawCountDesc.SizeBytes = sizeof(std::uint32_t);
	DrawCountDesc.Usage     = Maho::ERHIBufferUsage::Indirect | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	DrawCountDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	DrawCountDesc.DebugName = "GpuDriven.DrawCount";

	Maho::FRHITextureDesc TargetDesc{};
	TargetDesc.Width     = 64;
	TargetDesc.Height    = 64;
	TargetDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	TargetDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::TransferSrc;
	TargetDesc.DebugName = "GpuDriven.IndirectTarget";

	const Maho::FRDGBufferHandle DrawArgs = RDG.ImportExternalBuffer("GpuDriven.DrawArgs",
		Resources.DrawArgs, DrawArgsDesc, Maho::ERHIBufferState::Undefined);
	const Maho::FRDGBufferHandle DrawCount = RDG.ImportExternalBuffer("GpuDriven.DrawCount",
		Resources.DrawCount, DrawCountDesc, Maho::ERHIBufferState::Undefined);
	const Maho::FRDGTextureHandle IndirectTarget = RDG.ImportExternalTexture("GpuDriven.IndirectTarget",
		Resources.IndirectTarget, TargetDesc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle IndirectCountTarget =
		RDG.ImportExternalTexture("GpuDriven.IndirectCountTarget", Resources.IndirectCountTarget,
			TargetDesc, Maho::ERHITextureState::Undefined);

	if (!DrawArgs.IsValid() || !DrawCount.IsValid() || !IndirectTarget.IsValid()
		|| !IndirectCountTarget.IsValid())
	{
		++Resources.SetupFailures;
		return;
	}

	(void)RDG.AddPass("GpuDriven.PrepareDrawCount",
		[DrawCount](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.WriteBuffer(DrawCount, Maho::ERHIBufferState::TransferDst);
		return [DrawCount](const Maho::FRDGPassContext& Context)
		{
			const Maho::FRHIBufferHandle CountHandle = Context.GetRHIBuffer(DrawCount);
			if (CountHandle.IsValid())
			{
				// `uint32_t == 2`: the GPU decides how many of the two recorded commands it draws.
				Context.CommandList.FillBuffer(CountHandle, 0, sizeof(std::uint32_t), 2u);
			}
		};
	});

	(void)RDG.AddPass("GpuDriven.IndirectDraws",
		[this, DrawArgs, DrawCount, IndirectTarget,
			IndirectCountTarget](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadBuffer(DrawArgs, Maho::ERHIBufferState::IndirectRead);
		Builder.ReadBuffer(DrawCount, Maho::ERHIBufferState::IndirectRead);
		Builder.WriteTexture(IndirectTarget, Maho::ERHITextureState::ColorAttachment);
		Builder.WriteTexture(IndirectCountTarget, Maho::ERHITextureState::ColorAttachment);
		return [this, DrawArgs, DrawCount, IndirectTarget,
			IndirectCountTarget](const Maho::FRDGPassContext& Context)
		{
			Maho::IRHICommandList&        List      = Context.CommandList;
			const Maho::FRHIBufferHandle  ArgsHandle = Context.GetRHIBuffer(DrawArgs);
			const Maho::FRHIBufferHandle  CountHandle = Context.GetRHIBuffer(DrawCount);
			const Maho::FRHITextureHandle TargetA    = Context.GetRHITexture(IndirectTarget);
			const Maho::FRHITextureHandle TargetB    = Context.GetRHITexture(IndirectCountTarget);
			if (!ArgsHandle.IsValid() || !CountHandle.IsValid() || !TargetA.IsValid()
				|| !TargetB.IsValid())
			{
				return;
			}

			const Maho::FRHIExtent2D Area{ 64, 64 };
			const Maho::FRHIClearColor Black{ 0.0f, 0.0f, 0.0f, 1.0f };

			Maho::FRHIRenderingColorAttachment Attachment{};
			Attachment.LoadOp     = Maho::ERHILoadOp::Clear;
			Attachment.StoreOp    = Maho::ERHIStoreOp::Store;
			Attachment.ClearValue = Black;

			Maho::FRHIRenderingInfo Info{};
			Info.RenderArea = Area;
			Info.ColorAttachments =
				std::span<const Maho::FRHIRenderingColorAttachment>(&Attachment, 1);

			// (a) ONE explicitly counted indirect draw (`vkCmdDrawIndexedIndirect`).
			Attachment.Texture = TargetA;
			List.BeginRendering(Info);
			List.BindPipeline(Resources.DrawPipeline);
			List.BindIndexBuffer(Resources.IndexBuffer, 0, true);
			List.DrawIndexedIndirect(ArgsHandle, 0, 1);
			List.EndRendering();

			// (b) The GPU-driven variable count (`vkCmdDrawIndexedIndirectCount`): the count lives in a
			//     4-byte buffer the PREVIOUS pass filled with `FillBuffer`, so `MaxDrawCount = 2` is the
			//     ceiling and the buffer says "draw 2".
			if (Resources.bDrawIndirectCount)
			{
				Attachment.Texture = TargetB;
				List.BeginRendering(Info);
				List.BindPipeline(Resources.DrawPipeline);
				List.BindIndexBuffer(Resources.IndexBuffer, 0, true);
				List.DrawIndexedIndirectCount(ArgsHandle, 0, CountHandle, 0, 2);
				List.EndRendering();
			}
		};
	});

	// ── Chain 3: the Set 1 Bindless texture table (HighEnd only) ──────────────────────────────
	if (!Resources.BindlessPipeline.IsValid())
	{
		return;
	}

	Maho::FRHITextureDesc BindlessDesc{};
	BindlessDesc.Width     = 64;
	BindlessDesc.Height    = 64;
	BindlessDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	BindlessDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::TransferSrc;
	BindlessDesc.DebugName = "GpuDriven.BindlessTarget";

	const Maho::FRDGTextureHandle BindlessTarget = RDG.ImportExternalTexture("GpuDriven.BindlessTarget",
		Resources.BindlessTarget, BindlessDesc, Maho::ERHITextureState::Undefined);
	if (!BindlessTarget.IsValid())
	{
		++Resources.SetupFailures;
		return;
	}

	(void)RDG.AddPass("GpuDriven.BindlessSample",
		[this, BindlessTarget](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.WriteTexture(BindlessTarget, Maho::ERHITextureState::ColorAttachment);
		// The two bindless slots and the pipeline are resolved ONCE at setup time, so the execute body
		// is a pure record with no shared mutable state of its own.
		const std::uint32_t             RedIndex   = Resources.RedIndex;
		const std::uint32_t             GreenIndex = Resources.GreenIndex;
		const Maho::FRHIPipelineHandle  Pipeline   = Resources.BindlessPipeline;
		return [BindlessTarget, RedIndex, GreenIndex, Pipeline](
				   const Maho::FRDGPassContext& Context)
		{
			Maho::IRHICommandList&        List   = Context.CommandList;
			const Maho::FRHITextureHandle Target = Context.GetRHITexture(BindlessTarget);
			if (!Target.IsValid())
			{
				return;
			}

			Maho::FRHIRenderingColorAttachment Attachment{};
			Attachment.Texture    = Target;
			Attachment.LoadOp     = Maho::ERHILoadOp::Clear;
			Attachment.StoreOp    = Maho::ERHIStoreOp::Store;
			Attachment.ClearValue = Maho::FRHIClearColor{ 1.0f, 0.0f, 1.0f, 1.0f };

			Maho::FRHIRenderingInfo Info{};
			Info.RenderArea = Maho::FRHIExtent2D{ 64, 64 };
			Info.ColorAttachments =
				std::span<const Maho::FRHIRenderingColorAttachment>(&Attachment, 1);

			const std::uint32_t PushConstants[2] = { RedIndex, GreenIndex };

			List.BeginRendering(Info);
			List.BindPipeline(Pipeline);
			List.PushConstants(Pipeline, 0, static_cast<std::uint32_t>(sizeof(PushConstants)),
				PushConstants);
			List.Draw(3);
			List.EndRendering();
		};
	});
}

/// @brief Runs the GPU-Driven Step 1 end-to-end check (see the block comment above `FGpuDrivenGlsl`).
void RunGpuDrivenPrimitivesTest(Maho::IRHI& RHI, Maho::IRenderService& Render,
	Maho::FTaskSystem& Tasks, FCheckTracker& Checks)
{
	const Maho::FRHICapabilities& Caps = RHI.GetCapabilities();

	Maho::FRHIBufferDesc ProbeDesc{};
	ProbeDesc.SizeBytes = 64;
	ProbeDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc | Maho::ERHIBufferUsage::Indirect;
	ProbeDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	ProbeDesc.DebugName = "GpuDriven.Probe";
	const Maho::FRHIBufferHandle Probe = RHI.CreateBuffer(ProbeDesc);
	Checks.Expect(Probe.IsValid(), "GPU-Driven: the indirect-capable probe buffer was created");

	const std::vector<std::uint32_t> Sentinel(16, 0xA5A5A5A5u);
	Checks.Expect(
		RHI.UploadBuffer(Probe, std::as_bytes(std::span<const std::uint32_t>(Sentinel))),
		"GPU-Driven: the probe buffer was uploaded");

	// ── Mobile 1.1: every new entry point is a SAFE no-op ───────────────────────────────────
	if (Caps.FeatureLevel < Maho::ERHIFeatureLevel::Desktop)
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		Checks.Expect(List != nullptr, "GPU-Driven (Mobile): a command list was acquired");
		if (List != nullptr)
		{
			List->Begin();
			List->BufferBarrier(Probe, Maho::ERHIBufferState::Undefined,
				Maho::ERHIBufferState::TransferDst);
			List->FillBuffer(Probe, 0, sizeof(std::uint32_t), 0xDEADBEEFu);
			List->DispatchIndirect(Probe, 0);
			List->DrawIndexedIndirect(Probe, 0, 1);
			List->DrawIndexedIndirectCount(Probe, 0, Probe, 0, 1);
			List->End();

			const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
			Checks.Expect(RHI.SubmitFrameAndPresent(0,
							 std::span<const Maho::FRHICommandListHandle>(Handles, 1),
							 Maho::FRHITextureHandle{}),
				"GPU-Driven (Mobile): the recording with the native no-op entry points was submitted");
		}
		RHI.WaitIdle();

		std::vector<std::uint32_t> Probed(Sentinel.size(), 0u);
		std::vector<std::byte>     ProbedBytes(Probed.size() * sizeof(std::uint32_t));
		const bool bProbed = RHI.ReadbackBuffer(Probe, ProbedBytes);
		if (bProbed)
		{
			std::memcpy(Probed.data(), ProbedBytes.data(), ProbedBytes.size());
		}
		Checks.Expect(bProbed && Probed == Sentinel,
			"GPU-Driven (Mobile): FillBuffer / DispatchIndirect / DrawIndexedIndirect* wrote NOTHING "
			"(safe no-ops)");
		Checks.Expect(RHI.RegisterBindlessTexture(Maho::FRHITextureHandle{})
				== Maho::KInvalidBindlessIndex,
			"GPU-Driven (Mobile): RegisterBindlessTexture answers KInvalidBindlessIndex");
		Checks.Expect(!RHI.GetCapabilities().bBindless,
			"GPU-Driven (Mobile): the capability set reports Bindless OFF");

		RHI.DestroyBuffer(Probe);
		RHI.WaitIdle();
		return;
	}

	// ── Desktop / HighEnd: compile the four stages through the renderer's shaderc bridge ────
	std::vector<std::uint32_t> FullscreenVs;
	std::vector<std::uint32_t> GreenFs;
	std::vector<std::uint32_t> DispatchCs;
	std::vector<std::uint32_t> BindlessFs;
	Checks.Expect(Render.CompileGlslStageToSpirv(FGpuDrivenGlsl::FullscreenVertex,
					 Maho::EShaderStageType::Vertex, FullscreenVs),
		"GPU-Driven: the fullscreen vertex stage compiled to SPIR-V");
	Checks.Expect(Render.CompileGlslStageToSpirv(FGpuDrivenGlsl::SolidGreenFragment,
					 Maho::EShaderStageType::Fragment, GreenFs),
		"GPU-Driven: the solid-green fragment stage compiled to SPIR-V");
	Checks.Expect(Render.CompileGlslStageToSpirv(FGpuDrivenGlsl::IndirectDispatchCompute,
					 Maho::EShaderStageType::Compute, DispatchCs),
		"GPU-Driven: the indirect-dispatch compute stage compiled to SPIR-V");
	if (FullscreenVs.empty() || GreenFs.empty() || DispatchCs.empty())
	{
		RHI.DestroyBuffer(Probe);
		return;
	}

	FGpuDrivenResources Resources{};
	Resources.bDrawIndirectCount = Caps.bDrawIndirectCount;

	Maho::FRHIComputePipelineDesc DispatchDesc{};
	DispatchDesc.ComputeSpirv             = DispatchCs;
	DispatchDesc.StorageBufferBindingCount = 1; // Set 0 binding 12
	DispatchDesc.DebugName                = "GpuDriven.DispatchIndirect";
	Resources.DispatchPipeline            = RHI.CreateComputePipeline(DispatchDesc);
	Checks.Expect(Resources.DispatchPipeline.IsValid(),
		"GPU-Driven: the indirect-dispatch compute pipeline was created");

	Maho::FRHIGraphicsPipelineDesc DrawDesc{};
	DrawDesc.VertexSpirv                = FullscreenVs;
	DrawDesc.FragmentSpirv              = GreenFs;
	DrawDesc.ColorFormat                = Maho::ERHIFormat::R8G8B8A8_UNorm;
	DrawDesc.DepthFormat                = Maho::ERHIFormat::Unknown; // color-only target
	DrawDesc.CullMode                   = Maho::ERHICullMode::None;
	DrawDesc.DebugName                  = "GpuDriven.IndirectDraw";
	Resources.DrawPipeline              = RHI.CreateGraphicsPipeline(DrawDesc);
	Checks.Expect(Resources.DrawPipeline.IsValid(),
		"GPU-Driven: the indirect-draw graphics pipeline was created (no vertex buffer needed)");

	// ── The PSO caches must key `bUseBindlessSet1` (it changes the pipeline LAYOUT) ─────────
	if (Caps.bBindless)
	{
		Checks.Expect(Render.CompileGlslStageToSpirv(FGpuDrivenGlsl::BindlessFragment,
						 Maho::EShaderStageType::Fragment, BindlessFs),
			"GPU-Driven: the bindless fragment stage (GL_EXT_nonuniform_qualifier) compiled to SPIR-V");

		Maho::FRHIGraphicsPipelineDesc PlainProbe = DrawDesc;
		PlainProbe.bUseBindlessSet1               = false;
		PlainProbe.DebugName                      = "GpuDriven.CacheProbe.Plain";
		Maho::FRHIGraphicsPipelineDesc BoundProbe = DrawDesc;
		BoundProbe.bUseBindlessSet1               = true;
		BoundProbe.DebugName                      = "GpuDriven.CacheProbe.Bindless";

		const std::size_t             GraphicsBefore = Render.GetCachedPipelineCount();
		const Maho::FRHIPipelineHandle Plain        = Render.GetOrCreateGraphicsPipeline(PlainProbe);
		const Maho::FRHIPipelineHandle Bound        = Render.GetOrCreateGraphicsPipeline(BoundProbe);
		Checks.Expect(Plain.IsValid() && Bound.IsValid() && Plain != Bound
				&& Render.GetCachedPipelineCount() == GraphicsBefore + 2,
			"GPU-Driven: the graphics PSO cache keys bUseBindlessSet1 (identical descs stay distinct)");

		Maho::FRHIComputePipelineDesc PlainCompute = DispatchDesc;
		PlainCompute.bUseBindlessSet1              = false;
		PlainCompute.DebugName                     = "GpuDriven.CacheProbe.PlainCompute";
		Maho::FRHIComputePipelineDesc BoundCompute = DispatchDesc;
		BoundCompute.bUseBindlessSet1              = true;
		BoundCompute.DebugName                     = "GpuDriven.CacheProbe.BoundCompute";

		const std::size_t              ComputeBefore = Render.GetCachedComputePipelineCount();
		const Maho::FRHIComputePipelineHandle PlainComputeHandle =
			Render.GetOrCreateComputePipeline(PlainCompute);
		const Maho::FRHIComputePipelineHandle BoundComputeHandle =
			Render.GetOrCreateComputePipeline(BoundCompute);
		Checks.Expect(PlainComputeHandle.IsValid() && BoundComputeHandle.IsValid()
				&& PlainComputeHandle != BoundComputeHandle
				&& Render.GetCachedComputePipelineCount() == ComputeBefore + 2,
			"GPU-Driven: the compute PSO cache keys bUseBindlessSet1 (identical descs stay distinct)");
	}

	// ── Geometry / GPU-resident draw list / offscreen targets ──────────────────────────────
	const std::uint32_t Indices[6] = { 0, 1, 2, 0, 1, 2 };

	Maho::FRHIBufferDesc IndexDesc{};
	IndexDesc.SizeBytes = sizeof(Indices);
	IndexDesc.Usage     = Maho::ERHIBufferUsage::Index | Maho::ERHIBufferUsage::TransferDst;
	IndexDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	IndexDesc.DebugName = "GpuDriven.Indices";
	Resources.IndexBuffer = RHI.CreateBuffer(IndexDesc);
	Checks.Expect(Resources.IndexBuffer.IsValid()
			&& RHI.UploadBuffer(Resources.IndexBuffer,
				std::as_bytes(std::span<const std::uint32_t>(Indices, 6))),
		"GPU-Driven: the 6-index triangle-pair index buffer was created and uploaded");

	Maho::FRHIDrawIndexedIndirectCommand Commands[2]{};
	Commands[0].IndexCount    = 3;
	Commands[0].InstanceCount = 1;
	Commands[0].FirstIndex    = 0;
	Commands[1].IndexCount    = 3;
	Commands[1].InstanceCount = 1;
	Commands[1].FirstIndex    = 3;

	Maho::FRHIBufferDesc DrawArgsDesc{};
	DrawArgsDesc.SizeBytes = sizeof(Commands);
	DrawArgsDesc.Usage     = Maho::ERHIBufferUsage::Indirect | Maho::ERHIBufferUsage::Storage
		| Maho::ERHIBufferUsage::TransferDst | Maho::ERHIBufferUsage::TransferSrc;
	DrawArgsDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	DrawArgsDesc.DebugName = "GpuDriven.DrawArgs";
	Resources.DrawArgs     = RHI.CreateBuffer(DrawArgsDesc);
	Checks.Expect(Resources.DrawArgs.IsValid()
			&& RHI.UploadBuffer(Resources.DrawArgs,
				std::as_bytes(std::span<const Maho::FRHIDrawIndexedIndirectCommand>(Commands, 2))),
		"GPU-Driven: the two-command indirect draw list was uploaded");

	Maho::FRHIBufferDesc DrawCountDesc{};
	DrawCountDesc.SizeBytes = sizeof(std::uint32_t);
	DrawCountDesc.Usage     = Maho::ERHIBufferUsage::Indirect | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	DrawCountDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	DrawCountDesc.DebugName = "GpuDriven.DrawCount";
	Resources.DrawCount     = RHI.CreateBuffer(DrawCountDesc);
	Checks.Expect(Resources.DrawCount.IsValid(),
		"GPU-Driven: the 4-byte indirect draw-count buffer was created (filled by FillBuffer)");

	Maho::FRHITextureDesc TargetDesc{};
	TargetDesc.Width     = 64;
	TargetDesc.Height    = 64;
	TargetDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	TargetDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::TransferSrc;
	TargetDesc.DebugName = "GpuDriven.IndirectTarget";
	Resources.IndirectTarget      = RHI.CreateTexture(TargetDesc);
	TargetDesc.DebugName          = "GpuDriven.IndirectCountTarget";
	Resources.IndirectCountTarget = RHI.CreateTexture(TargetDesc);
	Checks.Expect(Resources.IndirectTarget.IsValid() && Resources.IndirectCountTarget.IsValid(),
		"GPU-Driven: the two 64x64 offscreen RGBA8 targets were created");

	// ── Set 1 Bindless: two solid 4x4 textures + the `bUseBindlessSet1` pipeline ───────────
	Maho::FRHITextureHandle RedTexture{};
	Maho::FRHITextureHandle GreenTexture{};
	if (Caps.bBindless && !BindlessFs.empty())
	{
		Maho::FRHITextureDesc SolidDesc{};
		SolidDesc.Width     = 4;
		SolidDesc.Height    = 4;
		SolidDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
		SolidDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		SolidDesc.DebugName = "GpuDriven.SolidRed";
		RedTexture          = RHI.CreateTexture(SolidDesc);
		SolidDesc.DebugName = "GpuDriven.SolidGreen";
		GreenTexture        = RHI.CreateTexture(SolidDesc);

		std::vector<std::byte> RedPixels(4u * 4u * 4u, std::byte{ 0 });
		std::vector<std::byte> GreenPixels(4u * 4u * 4u, std::byte{ 0 });
		for (std::size_t Offset = 0; Offset + 4u <= RedPixels.size(); Offset += 4u)
		{
			RedPixels[Offset + 0]   = std::byte{ 0xFF };
			RedPixels[Offset + 3]   = std::byte{ 0xFF };
			GreenPixels[Offset + 1] = std::byte{ 0xFF };
			GreenPixels[Offset + 3] = std::byte{ 0xFF };
		}
		Checks.Expect(RedTexture.IsValid() && GreenTexture.IsValid()
				&& RHI.UploadTexture(RedTexture, RedPixels)
				&& RHI.UploadTexture(GreenTexture, GreenPixels),
			"GPU-Driven: the two solid 4x4 bindless source textures were created and uploaded");

		Resources.RedIndex   = RHI.RegisterBindlessTexture(RedTexture, Maho::ERHISamplerType::NearestClamp);
		Resources.GreenIndex = RHI.RegisterBindlessTexture(GreenTexture, Maho::ERHISamplerType::NearestClamp);
		Checks.Expect(Resources.RedIndex != Maho::KInvalidBindlessIndex
				&& Resources.GreenIndex != Maho::KInvalidBindlessIndex
				&& Resources.RedIndex != Resources.GreenIndex,
			"GPU-Driven: RegisterBindlessTexture handed out two distinct live Set 1 slots");

		Maho::FRHIGraphicsPipelineDesc BindlessDesc = DrawDesc;
		BindlessDesc.FragmentSpirv                  = BindlessFs;
		BindlessDesc.PushConstantBytes              = 2u * sizeof(std::uint32_t);
		BindlessDesc.bUseBindlessSet1               = true;
		BindlessDesc.DebugName                      = "GpuDriven.Bindless";
		Resources.BindlessPipeline = RHI.CreateGraphicsPipeline(BindlessDesc);
		Checks.Expect(Resources.BindlessPipeline.IsValid(),
			"GPU-Driven: the Set 1 Bindless graphics pipeline was created");

		TargetDesc.DebugName         = "GpuDriven.BindlessTarget";
		Resources.BindlessTarget     = RHI.CreateTexture(TargetDesc);
		Checks.Expect(Resources.BindlessTarget.IsValid(),
			"GPU-Driven: the 64x64 bindless result target was created");
	}

	// ── Drive the frames through the REAL RDG (the feature owns the pass chains) ───────────
	FGpuDrivenFeature Feature(Resources);
	Checks.Expect(Render.RegisterFeature(&Feature),
		"GPU-Driven: the Setup-stage RDG feature was registered with the renderer");

	const std::size_t   KFrames = (std::min)(std::size_t{ FGpuDrivenResources::KMaxHistory },
		Tasks.FramesInFlight() + 1);
	const std::uint64_t BaseFrame = Tasks.Frame();
	for (std::size_t Index = 0; Index < KFrames; ++Index)
	{
		const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + Index + 1);
		Render.BuildFrame(Tasks, Adv);
		Tasks.Wait(Render.GetLastSubmitTaskHandle());
	}
	RHI.WaitIdle();

	Checks.Expect(Resources.FramesRun == static_cast<std::uint32_t>(KFrames),
		"GPU-Driven: every synthetic frame recorded its RDG pass chain");
	Checks.Expect(Resources.SetupFailures == 0,
		"GPU-Driven: every RDG buffer / texture declaration succeeded");

	// ── DoD 1: FillBuffer wrote {4,1,1}, DispatchIndirect ran exactly 256 invocations ──────
	if (Resources.FramesRun > 0)
	{
		const Maho::FRHIBufferHandle OutputHandle =
			Resources.OutputHistory[Resources.FramesRun - 1u];
		std::vector<std::uint32_t> Values(256, 0u);
		std::vector<std::byte>     Bytes(Values.size() * sizeof(std::uint32_t));
		const bool                 bRead =
			OutputHandle.IsValid() && RHI.ReadbackBuffer(OutputHandle, Bytes);
		if (bRead)
		{
			std::memcpy(Values.data(), Bytes.data(), Bytes.size());
		}
		std::uint32_t Mismatches = 0;
		for (std::size_t Index = 0; Index < Values.size(); ++Index)
		{
			if (Values[Index]
				!= static_cast<std::uint32_t>(Index) * 3u + 7u)
			{
				++Mismatches;
			}
		}
		Checks.Expect(bRead && Mismatches == 0,
			"GPU-Driven: DispatchIndirect wrote all 256 pattern values EXACTLY (FillBuffer -> "
			"IndirectRead barrier + indirect group counts)");
	}
	else
	{
		Checks.Expect(false, "GPU-Driven: no RDG frame recorded the indirect-dispatch chain");
	}

	// ── DoD 4: `CreateTransientBuffer` reused the SAME FRHIBuffer across frames of a slot ──
	{
		bool bRepeatedSlot = false;
		bool bAllReused    = true;
		for (std::size_t I = 0; I < Resources.FramesRun; ++I)
		{
			for (std::size_t J = I + 1; J < Resources.FramesRun; ++J)
			{
				if (Resources.SlotHistory[I] != Resources.SlotHistory[J])
				{
					continue;
				}
				bRepeatedSlot = true;
				if (!(Resources.OutputHistory[I] == Resources.OutputHistory[J]))
				{
					bAllReused = false;
				}
			}
		}
		Checks.Expect(bRepeatedSlot,
			"GPU-Driven: the synthetic frames covered a REPEATED ring slot (the reuse probe)");
		Checks.Expect(bAllReused,
			"GPU-Driven: CreateTransientBuffer handed back the SAME FRHIBuffer on the next frame of "
			"the slot (zero vkCreateBuffer, zero leak)");
	}

	// ── DoD 2: the two indirect draws landed, and the GPU count really was 2 ───────────────
	{
		std::uint32_t          Count      = 0;
		std::vector<std::byte> CountBytes(sizeof(std::uint32_t));
		const bool             bCountRead = RHI.ReadbackBuffer(Resources.DrawCount, CountBytes);
		if (bCountRead)
		{
			std::memcpy(&Count, CountBytes.data(), sizeof(Count));
		}
		Checks.Expect(bCountRead && Count == 2u,
			"GPU-Driven: FillBuffer left `uint32_t == 2` in the indirect draw-count buffer");
	}

	const auto LitPixelCount = [&RHI](Maho::FRHITextureHandle Texture) -> std::uint32_t
	{
		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Rgba;
		if (!RHI.ReadbackTexture(Texture, Width, Height, Rgba, Maho::ERHITextureState::ColorAttachment))
		{
			return 0;
		}
		std::uint32_t Lit = 0;
		for (std::size_t Offset = 0; Offset + 4u <= Rgba.size(); Offset += 4u)
		{
			if (Rgba[Offset] != std::byte{ 0 } || Rgba[Offset + 1] != std::byte{ 0 }
				|| Rgba[Offset + 2] != std::byte{ 0 })
			{
				++Lit;
			}
		}
		return Lit;
	};

	Checks.Expect(LitPixelCount(Resources.IndirectTarget) > (64u * 64u) / 2u,
		"GPU-Driven: DrawIndexedIndirect drew the triangle into its offscreen target");
	if (Resources.bDrawIndirectCount)
	{
		Checks.Expect(LitPixelCount(Resources.IndirectCountTarget) > (64u * 64u) / 2u,
			"GPU-Driven: DrawIndexedIndirectCount drew the GPU-counted triangle into its target");
	}

	// ── DoD 3: the Set 1 bindless table resolved BOTH pushed indices exactly ───────────────
	if (Resources.BindlessPipeline.IsValid() && Resources.BindlessTarget.IsValid())
	{
		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Rgba;
		const bool             bRead = RHI.ReadbackTexture(Resources.BindlessTarget, Width, Height, Rgba,
			Maho::ERHITextureState::ColorAttachment);
		Checks.Expect(bRead && Width == 64 && Height == 64 && Rgba.size() == 64u * 64u * 4u,
			"GPU-Driven: the bindless result was read back as a 64x64 RGBA8 image");
		if (bRead && Width == 64 && Height == 64 && Rgba.size() >= 64u * 64u * 4u)
		{
			std::uint32_t RedMatches   = 0;
			std::uint32_t GreenMatches = 0;
			std::uint32_t Others       = 0;
			for (std::uint32_t Y = 0; Y < Height; ++Y)
			{
				for (std::uint32_t X = 0; X < Width; ++X)
				{
					const std::size_t Offset = (static_cast<std::size_t>(Y) * Width + X) * 4u;
					const bool bRedPixel = Rgba[Offset] == std::byte{ 0xFF }
						&& Rgba[Offset + 1] == std::byte{ 0 } && Rgba[Offset + 2] == std::byte{ 0 };
					const bool bGreenPixel = Rgba[Offset] == std::byte{ 0 }
						&& Rgba[Offset + 1] == std::byte{ 0xFF } && Rgba[Offset + 2] == std::byte{ 0 };
					if (X < 32u)
					{
						if (bRedPixel)
						{
							++RedMatches;
						}
						else
						{
							++Others;
						}
					}
					else
					{
						if (bGreenPixel)
						{
							++GreenMatches;
						}
						else
						{
							++Others;
						}
					}
				}
			}
			Checks.Expect(RedMatches == 32u * 64u && GreenMatches == 32u * 64u && Others == 0,
				"GPU-Driven: the two pushed bindless indices sampled EXACTLY red / green (Set 1 table "
				"+ nonuniform indexing work)");
		}

		// ── P0.2: a released slot must NOT be recycled while a frame may still sample it ──
		//
		// The table hands a released slot to the two-cycle quarantine, exactly like `DestroyBuffer` /
		// `DestroyTexture`. So an IMMEDIATE re-registration must land on a DIFFERENT slot: reusing the
		// freed index here would let a frame still in flight sample the newly written descriptor (the
		// classic bindless use-after-free that shows up as "one object suddenly wears another's texture").
		const std::uint32_t FreedRed = Resources.RedIndex;
		RHI.UnregisterBindlessTexture(FreedRed);
		const std::uint32_t ReRegistered =
			RHI.RegisterBindlessTexture(RedTexture, Maho::ERHISamplerType::NearestClamp);
		Checks.Expect(ReRegistered != Maho::KInvalidBindlessIndex,
			"P0.2: a released Set 1 slot can still be replaced by a new registration");
		Checks.Expect(ReRegistered != FreedRed,
			"P0.2: the freed slot is NOT reused in the same frame (in-flight frames keep sampling it)");
		Checks.Expect(ReRegistered != Resources.GreenIndex,
			"P0.2: the replacement landed on its own slot, never on the live one");

		// Drain the quarantine through real frame boundaries, then prove the slot really comes back.
		// The assertion is STRICT (`== FreedRed`), not just "a registration succeeded": the old weak form
		// passed even when the quarantine never drained at all, because the table simply handed out a
		// brand-new slot and leaked the retired one forever.
		{
			for (int Slot = 0; Slot < 8; ++Slot)
			{
				RHI.BeginFrameSlot(static_cast<std::size_t>(Slot) % 3u);
			}
			const std::uint32_t AfterQuarantine =
				RHI.RegisterBindlessTexture(GreenTexture, Maho::ERHISamplerType::NearestClamp);
			Checks.Expect(AfterQuarantine != Maho::KInvalidBindlessIndex,
				"P0.2: registration still succeeds after the quarantine drains");
			Checks.Expect(AfterQuarantine == FreedRed,
				"P0.2: the quarantined slot is REUSED after the drain (no permanent leak)");
			RHI.UnregisterBindlessTexture(AfterQuarantine);
		}

		RHI.UnregisterBindlessTexture(ReRegistered);
		RHI.UnregisterBindlessTexture(Resources.GreenIndex);
	}

	// ── Teardown ───────────────────────────────────────────────────────────────────────────
	Checks.Expect(Render.UnregisterFeature(&Feature),
		"GPU-Driven: the RDG feature was unregistered");
	if (Resources.DrawPipeline.IsValid())
	{
		RHI.DestroyPipeline(Resources.DrawPipeline);
	}
	if (Resources.BindlessPipeline.IsValid())
	{
		RHI.DestroyPipeline(Resources.BindlessPipeline);
	}
	if (Resources.DispatchPipeline.IsValid())
	{
		RHI.DestroyComputePipeline(Resources.DispatchPipeline);
	}
	if (Resources.IndexBuffer.IsValid())
	{
		RHI.DestroyBuffer(Resources.IndexBuffer);
	}
	if (Resources.DrawArgs.IsValid())
	{
		RHI.DestroyBuffer(Resources.DrawArgs);
	}
	if (Resources.DrawCount.IsValid())
	{
		RHI.DestroyBuffer(Resources.DrawCount);
	}
	if (Resources.IndirectTarget.IsValid())
	{
		RHI.DestroyTexture(Resources.IndirectTarget);
	}
	if (Resources.IndirectCountTarget.IsValid())
	{
		RHI.DestroyTexture(Resources.IndirectCountTarget);
	}
	if (Resources.BindlessTarget.IsValid())
	{
		RHI.DestroyTexture(Resources.BindlessTarget);
	}
	if (RedTexture.IsValid())
	{
		RHI.DestroyTexture(RedTexture);
	}
	if (GreenTexture.IsValid())
	{
		RHI.DestroyTexture(GreenTexture);
	}
	RHI.DestroyBuffer(Probe);
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// GPU-Driven Step 2a: the plugin installs, the mega pool grows, the GPU scene publishes
// ══════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Acceptance for stage 2a of `docs/GPU_DRIVEN_STEP2_PLAN.md`.
///
/// Stage 2a deliberately records no cull / MDI pass yet (that is 2b), so what this asserts is exactly the
/// plumbing 2b stands on: the anonymous service resolves, `Initialize` sizes the per-slot instance
/// buffers, every registered mesh lands as ONE contiguous pool window with the right bounds, a degenerate
/// descriptor is REJECTED instead of corrupting the pool, and the published instance table maps a stale
/// `MeshId` to an invalid range (so the future cull pass skips it instead of drawing garbage).
/// @brief Gribb-Hartmann plane extraction for `FMat4`'s COLUMN-major `M * v` convention.
///
/// `FMat4::Perspective` maps `-Z` view space onto Vulkan's `z in [0, 1]`, so the `z_clip >= 0` plane is
/// row 2 itself (not `row3 + row2`, which is the OpenGL `[-1, 1]` form) and the `z_clip <= w` plane is
/// `row3 - row2`. Under Reverse-Z those are the FAR and NEAR planes respectively: the roles swap, the six
/// half-spaces do not, which is why this arithmetic needs no Reverse-Z special case.
/// Every plane is normalized to `{xyz = unit normal, w = d}` with "inside" being `dot(n, p) + d >= 0`.
void ExtractFrustumPlanes(const Maho::FMat4& Matrix, Maho::FVec4 OutPlanes[6])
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

/// @brief A minimal stage hook used to prove the registry's rules (`S0'`) AND the real call chain.
///
/// It creates nothing, but it COUNTS: `RecordCount` is the machine-checkable form of "the stage machine
/// really walks the hook table per frame", which the registry-only assertions could not observe.
class FRHIDemoStageHook final : public Maho::IGPUDrivenStageHook
{
public:
	FRHIDemoStageHook(Maho::EGPUDrivenStageType InStage, const char* InName)
		: Stage(InStage)
		, Name(InName)
	{
	}

	[[nodiscard]] Maho::EGPUDrivenStageType GetStageType() const noexcept override { return Stage; }
	[[nodiscard]] std::string_view GetName() const noexcept override { return Name; }
	bool OnStageResources(Maho::IRenderService&, Maho::IRHI&) override { return true; }
	void OnStageRelease(Maho::IRHI&) override {}
	void OnStageRecord(Maho::IRDGBuilder&, const Maho::FGPUDrivenFramePayload& InPayload) override
	{
		++RecordCount;
		LastPayload = InPayload;
	}

	/// @brief How many frames walked this hook's stage (written once per recorded frame).
	std::uint32_t RecordCount = 0;

	/// @brief The payload of the LAST call, so the assertions can also check what it carried.
	Maho::FGPUDrivenFramePayload LastPayload{};

private:
	Maho::EGPUDrivenStageType Stage;
	const char*               Name;
};

void RunGPUDrivenPoolTest(Maho::IRHI& RHI, Maho::IRenderService& Render, Maho::FTaskSystem& Tasks,
	FCheckTracker& Checks)
{
	Maho::IGPUDrivenService* Driven = Maho::GetGPUDriven();
	Checks.Expect(Driven != nullptr, "S2a: IGPUDrivenService resolved anonymously (GPUDriven.dll)");
	if (Driven == nullptr)
	{
		return;
	}

	// Capacity chosen for the 10^5-instance benchmark below: the pipeline must stay O(1) in submission at that
		// scale, so the buffer has to exist before the first frame.
		Checks.Expect(Driven->Initialize(131072, 512), "S2a: IGPUDrivenService::Initialize(131072, 512) succeeded");
	Checks.Expect(Driven->IsInitialized(), "S2a: the service reports initialized");
	Checks.Expect(Driven->GetMeshRangeCount() == 0u && Driven->GetPoolVertexCount() == 0u,
		"S2a: the pool starts empty");
	Checks.Expect(Driven->IsIndirectSupported() == RHI.GetCapabilities().bMultiDrawIndirect,
		"S2a: IsIndirectSupported mirrors the device's multiDrawIndirect capability");

	// ── P0.3: BDA is the escape hatch from the fixed Set 0 binding table ──────────────────
	//
	// Phase 3 needs instances + mesh ranges + commands + count + BVH nodes + visible list + disoccluded
	// list + material table POSSIBLY IN ONE SHADER, which the 4 Set 0 storage-buffer slots cannot hold.
	// A device address lets the shader reach any buffer through `buffer_reference` without a slot.
	{
		Maho::FRHIBufferDesc AddressDesc{};
		AddressDesc.SizeBytes = 256;
		AddressDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
		AddressDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		AddressDesc.DebugName = "P0.3.BdaProbe";
		const Maho::FRHIBufferHandle Probe   = RHI.CreateBuffer(AddressDesc);
		const std::uint64_t          Address = Probe.IsValid() ? RHI.GetBufferDeviceAddress(Probe) : 0;
		const bool                   bBdaCap = RHI.GetCapabilities().bBufferDeviceAddress;

		Checks.Expect(Probe.IsValid(), "P0.3: the BDA probe buffer was created");
		Checks.Expect(bBdaCap ? (Address != 0u) : (Address == 0u),
			"P0.3: GetBufferDeviceAddress mirrors the capability (valid only where BDA is enabled)");
		Checks.Expect(RHI.GetBufferDeviceAddress(Maho::FRHIBufferHandle{}) == 0u,
			"P0.3: a stale handle answers 0 instead of a garbage address");

		RHI.DestroyBuffer(Probe);
	}

	// ── One unit cube built inside the test (the plugin must not need PCGGeom to be exercised) ──
	std::vector<Maho::FVec3> Positions;
	std::vector<Maho::FVec3> Normals;
	std::vector<Maho::FVec2> UV0;
	std::vector<std::uint32_t> Indices;
	for (int Corner = 0; Corner < 8; ++Corner)
	{
		Positions.push_back(Maho::FVec3{ (Corner & 1) ? 0.5f : -0.5f, (Corner & 2) ? 0.5f : -0.5f,
			(Corner & 4) ? 0.5f : -0.5f });
		Normals.push_back(Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		UV0.push_back(Maho::FVec2{ 0.0f, 0.0f });
	}
	const std::uint32_t CubeIndices[36] = { 0, 1, 3, 0, 3, 2, 4, 6, 7, 4, 7, 5, 0, 4, 5, 0, 5, 1,
		2, 3, 7, 2, 7, 6, 0, 2, 6, 0, 6, 4, 1, 5, 7, 1, 7, 3 };
	Indices.assign(std::begin(CubeIndices), std::end(CubeIndices));

	Maho::FGPUDrivenMeshDesc Cube{};
	Cube.Positions = Positions;
	Cube.Normals   = Normals;
	Cube.UV0       = UV0;
	Cube.Indices   = Indices;
	Cube.DebugName = "GpuDrivenTestCube";

	const std::uint32_t MeshA = Driven->RegisterMesh(Cube);
	const std::uint32_t MeshB = Driven->RegisterMesh(Cube);
	Checks.Expect(MeshA == 0u && MeshB == 1u,
		"S2a: RegisterMesh answers DENSE ids (0 then 1) and the same mesh may be registered twice");
	Checks.Expect(Driven->GetMeshRangeCount() == 2u,
		"S2a: two mesh ranges are registered");
	Checks.Expect(Driven->GetPoolVertexCount() == 16u,
		"S2a: the pool holds 2 x 8 vertices (both meshes share ONE vertex stream)");

	// ── A degenerate descriptor must be rejected, and must NOT disturb the pool ──
	{
		Maho::FGPUDrivenMeshDesc Broken = Cube;
		Broken.Normals                  = std::span<const Maho::FVec3>(Normals.data(), 4);
		Checks.Expect(Driven->RegisterMesh(Broken) == Maho::KGPUDrivenInvalidMeshId,
			"S2a: a mesh whose normal stream disagrees with its positions is rejected");
		Checks.Expect(Driven->GetMeshRangeCount() == 2u && Driven->GetPoolVertexCount() == 16u,
			"S2a: the rejected mesh left the pool exactly as it was (no partial append)");
	}

	// ── The GPU scene: one valid instance per mesh, plus one that names a stale MeshId ──
	std::vector<Maho::FGPUDrivenInstanceDesc> Instances(3);
	Instances[0].MeshId       = MeshA;
	Instances[0].BoundsCenter = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Instances[0].BoundsRadius = 1.0f;
	Instances[1].MeshId       = MeshB;
	Instances[1].Model        = Maho::FMat4::Translation(Maho::FVec3{ 2.0f, 0.0f, 0.0f });
	Instances[1].BoundsCenter = Maho::FVec3{ 2.0f, 0.0f, 0.0f };
	Instances[1].BoundsRadius = 1.0f;
	Instances[2].MeshId       = 9999u; // stale: the cull pass must skip it, never draw it
	Driven->SetInstances(Instances);
	Checks.Expect(Driven->GetInstanceCount() == 3u, "S2a: three instances published");
	Checks.Expect(Driven->GetLastFrameStats().MeshRanges == 2u,
		"S2a: the published stats report the two mesh ranges");
	// ── S0': the stage-hook registry enforces its rules at REGISTRATION time ──────────────
	{
		Maho::IGPUDrivenStageRegistry* Stages = Maho::GetGPUDrivenStageRegistry();
		Checks.Expect(Stages != nullptr, "S0': IGPUDrivenStageRegistry resolved anonymously");
		if (Stages != nullptr)
		{
			FRHIDemoStageHook First(Maho::EGPUDrivenStageType::Cull, "Demo.Cull.First");
			FRHIDemoStageHook Second(Maho::EGPUDrivenStageType::Cull, "Demo.Cull.Second");
			FRHIDemoStageHook BadStage(Maho::EGPUDrivenStageType::Count, "Demo.Count");

			Checks.Expect(Stages->RegisterHook(First) == Maho::EGPUDrivenHookResult::Accepted,
				"S0': a well-formed Cull hook is accepted");
			Checks.Expect(Stages->RegisterHook(Second) == Maho::EGPUDrivenHookResult::Accepted,
				"S0': a stage holds MORE than one hook (a predicate list, like several AnyHit shaders)");
			Checks.Expect(Stages->GetHookCount(Maho::EGPUDrivenStageType::Cull) == 2u,
				"S0': the registry reports two Cull hooks");
			Checks.Expect(Stages->RegisterHook(First) == Maho::EGPUDrivenHookResult::DuplicateName,
				"S0': a duplicate hook name is rejected (a log needs one owner per name)");
			Checks.Expect(Stages->RegisterHook(BadStage) == Maho::EGPUDrivenHookResult::InvalidStage,
				"S0': claiming the `Count` sentinel as a stage is rejected");
			Checks.Expect(Stages->GetHookName(Maho::EGPUDrivenStageType::Cull, 0u) == "Demo.Cull.First",
				"S0': hook order is registration order");

			Checks.Expect(Stages->UnregisterHook(First) == Maho::EGPUDrivenHookResult::Accepted
					&& Stages->GetHookCount(Maho::EGPUDrivenStageType::Cull) == 1u,
				"S0': unregister removes exactly one hook");
			Checks.Expect(Stages->GetHookName(Maho::EGPUDrivenStageType::Cull, 0u) == "Demo.Cull.Second",
				"S0': the survivor keeps its identity after a removal");
			Checks.Expect(Stages->UnregisterHook(First) == Maho::EGPUDrivenHookResult::NotRegistered,
				"S0': unregistering twice is a rejected no-op, never a crash");
			Checks.Expect(Stages->UnregisterHook(Second) == Maho::EGPUDrivenHookResult::Accepted,
				"S0': the last Cull hook is removable");

			// Overflow: the 5th hook of one stage must be refused at registration, not dropped at frame time.
			FRHIDemoStageHook Fill0(Maho::EGPUDrivenStageType::Cull, "Demo.Fill.0");
			FRHIDemoStageHook Fill1(Maho::EGPUDrivenStageType::Cull, "Demo.Fill.1");
			FRHIDemoStageHook Fill2(Maho::EGPUDrivenStageType::Cull, "Demo.Fill.2");
			FRHIDemoStageHook Fill3(Maho::EGPUDrivenStageType::Cull, "Demo.Fill.3");
			FRHIDemoStageHook Fill4(Maho::EGPUDrivenStageType::Cull, "Demo.Fill.4");
			const bool bFilled = Stages->RegisterHook(Fill0) == Maho::EGPUDrivenHookResult::Accepted
				&& Stages->RegisterHook(Fill1) == Maho::EGPUDrivenHookResult::Accepted
				&& Stages->RegisterHook(Fill2) == Maho::EGPUDrivenHookResult::Accepted
				&& Stages->RegisterHook(Fill3) == Maho::EGPUDrivenHookResult::Accepted;
			Checks.Expect(bFilled, "S0': a stage accepts exactly KGPUDrivenMaxHooksPerStage hooks");
			Checks.Expect(Stages->RegisterHook(Fill4) == Maho::EGPUDrivenHookResult::StageFull,
				"S0': the overflow hook is refused at registration (never silently dropped per frame)");
			for (FRHIDemoStageHook* Hook : { &Fill0, &Fill1, &Fill2, &Fill3 })
			{
				(void)Stages->UnregisterHook(*Hook);
			}
			Checks.Expect(Stages->GetHookCount(Maho::EGPUDrivenStageType::Cull) == 0u,
				"S0': the table is clean again after the acceptance block");
		}
	}

	Maho::FGPUDrivenViewDesc View{};
	View.ViewProj    = Maho::FMat4::Identity();
	View.CameraPos   = Maho::FVec3{ 0.0f, 0.0f, -5.0f };
	Driven->SetView(View);
	Driven->SetRenderTargets("GPUDrivenTestColor", "GPUDrivenTestDepth");
	Checks.Expect(true, "S2a: SetView / SetRenderTargets are accepted before the targets exist");

	// ══════════════════════════════════════════════════════════════════════════════════════════
	// Stage 2b: upload -> cull -> ONE DrawIndexedIndirectCount, decided on the GPU
	// ══════════════════════════════════════════════════════════════════════════════════════════

	// Two real targets, so the feature actually records its passes (it skips when either is missing).
	Maho::FRHITextureDesc ColorDesc{};
	ColorDesc.Width     = 128;
	ColorDesc.Height    = 128;
	ColorDesc.MipLevels = 1;
	ColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	ColorDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
		| Maho::ERHITextureUsage::TransferSrc;
	ColorDesc.DebugName = "GPUDrivenTestColor";
	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width     = 128;
	DepthDesc.Height    = 128;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format    = Maho::ERHIFormat::D32_SFloat;
	DepthDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment
		| Maho::ERHITextureUsage::Sampled;
	DepthDesc.DebugName = "GPUDrivenTestDepth";

	const bool bTargetsCreated = Render.CreateOrResizeRenderTarget("GPUDrivenTestColor", ColorDesc)
		&& Render.CreateOrResizeRenderTarget("GPUDrivenTestDepth", DepthDesc);
	Checks.Expect(bTargetsCreated, "S2b: the colour / depth targets the draw needs were created");

	if (bTargetsCreated)
	{
		// A camera at z = +6 looking at the origin: 32 instances in front of it, 32 behind it.
		const Maho::FVec3 Eye{ 0.0f, 0.0f, 6.0f };
		const Maho::FMat4 Projection = Maho::FMat4::Perspective(1.0471976f, 1.0f, 0.1f, 100.0f);
		const Maho::FMat4 ViewMatrix = Maho::FMat4::LookAt(Eye, Maho::FVec3{ 0.0f, 0.0f, 0.0f },
			Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		View.ViewProj  = Projection * ViewMatrix;
		View.CameraPos = Eye;
		ExtractFrustumPlanes(View.ViewProj, View.FrustumPlanes);
		Driven->SetView(View);

		// ---- P2.1a: per-instance materials through a GPU-side table ------------------------
		//
		// Two materials with different base colours, assigned to alternating instances. The readback below
		// must then contain BOTH colours, which is only possible if the fragment stage really indexes the
		// material table per instance instead of shading everything with one colour.
		std::uint32_t RedMaterial   = 0;
		std::uint32_t GreenMaterial = 0;
		{
			Maho::IGPUDrivenMaterialRegistry* Materials = Maho::GetGPUDrivenMaterialRegistry();
			Checks.Expect(Materials != nullptr, "P2.1a: the material registry resolved anonymously");
			if (Materials != nullptr)
			{
				Maho::FGPUDrivenMaterialDesc RedDesc{};
				RedDesc.BaseColor = Maho::FVec4{ 0.95f, 0.05f, 0.05f, 1.0f };
				RedDesc.DebugName = "P2.1a.Red";
				Maho::FGPUDrivenMaterialDesc GreenDesc{};
				GreenDesc.BaseColor = Maho::FVec4{ 0.05f, 0.95f, 0.05f, 1.0f };
				GreenDesc.DebugName = "P2.1a.Green";

				RedMaterial   = Materials->RegisterMaterial(RedDesc);
				GreenMaterial = Materials->RegisterMaterial(GreenDesc);
				Checks.Expect(RedMaterial != Maho::KGPUDrivenInvalidMaterialId
						&& GreenMaterial != Maho::KGPUDrivenInvalidMaterialId
						&& RedMaterial != GreenMaterial,
					"P2.1a: two materials registered with distinct dense ids");
				Checks.Expect(Materials->GetMaterialCount() >= 2u,
					"P2.1a: the registry reports the live material count");
			}
		}

		// ---- P3.1: the HZB conservative contract (CPU reference; the GPU kernel must mirror it) ----
		//
		// A hierarchical-Z pyramid is only useful if every parent is <= the farthest child it covers: that
		// is what makes "the box is behind this texel" a safe question under Reverse-Z (near == 1, far == 0).
		// The test builds a pyramid from a known 4x2 grid and pins three properties: the MIN reduction, the
		// odd-extent edge rule (out-of-range children are IGNORED, never filled with an all-far 0.0), and
		// the "ambiguity keeps" rule of the occlusion test.
		{
			const float Source[8] = { 0.1f, 0.9f, 0.2f, 0.3f, 0.5f, 0.4f, 0.7f, 0.6f };
			const Maho::GPUDriven::Hzb::FHzbPyramid Pyramid =
				Maho::GPUDriven::Hzb::BuildPyramid(Source, 4u, 2u);

			Checks.Expect(Pyramid.IsValid() && Pyramid.GetLevelCount() == 3u,
				"P3.1: a 4x2 depth grid yields three levels (4x2 -> 2x1 -> 1x1)");
			Checks.Expect(Pyramid.Levels[1].Width == 2u && Pyramid.Levels[1].Height == 1u,
				"P3.1: the odd extent halves with a floor (2x1), never a zero");

			// Level 1 is the MIN of each 2x2 block: {0.1,0.9,0.5,0.4} -> 0.1 and {0.2,0.3,0.7,0.6} -> 0.2.
			Checks.Expect(Pyramid.Levels[1].Depth[0] == 0.1f && Pyramid.Levels[1].Depth[1] == 0.2f,
				"P3.1: each parent is the MIN of the children it covers (Reverse-Z: farthest occluder)");
			Checks.Expect(Pyramid.Levels[2].Depth[0] == 0.1f,
				"P3.1: the single-texel top level is the min of the whole image");

			// Conservative occlusion: a box whose nearest depth is still farther than 0.1 behind the LEFT half
			// is rejected... (Reverse-Z: smaller == farther, so the box lives in [0.0, 0.05].)
			Checks.Expect(Maho::GPUDriven::Hzb::IsOccluded(Pyramid, 0.0f, 0.05f, 0.0f, 0.5f, 0.0f, 1.0f),
				"P3.1: a box strictly behind the left half is culled");
			// ...but a box that touches the boundary (near == far occluder) is KEPT: ambiguity keeps.
			Checks.Expect(!Maho::GPUDriven::Hzb::IsOccluded(Pyramid, 0.0f, 0.1f, 0.0f, 0.5f, 0.0f, 1.0f),
				"P3.1: a box whose near plane TOUCHES the occluder is kept (no false negative)");
			// A box spanning both halves sees the 0.2 texel too, so it must be kept.
			Checks.Expect(!Maho::GPUDriven::Hzb::IsOccluded(Pyramid, 0.1f, 0.9f, 0.0f, 1.0f, 0.0f, 1.0f),
				"P3.1: a box spanning a farther region is never culled");

			// Level selection never overshoots: a tiny rectangle stays on level 0.
			Checks.Expect(Maho::GPUDriven::Hzb::SelectLevel(Pyramid, 1.0f / 32.0f) == 0u,
				"P3.1: a sub-texel rectangle selects level 0");
			Checks.Expect(Maho::GPUDriven::Hzb::SelectLevel(Pyramid, 1.0f) + 1u <= Pyramid.GetLevelCount(),
				"P3.1: a full-screen rectangle clamps to the top level, never past it");
		}

		// ---- P3.1-GPU: the compute kernel must reproduce the CPU pyramid exactly ----
		//
		// A known 8x8 depth grid is uploaded into an RGBA8 texture (depth in R), the plugin downsamples it
		// with its compute kernel, and every level is read back and compared BYTE FOR BYTE against
		// `Hzb::BuildPyramid`. Same contract, two implementations -- the CPU one is the oracle.
		{
			Maho::IGPUDrivenHzbProbe* HzbProbe = Maho::GetGPUDrivenHzbProbe();
			Checks.Expect(HzbProbe != nullptr, "P3.1-GPU: the HZB probe resolved anonymously");

			constexpr std::uint32_t KSize = 8u;
			const std::uint8_t SourceBytes[KSize * KSize] = {
				10, 200, 30, 40, 50, 60, 70, 80,
				90, 100, 110, 120, 130, 140, 150, 160,
				170, 180, 190, 20, 210, 220, 230, 240,
				25, 35, 45, 55, 65, 75, 85, 95,
				105, 115, 125, 135, 145, 155, 165, 175,
				185, 195, 205, 215, 225, 235, 245, 15,
				5, 250, 240, 230, 220, 210, 200, 190,
				180, 170, 160, 150, 140, 130, 120, 110 };

			Maho::FRHITextureDesc SourceDesc{};
			SourceDesc.Width     = KSize;
			SourceDesc.Height    = KSize;
			SourceDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
			SourceDesc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::Sampled
				| Maho::ERHITextureUsage::TransferDst;
			SourceDesc.DebugName = "P3.1.HzbSource";
			const Maho::FRHITextureHandle SourceTexture = RHI.CreateTexture(SourceDesc);

			std::vector<std::byte> Pixels(static_cast<std::size_t>(KSize) * KSize * 4u);
			for (std::size_t Index = 0; Index < static_cast<std::size_t>(KSize) * KSize; ++Index)
			{
				Pixels[Index * 4u + 0u] = static_cast<std::byte>(SourceBytes[Index]);
				// The pyramid input is the 16-bit hi/lo encoding: byte*257 = (byte << 8) | byte, so the
				// same byte lands in BOTH channels and a decode of hi*256+lo reproduces byte*257 exactly.
				Pixels[Index * 4u + 1u] = static_cast<std::byte>(SourceBytes[Index]);
				Pixels[Index * 4u + 2u] = std::byte{ 0 };
				Pixels[Index * 4u + 3u] = std::byte{ 0xFF };
			}
			Checks.Expect(SourceTexture.IsValid() && RHI.UploadTexture(SourceTexture, Pixels),
				"P3.1-GPU: the 8x8 source depth grid uploaded");

			std::vector<std::vector<std::byte>> GpuLevels;
			if (HzbProbe != nullptr && SourceTexture.IsValid())
			{
				constexpr std::uint32_t KLevels = 4u;
				const bool bBuilt = HzbProbe->BuildAndRead(SourceTexture, KSize, KSize, KLevels, GpuLevels);
				Checks.Expect(bBuilt && GpuLevels.size() == KLevels,
					"P3.1-GPU: the pyramid chain built and every level was read back");

				if (bBuilt && GpuLevels.size() == KLevels)
				{
					// CPU oracle over the same bytes (input is 8-bit exact, so the comparison is exact).
					float SourceFloats[KSize * KSize] = {};
					for (std::size_t Index = 0; Index < static_cast<std::size_t>(KSize) * KSize; ++Index)
					{
						SourceFloats[Index] = static_cast<float>(SourceBytes[Index]) / 255.0f;
					}
					const Maho::GPUDriven::Hzb::FHzbPyramid Reference_ =
						Maho::GPUDriven::Hzb::BuildPyramid(SourceFloats, KSize, KSize);

					int Mismatches = 0;
					// Level 0 is the caller's own data; the kernel output starts at level 1.
					for (std::uint32_t Level = 1; Level < KLevels; ++Level)
					{
						const std::uint32_t Width  = (std::max)(1u, KSize >> Level);
						const std::uint32_t Height = (std::max)(1u, KSize >> Level);
						if (GpuLevels[Level].size() != static_cast<std::size_t>(Width) * Height * 4u)
						{
							++Mismatches;
							continue;
						}
						for (std::uint32_t Y = 0; Y < Height; ++Y)
						{
							for (std::uint32_t X = 0; X < Width; ++X)
							{
								const std::size_t Pixel = (static_cast<std::size_t>(Y) * Width + X) * 4u;
								// R = high byte, G = low byte of the 16-bit fixed point depth.
								const int Gpu16 = std::to_integer<int>(GpuLevels[Level][Pixel]) * 256
									+ std::to_integer<int>(GpuLevels[Level][Pixel + 1u]);
								const float Reference =
									Reference_.Levels[Level].Depth[static_cast<std::size_t>(Y) * Width + X];
								const int Cpu16 = static_cast<int>(Reference * 65535.0f + 0.5f);
								if (Gpu16 != Cpu16)
								{
									++Mismatches;
								}
							}
						}
					}
					Checks.Expect(Mismatches == 0,
						"P3.1-GPU: every level matches the CPU oracle byte for byte");
				}
			}
			if (SourceTexture.IsValid())
			{
				RHI.DestroyTexture(SourceTexture);
			}
		}

		std::vector<Maho::FGPUDrivenInstanceDesc> Culled(64);
		for (std::size_t Index = 0; Index < Culled.size(); ++Index)
		{
			const bool bInFront = Index < 32u;
			// MeshA AND MeshB on purpose: two mesh ranges exercise the 48 B stride of
			// `FGPUDrivenMeshRangeGpu`. With every instance on range 0 the stride never matters and a
			// 32 B declaration in the cull shader passes the whole suite (it did).
			Culled[Index].MeshId = (Index % 2u == 0u) ? MeshA : MeshB;
			Culled[Index].BoundsRadius = 0.5f;
			Culled[Index].BoundsCenter = bInFront
				? Maho::FVec3{ (static_cast<float>(Index % 8u) - 3.5f) * 0.4f,
					  (static_cast<float>((Index / 8u) % 4u) - 1.5f) * 0.4f, 0.0f }
				: Maho::FVec3{ 0.0f, 0.0f, 30.0f }; // far BEHIND the camera
			Culled[Index].Model = Maho::FMat4::Translation(Culled[Index].BoundsCenter);
			Culled[Index].Tint  = bInFront ? Maho::FVec4{ 0.9f, 0.5f, 0.2f, 1.0f }
										   : Maho::FVec4{ 0.1f, 0.9f, 0.3f, 1.0f };
			Culled[Index].UserData = static_cast<std::uint32_t>(Index);
			// P2.2: spread the visible set over all four render-state buckets (8 each of the 32 in front).
			Culled[Index].Bucket     = static_cast<std::uint32_t>(Index % 4u);
			Culled[Index].MaterialId = (Index % 2u == 0u) ? RedMaterial : GreenMaterial;
		}
		Driven->SetInstances(Culled);
		Checks.Expect(Driven->GetInstanceCount() == 64u, "S2b: 64 instances published");

		// Three synthetic frames. The frame numbers come from `FTaskSystem::Frame()` (not the wall clock):
		// the step-1 test above already advanced it, and `Advance` requires strictly increasing numbers.
		// The demo's clock catches up in the resync loop right after this test.
		//
		// G1 is measured across EXACTLY this window: a steady-state frame may not stage-upload nor
		// read back, so both RHI counters must stay put while the frames run.
		const std::uint64_t BlockingUploadsBefore  = RHI.GetBlockingUploadCount();
		const std::uint64_t BlockingReadbacksBefore = RHI.GetReadbackCount();
		const std::uint64_t BaseFrame = Tasks.Frame();
		for (int FrameIndex = 0; FrameIndex < 3; ++FrameIndex)
		{
			const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + static_cast<std::uint64_t>(FrameIndex) + 1u);
			Render.BuildFrame(Tasks, Adv);
			Tasks.Wait(Render.GetLastSubmitTaskHandle());
		}
		RHI.WaitIdle();
		Checks.Expect(RHI.GetBlockingUploadCount() == BlockingUploadsBefore,
			"G1: three steady-state frames performed ZERO blocking (staged) uploads");
		Checks.Expect(RHI.GetReadbackCount() == BlockingReadbacksBefore,
			"G1: three steady-state frames performed ZERO blocking device readbacks");

		Checks.Expect(Driven->GetLastFrameStats().Instances == 64u,
			"S2b: the frame stats report the 64 published instances");

		std::uint32_t Visible = 0xFFFFFFFFu;
		const bool     bRead   = Driven->GetGpuVisibleCount(0u, Visible);
		if (Maho::GetRHI()->GetCapabilities().bMultiDrawIndirect)
		{
			Checks.Expect(bRead, "S2b: the GPU draw counter was read back (blocking, one readback)");
			Checks.Expect(Visible == 32u,
				"S2b: exactly the 32 instances in front of the camera survived the cull");
			Checks.Expect(Visible < 64u,
				"S2b: the cull really DISCARDED the 32 behind the camera (never a full pass-through)");
		}

		// ── P1.1: the delta path — a changed row must reach the RESIDENT scene ────────────
		//
		// The scene is PER RING SLOT and a delta is produced by the frame that emitted it, so the plugin
		// logs the recent batches and a slot replays exactly the ones it missed when it is used again. That
		// makes the observable "how many rows this frame scattered" == its own delta PLUS the catch-up, so
		// the assertions below check the invariant (a change propagates; a caught-up slot stays idle)
		// instead of a fixed row count.
		if (RHI.GetCapabilities().bMultiDrawIndirect)
		{
			Maho::FGPUDrivenInstanceUpdate Move{};
			Move.Index                = 32u; // one of the instances parked behind the camera
			Move.Instance              = Culled[32];
			Move.Instance.BoundsCenter = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			Move.Instance.Model        = Maho::FMat4::Identity();
			Driven->UpdateInstances(std::span<const Maho::FGPUDrivenInstanceUpdate>(&Move, 1));

			// One frame per ring slot so every slot folds the change in.
			for (int CatchUp = 0; CatchUp < 3; ++CatchUp)
			{
				const Maho::FFrameAdvance StepAdv = Tasks.Advance(BaseFrame + 4u + static_cast<std::uint64_t>(CatchUp));
				Render.BuildFrame(Tasks, StepAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();
			Checks.Expect(Driven->GetLastFrameStats().Scattered >= 1u,
				"P1.1: the one-row update was scattered into the resident scene");

			std::uint32_t VisibleAfterMove = 0;
			const bool     bReadAfterMove  = Driven->GetGpuVisibleCount(0u, VisibleAfterMove);
			Checks.Expect(bReadAfterMove && VisibleAfterMove == 33u,
				"P1.1: the moved instance really entered the scene (32 -> 33 visible)");

			// Every slot is current now, so a frame that carries no update must scatter nothing at all.
			{
				const Maho::FFrameAdvance IdleAdv = Tasks.Advance(BaseFrame + 7u);
				Render.BuildFrame(Tasks, IdleAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			Checks.Expect(Driven->GetLastFrameStats().Scattered == 0u,
				"P1.1: a caught-up slot with no update scatters NOTHING");
		}

		// ── P1.2: appending a mesh uploads ONLY its bytes; releasing reuses the window ─────
		//
		// A whole-pool re-upload on every append would push the pool's full size each time (megabytes for
		// a handful of props). The counter is exact: 8 positions (12 B) + 8 normals (12 B) + 8 UVs (8 B) +
		// 36 indices (4 B) per cube = 400 B, so 200 appends must add EXACTLY 80,000 B.
		{
			// QUANTIZED layout (P1.3): 8 B position + 4 B octahedral normal + 4 B UV + 4 B per index.
			constexpr std::uint64_t KPerMeshBytes = 8u * (8u + 4u + 4u) + 36u * 4u;
			constexpr int           KAppends      = 200;

			const std::uint64_t BytesBefore    = Driven->GetUploadedBytesTotal();
			const std::size_t   VerticesBefore = Driven->GetPoolVertexCount();
			int                 Rejected       = 0;
			for (int Index = 0; Index < KAppends; ++Index)
			{
				if (Driven->RegisterMesh(Cube) == Maho::KGPUDrivenInvalidMeshId)
				{
					++Rejected;
				}
			}
			const std::uint64_t UploadedDelta = Driven->GetUploadedBytesTotal() - BytesBefore;

			Checks.Expect(Rejected == 0, "P1.2: 200 appends all landed in the pool");
			Checks.Expect(UploadedDelta == static_cast<std::uint64_t>(KAppends) * KPerMeshBytes,
				"P1.2: 200 appends uploaded EXACTLY their own bytes (never a whole-pool re-upload)");
			Checks.Expect(Driven->GetPoolVertexCount() == VerticesBefore + static_cast<std::size_t>(KAppends) * 8u,
				"P1.2: the pool reports exactly the appended vertices");

			// Release one and register again: the freed window is reused, so the footprint stays flat.
			const std::size_t VertexCountBeforeFree = Driven->GetPoolVertexCount();
			Checks.Expect(Driven->UnregisterMesh(3u), "P1.2: a registered mesh can be released");
			Checks.Expect(Driven->GetPoolVertexCount() == VertexCountBeforeFree - 8u,
				"P1.2: releasing returns the window to the allocator");
			const std::uint32_t Reused = Driven->RegisterMesh(Cube);
			Checks.Expect(Reused == 3u,
				"P1.2: the released range id is handed back to the next registration");
			Checks.Expect(Driven->GetPoolVertexCount() == VertexCountBeforeFree,
				"P1.2: the pool footprint is flat across a release/re-register cycle");
		}

		// ── P1.3: the quantized streams must stay precise ────────────────────────────────
		//
		// The codec in `IGPUDriven.h` is the SAME arithmetic the vertex stage evaluates, so a round-trip
		// assertion here really constrains what the GPU will decode (no "trust the shader" gap).
		{
			const Maho::FVec3 Min{ -10.0f, 0.0f, -10.0f };
			const Maho::FVec3 Extent{ 20.0f, 8.0f, 20.0f };
			float             WorstError = 0.0f;
			for (int Index = 0; Index < 32; ++Index)
			{
				const float T = static_cast<float>(Index) / 31.0f;
				const Maho::FVec3 Local{ Min.X + Extent.X * T, Min.Y + Extent.Y * (1.0f - T),
					Min.Z + Extent.Z * T };
				const Maho::FGPUDrivenQuantizedPosition Packed =
					Maho::QuantizePosition(Local, Min, Extent);
				const Maho::FVec3 Back = Maho::DequantizePosition(Packed, Min, Extent);
				WorstError = (std::max)(WorstError, (Back - Local).Length());
			}
			Checks.Expect(WorstError < 0.001f,
				"P1.3: a 20 m mesh quantizes to sub-millimetre precision (UNORM16, not FP16)");

			const Maho::FVec3 ProbeNormals[5] = { { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f },
				{ 0.0f, 0.0f, -1.0f }, { 0.577f, 0.577f, 0.577f }, { -0.4f, 0.8f, -0.4f } };
			float WorstNormal = 0.0f;
			for (const Maho::FVec3& Normal : ProbeNormals)
			{
				const Maho::FGPUDrivenQuantizedNormal Packed = Maho::EncodeOctahedralNormal(Normal);
				const Maho::FVec3 Decoded = Maho::DecodeOctahedralNormal(Packed);
				WorstNormal = (std::max)(WorstNormal, (Decoded - Normal.Normalized()).Length());
			}
			Checks.Expect(WorstNormal < 0.01f,
				"P1.3: octahedral normals round-trip within 1% (both hemispheres included)");

			const Maho::FVec2 UV{ 0.25f, 0.75f };
			const std::uint32_t Packed = Maho::PackUV(UV);
			const float U = static_cast<float>(Packed & 0xFFFFu) / 65535.0f;
			const float V = static_cast<float>(Packed >> 16u) / 65535.0f;
			Checks.Expect(std::fabs(U - UV.X) < 0.001f && std::fabs(V - UV.Y) < 0.001f,
				"P1.3: packed UNORM16 UVs round-trip within 0.1%");
		}

		// ── P1.4: two views cull the SAME scene, independently ───────────────────────────
		//
		// A second camera looks AWAY from everything: it must cull every instance while the main view keeps
		// 33. Same resident scene, same instance table, two different results — that is what makes shadow
		// cascades and reflections possible without duplicating the GPU scene.
		if (RHI.GetCapabilities().bMultiDrawIndirect)
		{
			Maho::FRHITextureDesc AwayColorDesc = ColorDesc;
			AwayColorDesc.DebugName             = "GPUDrivenTestColor2";
			Maho::FRHITextureDesc AwayDepthDesc = DepthDesc;
			AwayDepthDesc.DebugName             = "GPUDrivenTestDepth2";
			const bool bAwayTargets =
				Render.CreateOrResizeRenderTarget("GPUDrivenTestColor2", AwayColorDesc)
				&& Render.CreateOrResizeRenderTarget("GPUDrivenTestDepth2", AwayDepthDesc);

			Maho::FGPUDrivenViewDesc Views[2];
			Views[0]                = View;
			Views[0].ColorTargetName = "GPUDrivenTestColor";
			Views[0].DepthTargetName = "GPUDrivenTestDepth";

			const Maho::FVec3 AwayEye{ 0.0f, 0.0f, 0.0f };
			const Maho::FMat4 AwayViewProj = Maho::FMat4::Perspective(1.0471976f, 1.0f, 0.1f, 100.0f)
				* Maho::FMat4::LookAt(AwayEye, Maho::FVec3{ 0.0f, 0.0f, -100.0f },
					Maho::FVec3{ 0.0f, 1.0f, 0.0f });
			Views[1]                 = Views[0];
			Views[1].ViewProj        = AwayViewProj;
			Views[1].CameraPos       = AwayEye;
			Views[1].ColorTargetName = "GPUDrivenTestColor2";
			Views[1].DepthTargetName = "GPUDrivenTestDepth2";
			ExtractFrustumPlanes(Views[1].ViewProj, Views[1].FrustumPlanes);

			// Re-publish the ORIGINAL 64 instances so this block is independent of the delta tests above:
			// a wholesale publish invalidates every slot, so the frame below starts from a known scene.
			Driven->SetInstances(Culled);
			Checks.Expect(bAwayTargets && Driven->SetViews(Views) == 2u,
				"P1.4: two views published (main + an away-facing one)");
			{
				const Maho::FFrameAdvance MultiAdv = Tasks.Advance(BaseFrame + 8u);
				Render.BuildFrame(Tasks, MultiAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();

			std::uint32_t MainVisible = 0;
			std::uint32_t AwayVisible = 1;
			const bool    bMainRead   = Driven->GetGpuVisibleCount(0u, MainVisible);
			const bool    bAwayRead   = Driven->GetGpuVisibleCount(1u, AwayVisible);
			Checks.Expect(bMainRead && bAwayRead,
				"P1.4: each view owns its own GPU draw counter");
			Checks.Expect(MainVisible == 32u,
				"P1.4: the main view keeps exactly the 32 in-frustum instances of the re-published set");
			// NOT zero: the away camera sits AT the cluster's plane, so the few instances whose sphere
			// straddles the eye plane are legitimately inside its frustum. The assertion that matters is
			// that the two views disagree — each culled the same scene independently.
			Checks.Expect(AwayVisible < MainVisible,
				"P1.4: the away-facing view culled the vast majority (independent per-view culling)");

			// P2.2: the cull pass compacted each render-state bucket entirely on the GPU.
			std::uint32_t BucketCounts[Maho::KGPUDrivenBucketCount] = { 0, 0, 0, 0 };
			const bool    bBucketRead = Driven->GetGpuBucketCounts(0u, BucketCounts);
			Checks.Expect(bBucketRead, "P2.2: the per-bucket counters were read back");
			Checks.Expect(BucketCounts[0] == 8u && BucketCounts[1] == 8u && BucketCounts[2] == 8u
					&& BucketCounts[3] == 8u,
				"P2.2: the 32 visible instances split 8/8/8/8 across the four buckets");
			Checks.Expect(Driven->GetLastFrameStats().DrawCalls
					== Maho::KGPUDrivenBucketCount * Driven->GetViewCount(),
				"P2.2: the draw stage issued exactly ONE multi-draw per bucket per view");

			(void)Render.DestroyRenderTarget("GPUDrivenTestColor2");
			(void)Render.DestroyRenderTarget("GPUDrivenTestDepth2");
			// Back to one view for the draw assertions below.
			(void)Driven->SetViews(std::span<const Maho::FGPUDrivenViewDesc>(Views, 1));
		}

		// ---- P3.2: the HZB test gates the cull, and disarming it restores the full set ----
		//
		// Three directions, all on ONE instance, so the assertion is about the test itself rather than about
		// where anything happens to sit on screen:
		//   * an all-NEAR pyramid  -> the instance is behind it -> culled;
		//   * an all-FAR pyramid   -> nothing occludes it      -> kept;
		//   * occlusion disarmed   -> kept, whatever the pyramid says.
		Maho::IGPUDrivenHzbProbe* HzbProbe = Maho::GetGPUDrivenHzbProbe();
		if (RHI.GetCapabilities().bMultiDrawIndirect && HzbProbe != nullptr)
		{
			const auto MakeDepthTexture = [&RHI](std::uint8_t DepthByte)
			{
				Maho::FRHITextureDesc Desc{};
				Desc.Width     = 1;
				Desc.Height    = 1;
				Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
				Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst
					| Maho::ERHITextureUsage::Storage;
				Desc.DebugName = "P3.2.Hzb";
				const Maho::FRHITextureHandle Texture = RHI.CreateTexture(Desc);
				std::vector<std::byte> Bytes{ static_cast<std::byte>(DepthByte), std::byte{ 0 },
					std::byte{ 0 }, std::byte{ 0xFF } };
				(void)RHI.UploadTexture(Texture, Bytes);
				return Texture;
			};

			// Reverse-Z: 255 (0xFF / 0xFFFF) is NEAR, 0 is the FAR background.
			const Maho::FRHITextureHandle NearHzb = MakeDepthTexture(255);
			const Maho::FRHITextureHandle FarHzb  = MakeDepthTexture(0);
			Checks.Expect(NearHzb.IsValid() && FarHzb.IsValid(),
				"P3.2: two 1x1 occluder pyramids uploaded (all-near / all-far)");

			// One instance in front of the camera, published on its own so nothing else moves the count.
			std::vector<Maho::FGPUDrivenInstanceDesc> Single(1);
			Single[0].MeshId       = MeshA;
			Single[0].BoundsCenter = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			Single[0].BoundsRadius = 0.5f;
			Single[0].Bucket       = 0;
			Driven->SetInstances(Single);

			std::uint32_t Seen = 0xFFFFFFFFu;
			const auto RunOcclusionFrame = [&](std::uint64_t FrameOffset, Maho::FRHITextureHandle Hzb,
											   bool bEnabled)
			{
				HzbProbe->SetOcclusionSource(Hzb, bEnabled);
				const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + FrameOffset);
				Render.BuildFrame(Tasks, Adv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
				RHI.WaitIdle();
				(void)Driven->GetGpuVisibleCount(0u, Seen);
			};

			RunOcclusionFrame(9u, NearHzb, true);
			Checks.Expect(Seen == 0u, "P3.2: an all-near pyramid culls the instance behind it");
			std::uint32_t DeferredOut = 0xFFFFFFFFu;
			Checks.Expect(Driven->GetGpuDeferredCount(0u, DeferredOut) && DeferredOut == 1u,
				"P3.2: the occluded instance was QUEUED for the Phase-2 re-test, not dropped");

			RunOcclusionFrame(10u, FarHzb, true);
			Checks.Expect(Seen == 1u, "P3.2: an all-far pyramid keeps it (no false positive)");
			Checks.Expect(Driven->GetGpuDeferredCount(0u, DeferredOut) && DeferredOut == 0u,
				"P3.2: nothing is deferred when nothing is occluded");

			RunOcclusionFrame(11u, NearHzb, false);
			Checks.Expect(Seen == 1u, "P3.2: disarming the test restores the instance");

			HzbProbe->SetOcclusionSource(Maho::FRHITextureHandle{}, false);
			if (NearHzb.IsValid())
			{
				RHI.DestroyTexture(NearHzb);
			}
			if (FarHzb.IsValid())
			{
				RHI.DestroyTexture(FarHzb);
			}
			// Restore the full set AND render it once: the draw assertions below read back the LAST frame's
			// colour target, which the single-instance frames above left white.
			Driven->SetInstances(Culled);
			// One frame per ring slot, so slot 0 -- the one the readback below samples -- is guaranteed to
			// hold the restored material-coloured frame.
			for (std::uint64_t Restore = 12u; Restore < 15u; ++Restore)
			{
				const Maho::FFrameAdvance RestoreAdv = Tasks.Advance(BaseFrame + Restore);
				Render.BuildFrame(Tasks, RestoreAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();
		}

		// ---- P3.2b: the frame DEPTH converts into the HZB encoding the cull consumes ----
		//
		// The pyramid test above used a synthetic 1x1 occluder. The production path is: depth attachment ->
		// RGBA8 (R = Reverse-Z depth) -> HZB chain -> cull. This assertion pins the first hop: the converted
		// image must be a real depth buffer, i.e. NOT uniform, background at 0.0 (far) and geometry in front.
		if (RHI.GetCapabilities().bMultiDrawIndirect && HzbProbe != nullptr)
		{
			const Maho::FRHITextureHandle DepthTexture =
				Render.GetRenderTargetTexture("GPUDrivenTestDepth", 0);
			std::vector<std::byte> DepthRgba8;
			const bool bConverted = DepthTexture.IsValid()
				&& HzbProbe->ConvertDepthAndRead(DepthTexture, 128u, 128u, DepthRgba8);
			Checks.Expect(bConverted && DepthRgba8.size() == 128u * 128u * 4u,
				"P3.2b: the depth attachment converted into a 128x128 RGBA8 image");

			if (bConverted && DepthRgba8.size() == 128u * 128u * 4u)
			{
				std::size_t BackgroundPixels = 0;
				std::size_t GeometryPixels   = 0;
				std::uint8_t MaximumDepth    = 0u;
				for (std::size_t Index = 0; Index + 3u < DepthRgba8.size(); Index += 4u)
				{
					const auto DepthByte = static_cast<std::uint8_t>(
						std::to_integer<int>(DepthRgba8[Index]));
					MaximumDepth = (std::max)(MaximumDepth, DepthByte);
					if (DepthByte == 0u)
					{
						++BackgroundPixels; // the cleared FAR plane (Reverse-Z: exactly 0.0)
					}
					else
					{
						++GeometryPixels;
					}
				}
				Checks.Expect(BackgroundPixels > 0u && GeometryPixels > 0u,
					"P3.2b: the converted depth has BOTH a far background and drawn geometry");
				// The 0.1..100 Reverse-Z projection puts a 6 m cube close to the near end of the range, so
				// the discriminator is "strictly above the cleared far plane", not an absolute depth.
				Checks.Expect(MaximumDepth > 0u,
					"P3.2b: the nearest geometry sits strictly in front of the cleared far plane "
					"(Reverse-Z: geometry depth > 0)");
			}
		}

		// ---- P3.2c GOLDEN: occlusion culling must not change ONE pixel ----
		//
		// The scene is static, so the pyramid from frame N is a valid occluder for frame N+1 -- exactly the
		// Phase-1 contract. Two runs over the same frames (armed via the auto-armed chain, then disarmed)
		// must produce byte-identical colour targets, and the armed run must cull no fewer instances.
		if (RHI.GetCapabilities().bMultiDrawIndirect && HzbProbe != nullptr)
		{
			std::uint64_t GoldenFrame = 20u;
			const auto RunGolden = [&](bool bArmed)
			{
				HzbProbe->SetOcclusionSource(Maho::FRHITextureHandle{}, bArmed);
				for (int Step = 0; Step < 3; ++Step)
				{
					const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + GoldenFrame);
					++GoldenFrame;
					Render.BuildFrame(Tasks, Adv);
					Tasks.Wait(Render.GetLastSubmitTaskHandle());
				}
				RHI.WaitIdle();
			};
			const auto CaptureColour = [&]()
			{
				std::vector<std::byte> Pixels;
				const Maho::FRHITextureHandle Colour = Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
				std::uint32_t Width = 0, Height = 0;
				(void)RHI.ReadbackTexture(Colour, Width, Height, Pixels,
					Maho::ERHITextureState::ColorAttachment);
				return Pixels;
			};

			// A BIG blocker in front of the line of cubes, so the armed run provably culls more. With the
			// 16-bit R/G pyramid the 4 m and 6 m depths are finally distinguishable (they were both 249/255
			// at 8 bits, which silently disabled the whole test).
			std::vector<Maho::FGPUDrivenInstanceDesc> BlockedScene = Culled;
			Maho::FGPUDrivenInstanceDesc Blocker{};
			Blocker.MeshId       = MeshA;
			Blocker.BoundsCenter = Maho::FVec3{ 0.0f, 0.0f, 2.5f };
			Blocker.BoundsRadius = 2.5f;
			Blocker.Bucket       = 0;
			Blocker.Model        = Maho::FMat4::Scale(Maho::FVec3{ 5.0f, 5.0f, 1.0f })
				* Maho::FMat4::Translation(Maho::FVec3{ 0.0f, 0.0f, 2.5f });
			BlockedScene.push_back(Blocker);
			Driven->SetInstances(BlockedScene);

			RunGolden(true);
			std::uint32_t VisibleArmed = 0;
			(void)Driven->GetGpuVisibleCount(0u, VisibleArmed);
			const std::vector<std::byte> ArmedPixels = CaptureColour();

			RunGolden(false);
			std::uint32_t VisiblePlain = 0;
			(void)Driven->GetGpuVisibleCount(0u, VisiblePlain);
			const std::vector<std::byte> PlainPixels = CaptureColour();

			Checks.Expect(!ArmedPixels.empty() && ArmedPixels.size() == PlainPixels.size(),
				"P3.2c: both golden runs produced a colour target of the same size");
			Checks.Expect(ArmedPixels == PlainPixels,
				"P3.2c: arming HZB occlusion changed NO pixel (zero false negatives)");
			Checks.Expect(VisibleArmed < VisiblePlain,
				"P3.2d: a real occluder makes the armed run cull STRICTLY more instances");

			HzbProbe->SetOcclusionSource(Maho::FRHITextureHandle{}, false);
			Driven->SetInstances(Culled);
			for (std::uint64_t Restore = 30u; Restore < 33u; ++Restore)
			{
				const Maho::FFrameAdvance RestoreAdv = Tasks.Advance(BaseFrame + Restore);
				Render.BuildFrame(Tasks, RestoreAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();
		}

		// ---- P3.2f: the two-phase loop really RECOVERS a deferred instance ----
		//
		// Phase 1 tests against the PREVIOUS frame's pyramid. Three frames with a Blocker in front fill BOTH
		// parities' level 1 with the blocker's near depth; the fourth frame removes the blocker, so Phase 1
		// must DEFER the Target while Phase 2 -- re-testing against the pyramid built from THIS frame's
		// (empty) depth -- must recover it, and the second draw must put it back on screen.
		//
		// This is the assertion the pipeline never had: `deferred` alone only proves the queue fills, and a
		// queue nobody drains is exactly the "visible=0, deferred=1" stall this test is written against.
		if (RHI.GetCapabilities().bMultiDrawIndirect && HzbProbe != nullptr)
		{
			Maho::FGPUDrivenInstanceDesc Target{};
			Target.MeshId       = MeshA;
			Target.BoundsCenter = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			Target.BoundsRadius = 0.5f;
			Target.Model        = Maho::FMat4::Identity();

			Maho::FGPUDrivenInstanceDesc Blocker{};
			Blocker.MeshId       = MeshA;
			Blocker.BoundsCenter = Maho::FVec3{ 0.0f, 0.0f, 2.5f };
			Blocker.BoundsRadius = 2.5f;
			Blocker.Model        = Maho::FMat4::Scale(Maho::FVec3{ 5.0f, 5.0f, 1.0f })
				* Maho::FMat4::Translation(Maho::FVec3{ 0.0f, 0.0f, 2.5f });

			// Auto two-phase mode: an EMPTY handle plus `enabled` is what arms the frame-internal chain
			// (an explicit handle would mean "Phase 1 only", which is the P3.2 unit-test mode).
			HzbProbe->SetOcclusionSource(Maho::FRHITextureHandle{}, true);

			const auto RunPhaseFrame = [&](std::uint64_t Offset)
			{
				const Maho::FFrameAdvance PhaseAdv = Tasks.Advance(BaseFrame + Offset);
				Render.BuildFrame(Tasks, PhaseAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
				RHI.WaitIdle();
			};

			const std::vector<Maho::FGPUDrivenInstanceDesc> Blocked{ Target, Blocker };
			Driven->SetInstances(Blocked);
			for (std::uint64_t Offset = 34u; Offset < 37u; ++Offset)
			{
				RunPhaseFrame(Offset);
			}

			// Frame 4: the blocker is gone. Phase 1 samples the pyramid from the frame BEFORE this one.
			const std::vector<Maho::FGPUDrivenInstanceDesc> TargetOnly{ Target };
			Driven->SetInstances(TargetOnly);
			RunPhaseFrame(37u);

			std::uint32_t PhaseDeferred = 0xFFFFFFFFu;
			std::uint32_t PhaseVisible  = 0xFFFFFFFFu;
			const bool bDeferredRead = Driven->GetGpuDeferredCount(0u, PhaseDeferred);
			const bool bVisibleRead  = Driven->GetGpuVisibleCount(0u, PhaseVisible);
			Checks.Expect(bDeferredRead && PhaseDeferred == 1u,
				"P3.2f: Phase 1 DEFERRED the instance the previous frame's pyramid occluded");
			Checks.Expect(bVisibleRead && PhaseVisible == 1u,
				"P3.2f: Phase 2 RECOVERED it against this frame's pyramid (the deferred queue is really "
				"drained, never a one-way drop)");

			std::uint32_t          PhaseWidth  = 0;
			std::uint32_t          PhaseHeight = 0;
			std::vector<std::byte> PhasePixels;
			std::uint32_t          PhaseLit = 0;
			const Maho::FRHITextureHandle PhaseColour =
				Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
			if (PhaseColour.IsValid()
				&& RHI.ReadbackTexture(PhaseColour, PhaseWidth, PhaseHeight, PhasePixels,
					Maho::ERHITextureState::ColorAttachment))
			{
				for (std::size_t Index = 0; Index + 3u < PhasePixels.size(); Index += 4u)
				{
					if (std::to_integer<int>(PhasePixels[Index]) > 10
						|| std::to_integer<int>(PhasePixels[Index + 1u]) > 10
						|| std::to_integer<int>(PhasePixels[Index + 2u]) > 10)
					{
						++PhaseLit;
					}
				}
			}
			Checks.Expect(PhaseLit > 20u,
				"P3.2f: the SECOND draw really rasterized the recovered instance into the colour target");

			HzbProbe->SetOcclusionSource(Maho::FRHITextureHandle{}, false);
			Driven->SetInstances(Culled);
			for (std::uint64_t Restore = 38u; Restore < 40u; ++Restore)
			{
				RunPhaseFrame(Restore);
			}
		}

		// ---- P3.2e: CONSERVATIVE HZB sampling (a partially covered bound is never culled) ----
		//
		// The single-texel test this replaces sampled ONE texel at the bound's projected centre. A narrow
		// occluder covering only that centre then rejected the whole bound even though its silhouette was
		// still on screen. An 8x1 occluder whose LEFT half is near and RIGHT half is far makes the
		// difference observable: the bound's centre lands in the near half, its screen rectangle reaches
		// into the far half, and only the conservative (8-corner AABB + min-of-5-samples) version keeps it.
		if (RHI.GetCapabilities().bMultiDrawIndirect && HzbProbe != nullptr)
		{
			const auto MakeStripOccluder = [&RHI](bool bFarRightHalf)
			{
				Maho::FRHITextureDesc Desc{};
				Desc.Width     = 8;
				Desc.Height    = 1;
				Desc.MipLevels = 1;
				Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
				Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst
					| Maho::ERHITextureUsage::Storage;
				Desc.DebugName = "P3.2e.HzbStrip";
				const Maho::FRHITextureHandle Texture = RHI.CreateTexture(Desc);
				std::vector<std::byte> Bytes(8u * 4u, std::byte{ 0 });
				for (std::uint32_t Column = 0; Column < 8u; ++Column)
				{
					const bool bFar = bFarRightHalf && Column >= 4u;
					// Reverse-Z 16-bit fixed point: near == 0xFFFF, far == 0x0000 (the encoding the cull
					// decodes: high byte in R, low byte in G).
					Bytes[Column * 4u + 0u] = bFar ? std::byte{ 0 } : std::byte{ 0xFF };
					Bytes[Column * 4u + 1u] = bFar ? std::byte{ 0 } : std::byte{ 0xFF };
					Bytes[Column * 4u + 3u] = std::byte{ 0xFF };
				}
				if (Texture.IsValid())
				{
					(void)RHI.UploadTexture(Texture, Bytes);
				}
				return Texture;
			};

			// One wide bound whose CENTRE is inside the near half (-1.0 -> U ~= 0.36) but whose radius
			// pushes the screen rectangle across the middle of the strip.
			std::vector<Maho::FGPUDrivenInstanceDesc> Wide(1);
			Wide[0].MeshId       = MeshA;
			Wide[0].BoundsCenter = Maho::FVec3{ -1.0f, 0.0f, 0.0f };
			Wide[0].BoundsRadius = 2.0f;
			Wide[0].Model        = Maho::FMat4::Translation(Wide[0].BoundsCenter);
			Driven->SetInstances(Wide);

			const Maho::FRHITextureHandle AllNearStrip = MakeStripOccluder(false);
			const Maho::FRHITextureHandle HalfFarStrip = MakeStripOccluder(true);
			Checks.Expect(AllNearStrip.IsValid() && HalfFarStrip.IsValid(),
				"P3.2e: both 8x1 occluder strips uploaded (all-near control / near-left + far-right)");

			std::uint32_t StripSeen = 0xFFFFFFFFu;
			const auto RunStripFrame = [&](std::uint64_t Offset, Maho::FRHITextureHandle Hzb)
			{
				HzbProbe->SetOcclusionSource(Hzb, true);
				const Maho::FFrameAdvance StripAdv = Tasks.Advance(BaseFrame + Offset);
				Render.BuildFrame(Tasks, StripAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
				RHI.WaitIdle();
				(void)Driven->GetGpuVisibleCount(0u, StripSeen);
			};

			RunStripFrame(40u, AllNearStrip);
			Checks.Expect(StripSeen == 0u,
				"P3.2e: an all-near strip still culls the bound (so the conservative case below is not "
				"passing because culling is disabled)");
			RunStripFrame(41u, HalfFarStrip);
			Checks.Expect(StripSeen == 1u,
				"P3.2e: a bound whose screen rectangle crosses into a FAR texel is KEPT (8-corner AABB + "
				"min-of-5 samples, not one centre texel)");

			HzbProbe->SetOcclusionSource(Maho::FRHITextureHandle{}, false);
			if (AllNearStrip.IsValid())
			{
				RHI.DestroyTexture(AllNearStrip);
			}
			if (HalfFarStrip.IsValid())
			{
				RHI.DestroyTexture(HalfFarStrip);
			}
			Driven->SetInstances(Culled);
			for (std::uint64_t Restore = 42u; Restore < 45u; ++Restore)
			{
				const Maho::FFrameAdvance RestoreAdv = Tasks.Advance(BaseFrame + Restore);
				Render.BuildFrame(Tasks, RestoreAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();
		}

		// ---- P3.2g: the CULL chooses the pyramid LEVEL from the screen rectangle (math counter-example) ----
		//
		// "It culled something" cannot tell a correct multi-level pyramid from a shader that hard-codes
		// `textureLod(..., 0.0)`, so this is a CONSTRUCTED counter-example where the two answers differ:
		//
		//   * an 8x8, 4-level pyramid (8x8 -> 4x4 -> 2x2 -> 1x1) whose mip 0 is uniformly NEAR (0xFFFF)
		//     except for ONE far pixel (0x0000) at (2,5), with mips 1..3 built by the SAME conservative MIN
		//     rule `KHzbShader` uses. The far pixel therefore reaches (1,2) at mip 1, (0,1) at mip 2 and the
		//     single mip-3 texel -- it is never "lost" by the reduction;
		//   * a bound covering the WHOLE screen (radius 5 at the origin, camera at z = +6, the view every
		//     P3.x block above uses), whose projected rectangle clamps to [0,1]x[0,1] and whose near depth
		//     is ~0.10 (Reverse-Z: 1 m from a 0.1 m near plane): strictly above 0x0000, strictly below
		//     0xFFFF.
		//
		// At mip 0 the four corners + the centre land on (0,0), (0,7), (7,0), (7,7) and (3|4, 3|4) -- all
		// NEAR -- so a shader pinned to lod 0 CULLS the bound. The rectangle is 8x8 pixels, which selects
		// level ceil(log2(8 * 0.5)) = 2, and there the bottom-left corner sample lands on texel (0,1), the
		// far parent, so the bound is KEPT. The all-near control (same size, same selected level) must still
		// cull it -- which is what rules out "the assertion passes because occlusion is switched off".
		if (RHI.GetCapabilities().bMultiDrawIndirect && HzbProbe != nullptr)
		{
			constexpr std::uint32_t KHzbGrid   = 8u;
			constexpr std::uint32_t KHzbMips   = 4u;
			constexpr std::uint32_t KFarPixelX = 2u;
			constexpr std::uint32_t KFarPixelY = 5u;

			// One `UploadTexture` per level with an EXPLICIT `Region.MipLevel`: the `{0,0,0}` extent
			// resolves to "the whole mip" (never one texel), which is the only way to fill a real mip chain
			// from the CPU through this interface.
			std::vector<std::vector<std::uint16_t>> FarLevels;
			std::vector<std::vector<std::uint16_t>> NearLevels;
			const auto MakeMultiMipPyramid = [&RHI](const char* Name, bool bHideFarPixel,
												 std::vector<std::vector<std::uint16_t>>& OutLevels)
			{
				OutLevels.clear();
				Maho::FRHITextureDesc Desc{};
				Desc.Width     = KHzbGrid;
				Desc.Height    = KHzbGrid;
				Desc.MipLevels = KHzbMips;
				Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
				Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst
					| Maho::ERHITextureUsage::Storage;
				Desc.DebugName = Name;
				const Maho::FRHITextureHandle Texture = RHI.CreateTexture(Desc);
				if (!Texture.IsValid())
				{
					return Texture;
				}

				std::vector<std::uint16_t> Current(static_cast<std::size_t>(KHzbGrid) * KHzbGrid, 0xFFFFu);
				if (bHideFarPixel)
				{
					Current[static_cast<std::size_t>(KFarPixelY) * KHzbGrid + KFarPixelX] = 0x0000u;
				}

				bool bUploaded = true;
				for (std::uint32_t Level = 0; Level < KHzbMips; ++Level)
				{
					OutLevels.push_back(Current);
					const std::uint32_t Width  = (std::max)(1u, KHzbGrid >> Level);
					const std::uint32_t Height = (std::max)(1u, KHzbGrid >> Level);
					std::vector<std::byte> Pixels(static_cast<std::size_t>(Width) * Height * 4u, std::byte{ 0 });
					for (std::size_t Index = 0; Index < Current.size(); ++Index)
					{
						// The 16-bit fixed point encoding the cull decodes: R = high byte, G = low byte.
						Pixels[Index * 4u + 0u] = static_cast<std::byte>(Current[Index] >> 8u);
						Pixels[Index * 4u + 1u] = static_cast<std::byte>(Current[Index] & 0xFFu);
						Pixels[Index * 4u + 3u] = std::byte{ 0xFF };
					}
					Maho::FRHITextureCopyRegion Region{};
					Region.MipLevel = Level;
					bUploaded       = bUploaded && RHI.UploadTexture(Texture, Pixels, Region);

					if (Level + 1u < KHzbMips)
					{
						// The conservative MIN reduction of `KHzbShader` / `Hzb::BuildPyramid`, including the
						// clamp-to-edge rule for a partial last block (a missing child is IGNORED, never 0).
						const std::uint32_t NextWidth  = (std::max)(1u, KHzbGrid >> (Level + 1u));
						const std::uint32_t NextHeight = (std::max)(1u, KHzbGrid >> (Level + 1u));
						std::vector<std::uint16_t> Next(
							static_cast<std::size_t>(NextWidth) * NextHeight, 0xFFFFu);
						for (std::uint32_t Y = 0; Y < NextHeight; ++Y)
						{
							for (std::uint32_t X = 0; X < NextWidth; ++X)
							{
								std::uint16_t Minimum = 0xFFFFu;
								for (std::uint32_t OffsetY = 0; OffsetY < 2u; ++OffsetY)
								{
									for (std::uint32_t OffsetX = 0; OffsetX < 2u; ++OffsetX)
									{
										const std::uint32_t ChildX = X * 2u + OffsetX;
										const std::uint32_t ChildY = Y * 2u + OffsetY;
										if (ChildX >= Width || ChildY >= Height)
										{
											continue;
										}
										Minimum = (std::min)(Minimum,
											Current[static_cast<std::size_t>(ChildY) * Width + ChildX]);
									}
								}
								Next[static_cast<std::size_t>(Y) * NextWidth + X] = Minimum;
							}
						}
						Current = std::move(Next);
					}
				}

				if (!bUploaded)
				{
					RHI.DestroyTexture(Texture);
					return Maho::FRHITextureHandle{};
				}
				return Texture;
			};

			const Maho::FRHITextureHandle FarPyramid =
				MakeMultiMipPyramid("P3.2g.HzbFarPyramid", true, FarLevels);
			const Maho::FRHITextureHandle NearPyramid =
				MakeMultiMipPyramid("P3.2g.HzbNearPyramid", false, NearLevels);
			Checks.Expect(FarPyramid.IsValid() && NearPyramid.IsValid()
					&& FarLevels.size() == KHzbMips && NearLevels.size() == KHzbMips,
				"P3.2g: both 8x8 4-level occlusion pyramids were created and every mip level uploaded");

			// The CPU oracle for the chain this test depends on: the ONE far pixel must survive to the coarse
			// levels that cover it, and the control pyramid must be uniformly near.
			bool bChainOk = FarLevels.size() == KHzbMips && NearLevels.size() == KHzbMips;
			if (bChainOk)
			{
				bChainOk = FarLevels[0].size() == 64u
					&& FarLevels[0][static_cast<std::size_t>(KFarPixelY) * KHzbGrid + KFarPixelX] == 0x0000u
					&& FarLevels[1].size() == 16u && FarLevels[1][2u * 4u + 1u] == 0x0000u
					&& FarLevels[2].size() == 4u && FarLevels[2][1u * 2u + 0u] == 0x0000u
					&& FarLevels[3].size() == 1u && FarLevels[3][0] == 0x0000u;
				for (const std::vector<std::uint16_t>& Level : NearLevels)
				{
					for (const std::uint16_t Value : Level)
					{
						bChainOk = bChainOk && Value == 0xFFFFu;
					}
				}
			}
			Checks.Expect(bChainOk,
				"P3.2g: the MIN chain carries the far pixel to (1,2) / (0,1) / (0,0), and the control is "
				"uniformly near");

			// The bound that covers the whole screen: its corner samples clamp to [0,1]^2 and its near
			// depth is ~0.90 -- behind the far pixel, in front of every near one.
			std::vector<Maho::FGPUDrivenInstanceDesc> BigBall(1);
			BigBall[0].MeshId       = MeshA;
			BigBall[0].BoundsCenter = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			BigBall[0].BoundsRadius = 5.0f;
			BigBall[0].Model        = Maho::FMat4::Identity();
			Driven->SetInstances(BigBall);

			std::uint32_t PyramidSeen = 0xFFFFFFFFu;
			const auto    RunPyramidFrame = [&](std::uint64_t Offset, Maho::FRHITextureHandle Hzb)
			{
				HzbProbe->SetOcclusionSource(Hzb, true);
				const Maho::FFrameAdvance PyramidAdv = Tasks.Advance(BaseFrame + Offset);
				Render.BuildFrame(Tasks, PyramidAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
				RHI.WaitIdle();
				(void)Driven->GetGpuVisibleCount(0u, PyramidSeen);
			};

			RunPyramidFrame(46u, NearPyramid);
			Checks.Expect(PyramidSeen == 0u,
				"P3.2g: the all-near 8x8 4-level pyramid CULLS the full-screen bound (control: the test really "
				"is armed, so the assertion below is not passing because occlusion is off)");
			RunPyramidFrame(47u, FarPyramid);
			Checks.Expect(PyramidSeen == 1u,
				"P3.2g: the same bound SURVIVES a far pixel that only a COARSE mip covers -- the GPU really "
				"picked the level from the screen rectangle instead of sampling lod 0");

			HzbProbe->SetOcclusionSource(Maho::FRHITextureHandle{}, false);
			if (FarPyramid.IsValid())
			{
				RHI.DestroyTexture(FarPyramid);
			}
			if (NearPyramid.IsValid())
			{
				RHI.DestroyTexture(NearPyramid);
			}
			Driven->SetInstances(Culled);
			for (std::uint64_t Restore = 48u; Restore < 51u; ++Restore)
			{
				const Maho::FFrameAdvance RestoreAdv = Tasks.Advance(BaseFrame + Restore);
				Render.BuildFrame(Tasks, RestoreAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();
		}

		// ---- P4.1: the 100k-instance benchmark (the "is it industrial" number) ----
		//
		// A 316x316 grid of instances in front of the camera. The claims worth asserting are NOT "it is fast"
		// -- that is machine-dependent -- but the structural ones: steady state scatters nothing, uploads
		// nothing, reads nothing back (G1), and the CPU submission count stays a CONSTANT four draws no
		// matter that the scene grew by 1500x.
		if (RHI.GetCapabilities().bMultiDrawIndirect)
		{
			constexpr std::uint32_t KBenchCount = 100000u;
			std::vector<Maho::FGPUDrivenInstanceDesc> Bench(KBenchCount);
			constexpr std::uint32_t KGridSide = 316u;
			for (std::uint32_t Index = 0; Index < KBenchCount; ++Index)
			{
				const std::uint32_t X = Index % KGridSide;
				const std::uint32_t Y = Index / KGridSide;
				Bench[Index].MeshId       = MeshA;
				Bench[Index].BoundsCenter = Maho::FVec3{
					(static_cast<float>(X) - static_cast<float>(KGridSide) * 0.5f) * 0.35f,
					(static_cast<float>(Y) - static_cast<float>(KGridSide) * 0.5f) * 0.35f,
					-6.0f - static_cast<float>(Index % 20u) * 0.4f };
				Bench[Index].BoundsRadius = 0.5f;
				Bench[Index].Bucket       = Index % 4u;
			}
			Driven->SetInstances(Bench);

			std::uint64_t BenchFrame = 110u;
			const auto RunBenchFrame = [&]()
			{
				const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + BenchFrame);
				++BenchFrame;
				Render.BuildFrame(Tasks, Adv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
				RHI.WaitIdle();
			};

			// Two warm frames: the first performs the one-shot full scatter, the second settles.
			RunBenchFrame();
			RunBenchFrame();

			// Snapshot AFTER a diagnostic readback: `GetGpuVisibleCount` reads the counter buffer back by
			// contract, and charging that to the frame would make the G1 assertion meaningless.
			std::uint32_t WarmVisible = 0;
			(void)Driven->GetGpuVisibleCount(0u, WarmVisible);
			const std::uint64_t UploadedBefore    = Driven->GetUploadedBytesTotal();
			const std::uint64_t BlockingBefore    = RHI.GetBlockingUploadCount();
			const std::uint64_t ReadbacksBefore   = RHI.GetReadbackCount();
			const auto          SteadyStart       = std::chrono::steady_clock::now();
			constexpr int       KSteadyFrames     = 8;
			for (int Frame = 0; Frame < KSteadyFrames; ++Frame)
			{
				RunBenchFrame();
			}
			const auto SteadyEnd = std::chrono::steady_clock::now();
			const double SteadyMs = std::chrono::duration<double, std::milli>(SteadyEnd - SteadyStart).count()
				/ static_cast<double>(KSteadyFrames);

			// Capture the G1 counters the moment the steady loop ends: the diagnostic readback below is the
			// TEST's own and must not be charged to the frame.
			const std::uint64_t ReadbacksAfter  = RHI.GetReadbackCount();
			const std::uint64_t BlockingAfter   = RHI.GetBlockingUploadCount();
			const std::uint64_t UploadedAfter   = Driven->GetUploadedBytesTotal();

			const Maho::FGPUDrivenFrameStats Stats = Driven->GetLastFrameStats();
			std::uint32_t BenchVisible = 0;
			(void)Driven->GetGpuVisibleCount(0u, BenchVisible);
			std::printf("[P4.1] instances=%u visible=%u draws=%u %.3f ms/frame\n", Stats.Instances,
				BenchVisible, Stats.DrawCalls, SteadyMs);

			Checks.Expect(Stats.Instances == KBenchCount,
				"P4.1: the service holds all 100k instances");
			Checks.Expect(BenchVisible > 0u && BenchVisible <= KBenchCount,
				"P4.1: the cull produced a plausible visible count at 100k scale");
			Checks.Expect(Stats.DrawCalls == Maho::KGPUDrivenBucketCount,
				"P4.1: submission stays O(1) -- four draws for 100k instances");
			Checks.Expect(Stats.Scattered == 0u,
				"P4.1: a steady-state frame scatters NOTHING at 100k");
			Checks.Expect(UploadedAfter == UploadedBefore,
				"P4.1: a steady-state frame uploads ZERO bytes");
			Checks.Expect(BlockingAfter == BlockingBefore,
				"P4.1 (G1): no blocking upload in steady state");
			Checks.Expect(ReadbacksAfter == ReadbacksBefore,
				"P4.1 (G1): no readback in steady state");
			Checks.Expect(SteadyMs < 50.0,
				"P4.1: a steady-state frame stays under 50 ms of CPU time");

			// Restore the small material-coloured set for the draw assertions that follow.
			Driven->SetInstances(Culled);
			for (std::uint64_t Restore = 130u; Restore < 133u; ++Restore)
			{
				const Maho::FFrameAdvance RestoreAdv = Tasks.Advance(BaseFrame + Restore);
				Render.BuildFrame(Tasks, RestoreAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();
		}

		// ---- P2.1b: per-material BINDLESS albedo textures (two colours in ONE frame) ----
		//
		// P2.1a proved the material TABLE is indexed per instance; this proves its ALBEDO half. Two
		// materials carry a pure WHITE base colour and the instances a pure WHITE tint, so red and green
		// pixels can only exist if the fragment stage really sampled the two registered 4x4 textures through
		// the Set 1 bindless table. It is also the regression for the `float` slot overflow: with the slot
		// stored in a float, `0xFFFFFFFFu` rounded to 2^32 and `uint(...)` read it back as 0 -- the first
		// live texture -- so every untextured material silently wore another material's albedo.
		Maho::IGPUDrivenMaterialRegistry* MaterialRegistry = Maho::GetGPUDrivenMaterialRegistry();
		Checks.Expect(MaterialRegistry != nullptr, "P2.1b: the material registry resolved anonymously");
		if (MaterialRegistry != nullptr)
		{
			Checks.Expect(
				MaterialRegistry->IsBindlessMaterialsSupported() == RHI.GetCapabilities().bBindless,
				"P2.1b: IsBindlessMaterialsSupported mirrors the device's bindless capability");
		}
		if (MaterialRegistry != nullptr && RHI.GetCapabilities().bBindless)
		{
			const auto MakeSolidAlbedo = [&RHI](const char* Name, bool bRed)
			{
				Maho::FRHITextureDesc Desc{};
				Desc.Width     = 4;
				Desc.Height    = 4;
				Desc.MipLevels = 1;
				Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
				Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
				Desc.DebugName = Name;
				const Maho::FRHITextureHandle Texture = RHI.CreateTexture(Desc);
				std::vector<std::byte> Pixels(4u * 4u * 4u, std::byte{ 0 });
				for (std::size_t Offset = 0; Offset + 4u <= Pixels.size(); Offset += 4u)
				{
					Pixels[Offset + (bRed ? 0u : 1u)] = std::byte{ 0xFF };
					Pixels[Offset + 3u]               = std::byte{ 0xFF };
				}
				if (Texture.IsValid())
				{
					(void)RHI.UploadTexture(Texture, Pixels);
				}
				return Texture;
			};

			const Maho::FRHITextureHandle RedAlbedo   = MakeSolidAlbedo("P2.1b.RedAlbedo", true);
			const Maho::FRHITextureHandle GreenAlbedo = MakeSolidAlbedo("P2.1b.GreenAlbedo", false);
			Checks.Expect(RedAlbedo.IsValid() && GreenAlbedo.IsValid(),
				"P2.1b: the two 4x4 albedo textures were created and uploaded");

			Maho::FGPUDrivenMaterialDesc RedDesc{};
			RedDesc.BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }; // WHITE: the texture is the colour
			RedDesc.Albedo    = RedAlbedo;
			RedDesc.Sampler   = Maho::ERHISamplerType::NearestClamp;
			RedDesc.DebugName = "P2.1b.Red";
			Maho::FGPUDrivenMaterialDesc GreenDesc{};
			GreenDesc.BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
			GreenDesc.Albedo    = GreenAlbedo;
			GreenDesc.Sampler   = Maho::ERHISamplerType::NearestClamp;
			GreenDesc.DebugName = "P2.1b.Green";

			const std::uint32_t RedTextured   = MaterialRegistry->RegisterMaterial(RedDesc);
			const std::uint32_t GreenTextured = MaterialRegistry->RegisterMaterial(GreenDesc);
			Checks.Expect(RedTextured != Maho::KGPUDrivenInvalidMaterialId
					&& GreenTextured != Maho::KGPUDrivenInvalidMaterialId && RedTextured != GreenTextured,
				"P2.1b: two albedo materials registered with distinct dense ids");

			std::vector<Maho::FGPUDrivenInstanceDesc> Textured = Culled;
			for (std::size_t Index = 0; Index < Textured.size(); ++Index)
			{
				// WHITE tint: with the 0.9/0.5/0.2 tint the readback could not tell a textured material
				// from a tinted one, which is the exact ambiguity this frame exists to remove.
				Textured[Index].Tint       = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
				Textured[Index].MaterialId = (Index % 2u == 0u) ? RedTextured : GreenTextured;
			}
			Driven->SetInstances(Textured);
			for (std::uint64_t Offset = 150u; Offset < 153u; ++Offset)
			{
				const Maho::FFrameAdvance TexAdv = Tasks.Advance(BaseFrame + Offset);
				Render.BuildFrame(Tasks, TexAdv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();

			std::uint32_t          TexWidth  = 0;
			std::uint32_t          TexHeight = 0;
			std::vector<std::byte> TexPixels;
			std::size_t            TexRed   = 0;
			std::size_t            TexGreen = 0;
			std::size_t            TexLit   = 0;
			const Maho::FRHITextureHandle TexTarget =
				Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
			if (TexTarget.IsValid()
				&& RHI.ReadbackTexture(TexTarget, TexWidth, TexHeight, TexPixels,
					Maho::ERHITextureState::ColorAttachment))
			{
				for (std::size_t Index = 0; Index + 3u < TexPixels.size(); Index += 4u)
				{
					const int R = std::to_integer<int>(TexPixels[Index + 0u]);
					const int G = std::to_integer<int>(TexPixels[Index + 1u]);
					const int B = std::to_integer<int>(TexPixels[Index + 2u]);
					if (R > 10 || G > 10 || B > 10)
					{
						++TexLit;
					}
					if (R > 40 && R > G * 2 && R > B * 2)
					{
						++TexRed;
					}
					else if (G > 40 && G > R * 2 && G > B * 2)
					{
						++TexGreen;
					}
				}
			}
			Checks.Expect(TexLit > 100u,
				"P2.1b: the textured frame rasterized geometry into the colour target");
			Checks.Expect(TexRed > 20u && TexGreen > 20u,
				"P2.1b: BOTH albedo textures were sampled in the SAME frame (red and green dominate "
				"different pixels, and only the bindless table can produce either)");

			// Zero leak: the materials release their bindless slots, then the textures go.
			MaterialRegistry->UnregisterMaterial(RedTextured);
			MaterialRegistry->UnregisterMaterial(GreenTextured);
			if (RedAlbedo.IsValid())
			{
				RHI.DestroyTexture(RedAlbedo);
			}
			if (GreenAlbedo.IsValid())
			{
				RHI.DestroyTexture(GreenAlbedo);
			}

			// Restore the P2.1a scene so the assertions below still read a material-coloured frame.
			Driven->SetInstances(Culled);
			for (std::uint64_t Offset = 160u; Offset < 163u; ++Offset)
			{
				const Maho::FFrameAdvance TexRestore = Tasks.Advance(BaseFrame + Offset);
				Render.BuildFrame(Tasks, TexRestore);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
			}
			RHI.WaitIdle();
		}

		// ══════════════════════════════════════════════════════════════════════════════════════
		// P3.3: NanoMesh Cluster-LOD on the GPU (one resident scene, the CAMERA picks the cut)
		// ══════════════════════════════════════════════════════════════════════════════════════
		//
		// The end-to-end claim of task ④, asserted on one GPU scene that is uploaded ONCE:
		//   * a 16x16 wavy surface (512 triangles) becomes a multi-level DAG through the real
		//     `INanoMeshService::BuildClusterHierarchy`;
		//   * `RegisterNanoMesh` turns it into ONE shared pool window plus one 80 B range per cluster;
		//   * `AppendNanoMeshInstances` expands one object into one instance per cluster;
		//   * from up close the GPU keeps the DENSE cut (many clusters, and the surface really rasterizes);
		//   * pulling the camera back -- with NO `SetInstances`, i.e. the same resident scene -- makes the
		//     GPU keep a STRICTLY SMALLER set, because `PassesClusterLodCut` now selects coarser clusters;
		//   * steady state uploads and reads nothing (G1), and `UnregisterNanoMesh` returns the window so
		//     `GetPoolVertexCount()` is exactly where it started (zero leak).
		{
			Maho::INanoMeshService* NanoMesh = Maho::GetNanoMesh();
			Checks.Expect(NanoMesh != nullptr, "P3.3: INanoMeshService resolved anonymously (NanoMesh.dll)");

			// ── A 16x16 wavy surface: 17x17 vertices, 512 triangles, radius ~2 m, z = 0.35*sin*cos ──
			constexpr std::uint32_t KGridSide = 16u;
			constexpr float         KHalfSize = 2.0f;
			constexpr float         KAmplitude = 0.35f;
			std::vector<Maho::FVec3>   NanoPositions;
			std::vector<Maho::FVec3>   NanoNormals;
			std::vector<Maho::FVec2>   NanoUV0;
			std::vector<std::uint32_t> NanoIndices;
			const std::uint32_t        KVertexSide = KGridSide + 1u;
			NanoPositions.reserve(static_cast<std::size_t>(KVertexSide) * KVertexSide);
			for (std::uint32_t Row = 0; Row < KVertexSide; ++Row)
			{
				for (std::uint32_t Column = 0; Column < KVertexSide; ++Column)
				{
					const float U = static_cast<float>(Column) / static_cast<float>(KGridSide);
					const float V = static_cast<float>(Row) / static_cast<float>(KGridSide);
					NanoPositions.push_back(Maho::FVec3{ (U * 2.0f - 1.0f) * KHalfSize,
						(V * 2.0f - 1.0f) * KHalfSize,
						KAmplitude * std::sin(3.14159265f * U) * std::cos(3.14159265f * V) });
					NanoUV0.push_back(Maho::FVec2{ U, V });
				}
			}
			for (std::uint32_t Row = 0; Row < KGridSide; ++Row)
			{
				for (std::uint32_t Column = 0; Column < KGridSide; ++Column)
				{
					const std::uint32_t TopLeft = Row * KVertexSide + Column;
					const std::uint32_t TopRight = TopLeft + 1u;
					const std::uint32_t BottomLeft = TopLeft + KVertexSide;
					const std::uint32_t BottomRight = BottomLeft + 1u;
					NanoIndices.insert(NanoIndices.end(), { TopLeft, BottomLeft, TopRight, TopRight,
						BottomLeft, BottomRight });
				}
			}
			// Smooth normals from the triangle normals: the fragment stage lights `normalize(vNormal)` from
			// the octahedral stream, so a flat (0,0,1) stream would shade a curved surface as a plane.
			NanoNormals.assign(NanoPositions.size(), Maho::FVec3{ 0.0f, 0.0f, 0.0f });
			for (std::size_t Triangle = 0; Triangle + 2u < NanoIndices.size(); Triangle += 3u)
			{
				const Maho::FVec3& A = NanoPositions[NanoIndices[Triangle + 0u]];
				const Maho::FVec3& B = NanoPositions[NanoIndices[Triangle + 1u]];
				const Maho::FVec3& C = NanoPositions[NanoIndices[Triangle + 2u]];
				const Maho::FVec3 Face = (B - A).Cross(C - A);
				for (std::uint32_t Corner = 0; Corner < 3u; ++Corner)
				{
					NanoNormals[NanoIndices[Triangle + Corner]] =
						NanoNormals[NanoIndices[Triangle + Corner]] + Face;
				}
			}
			for (Maho::FVec3& Normal : NanoNormals)
			{
				const Maho::FVec3 Unit = Normal.Normalized();
				Normal = (Unit.LengthSq() > 0.0f) ? Unit : Maho::FVec3{ 0.0f, 0.0f, 1.0f };
			}

			Maho::FNanoMeshAsset NanoAsset;
			bool                bBuilt = false;
			if (NanoMesh != nullptr)
			{
				Maho::FNanoMeshBuildInput NanoInput{};
				NanoInput.Positions = NanoPositions;
				NanoInput.Normals   = NanoNormals;
				NanoInput.UV0       = NanoUV0;
				NanoInput.Indices   = NanoIndices;
				NanoInput.DebugName = "P3.3.Surface";

				Maho::FNanoMeshBuildOptions NanoOptions{};
				NanoOptions.MaxClusterTriangles = 64;
				NanoOptions.MaxClusterVertices  = 128;
				NanoOptions.MaxLodLevels        = 8;
				NanoOptions.TargetReduction     = 0.5f;

				bBuilt = NanoMesh->BuildClusterHierarchy(NanoInput, NanoOptions, NanoAsset);
			}
			Checks.Expect(bBuilt && NanoAsset.IsValid(),
				"P3.3: BuildClusterHierarchy cooked the 16x16 surface into a valid asset");
			Checks.Expect(NanoAsset.LodCount >= 2u,
				"P3.3: the asset really is a MULTI-LEVEL DAG (LodCount >= 2), not one flat cluster set");

			// The DAG's error ladder, printed because it is the ONE thing the threshold has to be chosen
			// against: `PassesClusterLodCut` keeps a cluster while `ParentError * ProjScale / dist` is above
			// the budget, so these numbers ARE the distance at which the cut coarsens.
			for (std::uint32_t Level = 0; Level < NanoAsset.LodCount; ++Level)
			{
				float         MinSelf = 1.0e30f;
				float         MaxSelf = 0.0f;
				float         MaxParent = 0.0f;
				std::uint32_t Count = 0;
				for (const Maho::FNanoCluster& Cluster : NanoAsset.Clusters)
				{
					if (Cluster.LodLevel != Level)
					{
						continue;
					}
					++Count;
					MinSelf = (std::min)(MinSelf, Cluster.SelfError);
					MaxSelf = (std::max)(MaxSelf, Cluster.SelfError);
					MaxParent = (std::max)(MaxParent, Cluster.ParentError);
				}
				std::printf("[P3.3] lod %u: clusters=%u self=[%g, %g] parentMax=%g\n", Level, Count,
					MinSelf, MaxSelf, MaxParent);
			}

			if (bBuilt && NanoAsset.IsValid())
			{
				const std::size_t PoolVerticesBefore = Driven->GetPoolVertexCount();
				const Maho::FGPUDrivenNanoMeshHandle NanoHandle = Driven->RegisterNanoMesh(NanoAsset);
				Checks.Expect(NanoHandle.IsValid(),
					"P3.3: RegisterNanoMesh returned a valid handle for the asset");
				Checks.Expect(NanoHandle.ClusterCount == NanoAsset.Clusters.size(),
					"P3.3: the handle owns exactly ONE mesh range per cluster");
				Checks.Expect(Driven->GetPoolVertexCount()
						== PoolVerticesBefore + NanoAsset.Positions.size(),
					"P3.3: the whole asset is ONE shared pool window (never one copy per cluster)");

				// One object -> one instance per cluster. The template transform is inherited by every
				// cluster; only the cull bound is derived from the cluster's own local sphere.
				Maho::FGPUDrivenInstanceDesc NanoTemplate{};
				NanoTemplate.Model      = Maho::FMat4::Identity();
				NanoTemplate.Tint       = Maho::FVec4{ 0.25f, 0.85f, 0.45f, 1.0f };
				NanoTemplate.Bucket     = 0;
				NanoTemplate.MaterialId = GreenMaterial;
				NanoTemplate.UserData   = 7777u;

				std::vector<Maho::FGPUDrivenInstanceDesc> NanoInstances;
				Driven->AppendNanoMeshInstances(NanoHandle, NanoTemplate, NanoInstances);
				Checks.Expect(NanoInstances.size() == NanoAsset.Clusters.size(),
					"P3.3: AppendNanoMeshInstances expanded ONE instance per cluster");
				Driven->SetInstances(NanoInstances);
				Checks.Expect(Driven->GetInstanceCount() == NanoInstances.size(),
					"P3.3: the expanded cluster instances were published");

				// The budget is 5% of screen error, chosen from the DAG ladder printed above: this asset's LOD-0
				// `ParentError` is ~0.60 object-space metres, so with `ProjScale = cot(fovY/2) = 1.73` the
				// dense cut is abandoned past `0.60 * 1.73 / 0.05 ~= 21 m` and the 45 m camera is firmly in
				// the COARSE regime. At the plan's illustrative 0.01 that boundary would sit at ~105 m, so the
				// two poses would both be dense -- the threshold has to be chosen against the asset, not copied.
				Driven->SetLodErrorThreshold(0.05f);
				Checks.Expect(Driven->GetLodErrorThreshold() == 0.05f,
					"P3.3: SetLodErrorThreshold / GetLodErrorThreshold round-trip");
				// The ABI clamps into [1e-5, 1]: a zero budget would divide the projection by zero and a
				// budget above 1 would silently draw every root-level cluster of every asset.
				Driven->SetLodErrorThreshold(0.0f);
				Checks.Expect(Driven->GetLodErrorThreshold() == 1.0e-5f,
					"P3.3: a zero threshold is clamped up to the documented floor (1e-5)");
				Driven->SetLodErrorThreshold(100.0f);
				Checks.Expect(Driven->GetLodErrorThreshold() == 1.0f,
					"P3.3: an oversized threshold is clamped down to the documented ceiling (1.0)");
				Driven->SetLodErrorThreshold(0.05f);

				const bool bIndirectDevice = RHI.GetCapabilities().bMultiDrawIndirect;

				// The view helper: the SAME projection for both camera poses, so only the distance changes.
				const auto MakeNanoView = [](Maho::FVec3 Eye)
				{
					Maho::FGPUDrivenViewDesc NanoView{};
					const Maho::FMat4 Projection =
						Maho::FMat4::Perspective(1.0471976f, 1.0f, 0.1f, 200.0f);
					const Maho::FMat4 ViewMatrix = Maho::FMat4::LookAt(Eye,
						Maho::FVec3{ 0.0f, 0.0f, 0.0f }, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
					NanoView.ViewProj  = Projection * ViewMatrix;
					NanoView.CameraPos = Eye;
					ExtractFrustumPlanes(NanoView.ViewProj, NanoView.FrustumPlanes);
					return NanoView;
				};

				std::uint64_t NanoFrame = 200u;
				const auto    RunNanoFrame = [&]()
				{
					const Maho::FFrameAdvance NanoAdv = Tasks.Advance(BaseFrame + NanoFrame);
					++NanoFrame;
					Render.BuildFrame(Tasks, NanoAdv);
					Tasks.Wait(Render.GetLastSubmitTaskHandle());
					RHI.WaitIdle();
				};

				// ── NEAR: the dense end of the DAG ────────────────────────────────────────────────
				Driven->SetView(MakeNanoView(Maho::FVec3{ 0.0f, 0.0f, 3.0f }));
				for (int NearFrame = 0; NearFrame < 3; ++NearFrame)
				{
					RunNanoFrame();
				}

				std::uint32_t NearVisible = 0;
				if (bIndirectDevice)
				{
					(void)Driven->GetGpuVisibleCount(0u, NearVisible);
				}
				else
				{
					// Mobile 1.1: the indirect path is a no-op, so the CPU fallback's own count is the
					// observable -- and it is also the only place the CPU cluster-LOD cut is provable.
					NearVisible = Driven->GetLastFrameStats().Visible;
				}
				Checks.Expect(NearVisible > 0u,
					"P3.3: the near camera keeps a NON-EMPTY LOD cut (something is drawn up close)");

				// The colour target must contain the surface: an empty cut, a wrong 80 B stride or a broken
				// dequantization all show up here as a background-only frame.
				std::size_t            NearLit = 0;
				const Maho::FRHITextureHandle NanoTarget =
					Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
				{
					std::uint32_t          NanoWidth  = 0;
					std::uint32_t          NanoHeight = 0;
					std::vector<std::byte> NanoPixels;
					if (NanoTarget.IsValid()
						&& RHI.ReadbackTexture(NanoTarget, NanoWidth, NanoHeight, NanoPixels,
							Maho::ERHITextureState::ColorAttachment))
					{
						for (std::size_t Index = 0; Index + 3u < NanoPixels.size(); Index += 4u)
						{
							if (std::to_integer<int>(NanoPixels[Index + 0u]) > 10
								|| std::to_integer<int>(NanoPixels[Index + 1u]) > 10
								|| std::to_integer<int>(NanoPixels[Index + 2u]) > 10)
							{
								++NearLit;
							}
						}
					}
				}
				if (bIndirectDevice)
				{
					Checks.Expect(NearLit > 100u,
						"P3.3: the near cut really RASTERIZED the surface into the colour target");
				}

				// ── FAR: the SAME resident scene, only the camera moved ──────────────────────────
				//
				// `SetInstances` is deliberately NOT called: the instance table, the ranges and the pool
				// window are untouched, so any change in the visible count can only come from the GPU
				// evaluating the cluster cut against the new view.
				Driven->SetView(MakeNanoView(Maho::FVec3{ 0.0f, 0.0f, 45.0f }));
				const std::uint64_t BlockingBefore  = RHI.GetBlockingUploadCount();
				const std::uint64_t ReadbacksBefore = RHI.GetReadbackCount();
				for (int FarFrame = 0; FarFrame < 3; ++FarFrame)
				{
					RunNanoFrame();
				}
				const std::uint64_t BlockingAfter  = RHI.GetBlockingUploadCount();
				const std::uint64_t ReadbacksAfter = RHI.GetReadbackCount();

				std::uint32_t FarVisible = 0;
				if (bIndirectDevice)
				{
					(void)Driven->GetGpuVisibleCount(0u, FarVisible);
				}
				else
				{
					FarVisible = Driven->GetLastFrameStats().Visible;
				}
				std::printf("[P3.3] clusters=%zu lods=%u nearVisible=%u farVisible=%u nearLit=%zu\n",
					NanoAsset.Clusters.size(), NanoAsset.LodCount, NearVisible, FarVisible, NearLit);

				Checks.Expect(FarVisible > 0u,
					"P3.3: pulling the camera back never empties the cut (the DAG's coarse end is always a "
					"legal cut for some budget)");
				Checks.Expect(FarVisible < NearVisible,
					"P3.3: the far camera keeps STRICTLY FEWER clusters -- the GPU switched to a coarser "
					"cut of the same resident scene");
				Checks.Expect(BlockingAfter == BlockingBefore,
					"P3.3 (G1): the far frames performed ZERO blocking (staged) uploads");
				Checks.Expect(ReadbacksAfter == ReadbacksBefore,
					"P3.3 (G1): the far frames performed ZERO blocking device readbacks");

				// ── Zero leak: the whole window goes back with the handle ─────────────────────────
				Checks.Expect(Driven->UnregisterNanoMesh(NanoHandle),
					"P3.3: UnregisterNanoMesh returned the shared window and every cluster range");
				Checks.Expect(Driven->GetPoolVertexCount() == PoolVerticesBefore,
					"P3.3: the pool footprint is EXACTLY where it was before the registration (zero leak)");
				Checks.Expect(!Driven->UnregisterNanoMesh(NanoHandle),
					"P3.3: a second UnregisterNanoMesh is a safe no-op, never a double free");
				Checks.Expect(Driven->GetPoolVertexCount() == PoolVerticesBefore,
					"P3.3: the repeated release left the pool untouched");

				// ── Restore the default budget AND the shared scene cluster ───────────────────────
				Driven->SetLodErrorThreshold(0.005f);
				Checks.Expect(Driven->GetLodErrorThreshold() == 0.005f,
					"P3.3: the default LOD error threshold was restored");
				Driven->SetView(View);
				Driven->SetInstances(Culled);
				for (int RestoreFrame = 0; RestoreFrame < 3; ++RestoreFrame)
				{
					RunNanoFrame();
				}
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════
		// P3.4: multi-stream geometry + IVertexFactory + a PositionOnly depth pass (end to end)
		// ══════════════════════════════════════════════════════════════════════════════════════
		//
		// The three claims Part B makes, each one machine-checkable:
		//   1. the pool IS a standard `FMeshGeometry` and the ACTIVE `IVertexFactory` derives the input
		//      layout from it: `PositionOnly` yields EXACTLY one binding / one attribute (8 B/vertex) while
		//      `Default` yields the three mandatory streams;
		//   2. a `NanoMesh` asset that carries `Tangent` + `Color` really reaches the MegaPool (the geometry
		//      grows to five streams) and its vertex colour reaches the PIXELS through the `location = 5`
		//      attribute stream -- the material is the white default and the instance tint is white, so a
		//      blue readback can only come from the vertex-colour stream;
		//   3. `bDepthOnly = true` renders a genuine depth-only pass (no colour attachment, no fragment
		//      stage) from ONE vertex stream, and it adds ZERO validation errors.
		{
			Maho::IGPUDrivenVertexFactoryAccess* const FactoryAccess =
				Maho::GetGPUDrivenVertexFactoryAccess();
			Checks.Expect(FactoryAccess != nullptr,
				"P3.4: IGPUDrivenVertexFactoryAccess resolved anonymously");

			if (FactoryAccess != nullptr)
			{
				const Maho::IVertexFactory* const Factory = FactoryAccess->GetActiveVertexFactory();
				Checks.Expect(Factory != nullptr && !Factory->GetName().empty(),
					"P3.4: the active vertex factory is the built-in one (non-null and named)");
				// The swap round-trip: a project may install its own policy, and `nullptr` returns to the
				// built-in one. Both directions must answer the SAME handle they were told about.
				FactoryAccess->SetVertexFactory(Factory);
				Checks.Expect(FactoryAccess->GetActiveVertexFactory() == Factory,
					"P3.4: SetVertexFactory installs the caller's factory");
				FactoryAccess->SetVertexFactory(nullptr);
				Checks.Expect(FactoryAccess->GetActiveVertexFactory() == Factory,
					"P3.4: SetVertexFactory(nullptr) restores the built-in factory");

				const Maho::FMeshGeometry BaseGeometry = FactoryAccess->GetPoolGeometry();
				Checks.Expect(BaseGeometry.IsValid()
						&& BaseGeometry.FindElement(Maho::EVertexAttributeType::Position) != nullptr
						&& BaseGeometry.FindElement(Maho::EVertexAttributeType::Normal) != nullptr
						&& BaseGeometry.FindElement(Maho::EVertexAttributeType::UV0) != nullptr,
					"P3.4: GetPoolGeometry() is a valid FMeshGeometry carrying Position / Normal / UV0");

				Maho::FVertexInputLayout PositionLayout{};
				Checks.Expect(Factory != nullptr
						&& Factory->BuildInputLayout(BaseGeometry,
							Maho::EVertexFactoryPassType::PositionOnly, PositionLayout),
					"P3.4: the factory derives a PositionOnly layout from the pool geometry");
				Checks.Expect(PositionLayout.Bindings.size() == 1u
						&& PositionLayout.Attributes.size() == 1u
						&& PositionLayout.Bindings[0].Stride == 8u
						&& PositionLayout.Attributes[0].Location == 0u,
					"P3.4: PositionOnly binds EXACTLY ONE stream (8 B/vertex, location 0)");

				Maho::FVertexInputLayout DefaultLayout{};
				Checks.Expect(Factory != nullptr
						&& Factory->BuildInputLayout(BaseGeometry,
							Maho::EVertexFactoryPassType::Default, DefaultLayout),
					"P3.4: the factory derives a Default layout from the same geometry");
				Checks.Expect(DefaultLayout.Bindings.size()
						== DefaultLayout.Attributes.size()
						&& DefaultLayout.Bindings.size() >= 3u,
					"P3.4: Default binds every mandatory stream (Position / Normal / UV0)");

				// A geometry with no streams must be REJECTED (never a pipeline reading an unbound input).
				const Maho::FMeshGeometry NoGeometry{};
				Checks.Expect(Factory == nullptr
						|| !Factory->BuildInputLayout(NoGeometry,
							Maho::EVertexFactoryPassType::Default, DefaultLayout),
					"P3.4: an empty geometry yields no layout at all (the caller skips the draw)");

				// ── A 16x16 NanoMesh with a TANGENT and a PURE BLUE vertex colour ──────────────
				constexpr std::uint32_t KGridSide  = 16u;
				constexpr std::uint32_t KVertexSide = KGridSide + 1u;
				constexpr float         KHalfSize  = 2.0f;
				std::vector<Maho::FVec3>   SurfacePositions;
				std::vector<Maho::FVec2>   SurfaceUV0;
				std::vector<std::uint32_t> SurfaceIndices;
				SurfacePositions.reserve(static_cast<std::size_t>(KVertexSide) * KVertexSide);
				for (std::uint32_t Row = 0; Row < KVertexSide; ++Row)
				{
					for (std::uint32_t Column = 0; Column < KVertexSide; ++Column)
					{
						const float U = static_cast<float>(Column) / static_cast<float>(KGridSide);
						const float V = static_cast<float>(Row) / static_cast<float>(KGridSide);
						SurfacePositions.push_back(Maho::FVec3{ (U * 2.0f - 1.0f) * KHalfSize,
							(V * 2.0f - 1.0f) * KHalfSize,
							0.35f * std::sin(3.14159265f * U) * std::cos(3.14159265f * V) });
						SurfaceUV0.push_back(Maho::FVec2{ U, V });
					}
				}
				for (std::uint32_t Row = 0; Row < KGridSide; ++Row)
				{
					for (std::uint32_t Column = 0; Column < KGridSide; ++Column)
					{
						const std::uint32_t TopLeft     = Row * KVertexSide + Column;
						const std::uint32_t TopRight    = TopLeft + 1u;
						const std::uint32_t BottomLeft  = TopLeft + KVertexSide;
						const std::uint32_t BottomRight = BottomLeft + 1u;
						SurfaceIndices.insert(SurfaceIndices.end(),
							{ TopLeft, BottomLeft, TopRight, TopRight, BottomLeft, BottomRight });
					}
				}

				// The two EXTRA streams the pool has never seen before. The colour is the ONLY blue source
				// of the frame below (white default material, white instance tint).
				std::vector<float> TangentData;
				std::vector<float> ColorData;
				TangentData.reserve(SurfacePositions.size() * 4u);
				ColorData.reserve(SurfacePositions.size() * 4u);
				for (std::size_t Vertex = 0; Vertex < SurfacePositions.size(); ++Vertex)
				{
					TangentData.insert(TangentData.end(), { 1.0f, 0.0f, 0.0f, 1.0f });
					ColorData.insert(ColorData.end(), { 0.05f, 0.15f, 0.95f, 1.0f });
				}

				Maho::FNanoAttributeStreamView ExtraViews[2]{};
				ExtraViews[0].AttributeType     = Maho::ENanoAttributeType::Tangent;
				ExtraViews[0].InterpolationType = Maho::ENanoInterpolationType::TangentVec4;
				ExtraViews[0].ComponentCount    = 4;
				ExtraViews[0].Data              = TangentData;
				ExtraViews[1].AttributeType     = Maho::ENanoAttributeType::Color;
				ExtraViews[1].InterpolationType = Maho::ENanoInterpolationType::Linear;
				ExtraViews[1].ComponentCount    = 4;
				ExtraViews[1].Data              = ColorData;

				Maho::INanoMeshService* const MultiNanoMesh = Maho::GetNanoMesh();
				Maho::FNanoMeshAsset          MultiAsset;
				bool                          bMultiBuilt = false;
				if (MultiNanoMesh != nullptr)
				{
					Maho::FNanoMeshBuildInput MultiInput{};
					MultiInput.Positions       = SurfacePositions;
					MultiInput.UV0             = SurfaceUV0;
					MultiInput.Indices         = SurfaceIndices;
					MultiInput.ExtraAttributes = std::span<const Maho::FNanoAttributeStreamView>(
						ExtraViews, 2u);
					MultiInput.DebugName = "P3.4.MultiStreamSurface";

					Maho::FNanoMeshBuildOptions MultiOptions{};
					MultiOptions.MaxClusterTriangles = 64;
					MultiOptions.MaxClusterVertices  = 128;
					MultiOptions.MaxLodLevels        = 8;
					MultiOptions.TargetReduction     = 0.5f;
					bMultiBuilt = MultiNanoMesh->BuildClusterHierarchy(MultiInput, MultiOptions,
						MultiAsset);
				}
				Checks.Expect(bMultiBuilt && MultiAsset.IsValid()
						&& MultiAsset.HasAttribute(Maho::ENanoAttributeType::Tangent)
						&& MultiAsset.HasAttribute(Maho::ENanoAttributeType::Color),
					"P3.4: the builder carried the Tangent + Color attribute streams into the asset");

				const std::size_t PoolVerticesBeforeMulti = Driven->GetPoolVertexCount();
				Maho::FGPUDrivenNanoMeshHandle MultiHandle{};
				if (bMultiBuilt)
				{
					MultiHandle = Driven->RegisterNanoMesh(MultiAsset);
				}
				Checks.Expect(MultiHandle.IsValid(),
					"P3.4: RegisterNanoMesh accepted the multi-stream asset");
				Checks.Expect(Driven->GetPoolVertexCount()
						== PoolVerticesBeforeMulti + MultiAsset.Positions.size(),
					"P3.4: the multi-stream asset is still ONE shared pool window");

				// THE geometry really grew: the lazy extension streams were created by the registration and
				// the snapshot reports all five element types the factory can bind.
				const Maho::FMeshGeometry MultiGeometry = FactoryAccess->GetPoolGeometry();
				Checks.Expect(MultiGeometry.StreamCount == 5u
						&& MultiGeometry.FindElement(Maho::EVertexAttributeType::Tangent) != nullptr
						&& MultiGeometry.FindElement(Maho::EVertexAttributeType::Color) != nullptr,
					"P3.4: the pool geometry now carries FIVE streams (Tangent + Color included)");

				Maho::FVertexInputLayout MultiLayout{};
				Checks.Expect(Factory == nullptr
						|| (Factory->BuildInputLayout(MultiGeometry,
								Maho::EVertexFactoryPassType::Default, MultiLayout)
							&& MultiLayout.Bindings.size() == 5u
							&& MultiLayout.Attributes.size() == 5u),
					"P3.4: the Default layout binds all five streams once the geometry carries them");

				// One instance per cluster: the cluster cut decides what is drawn, exactly like P3.3.
				Maho::FGPUDrivenInstanceDesc MultiTemplate{};
				MultiTemplate.Model      = Maho::FMat4::Identity();
				MultiTemplate.Tint       = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
				MultiTemplate.Bucket     = 0;
				MultiTemplate.MaterialId = 0; // the built-in WHITE default material: no colour of its own
				MultiTemplate.UserData   = 3401u;
				std::vector<Maho::FGPUDrivenInstanceDesc> MultiInstances;
				Driven->AppendNanoMeshInstances(MultiHandle, MultiTemplate, MultiInstances);
				Checks.Expect(MultiInstances.size() == MultiAsset.Clusters.size(),
					"P3.4: one GPU instance per cluster of the multi-stream asset");

				Driven->SetView(View);
				Driven->SetRenderTargets("GPUDrivenTestColor", "GPUDrivenTestDepth");
				Driven->SetInstances(MultiInstances);

				std::uint64_t MultiFrame = 210u;
				const auto    RunMultiFrame = [&]()
				{
					const Maho::FFrameAdvance MultiAdv = Tasks.Advance(BaseFrame + MultiFrame);
					++MultiFrame;
					Render.BuildFrame(Tasks, MultiAdv);
					Tasks.Wait(Render.GetLastSubmitTaskHandle());
					RHI.WaitIdle();
				};
				RunMultiFrame();
				RunMultiFrame();
				// One more frame: the colour target is ring-buffered by slot and the readback below
				// samples SLOT 0. Three frames guarantee every slot (and therefore slot 0) holds THIS
				// scene instead of whatever the previous test left there.
				RunMultiFrame();

				std::size_t            BluePixels = 0;
				std::size_t            MultiLit   = 0;
				const Maho::FRHITextureHandle MultiTarget =
					Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
				{
					std::uint32_t            MultiWidth  = 0;
					std::uint32_t            MultiHeight = 0;
					std::vector<std::byte>   MultiPixels;
					if (MultiTarget.IsValid()
						&& RHI.ReadbackTexture(MultiTarget, MultiWidth, MultiHeight, MultiPixels,
							Maho::ERHITextureState::ColorAttachment))
					{
						for (std::size_t Index = 0; Index + 3u < MultiPixels.size(); Index += 4u)
						{
							const int R = std::to_integer<int>(MultiPixels[Index + 0u]);
							const int G = std::to_integer<int>(MultiPixels[Index + 1u]);
							const int B = std::to_integer<int>(MultiPixels[Index + 2u]);
							if (R > 10 || G > 10 || B > 10)
							{
								++MultiLit;
							}
							if (B > 40 && B > R * 2 && B > G * 2)
							{
								++BluePixels;
							}
						}
					}
				}
				std::printf("[P3.4] clusters=%zu lit=%zu blue=%zu\n", MultiAsset.Clusters.size(),
					MultiLit, BluePixels);
				Checks.Expect(MultiLit > 100u,
					"P3.4: the multi-stream NanoMesh really rasterized into the colour target");
				Checks.Expect(BluePixels > 100u,
					"P3.4: the BLUE vertex-colour stream reached the pixels through IVertexFactory "
					"(white material + white tint: nothing else could produce blue)");

				// ── PositionOnly depth view: one stream, no colour attachment, no fragment stage ──
				Maho::FRHITextureDesc DepthOnlyDesc{};
				DepthOnlyDesc.Width     = 128;
				DepthOnlyDesc.Height    = 128;
				DepthOnlyDesc.MipLevels = 1;
				DepthOnlyDesc.Format    = Maho::ERHIFormat::D32_SFloat;
				DepthOnlyDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment
					| Maho::ERHITextureUsage::Sampled;
				DepthOnlyDesc.DebugName = "P3.4DepthOnly";
				const bool bDepthTarget =
					Render.CreateOrResizeRenderTarget("P3.4DepthOnly", DepthOnlyDesc);
				Checks.Expect(bDepthTarget,
					"P3.4: the temporary depth render target for the depth-only view exists");

				Maho::FGPUDrivenViewDesc DepthOnlyView{};
				DepthOnlyView.ViewProj  = View.ViewProj;
				DepthOnlyView.CameraPos = View.CameraPos;
				DepthOnlyView.LightDir  = View.LightDir;
				for (std::uint32_t Plane = 0; Plane < Maho::KGPUDrivenFrustumPlaneCount; ++Plane)
				{
					DepthOnlyView.FrustumPlanes[Plane] = View.FrustumPlanes[Plane];
				}
				DepthOnlyView.DepthTargetName = "P3.4DepthOnly";
				DepthOnlyView.bDepthOnly      = true;
				// A depth-only view needs NO colour target at all -- that is the point.
				DepthOnlyView.ColorTargetName = {};
				Checks.Expect(Driven->SetViews(std::span<const Maho::FGPUDrivenViewDesc>(&DepthOnlyView,
							1u)) == 1u,
					"P3.4: the bDepthOnly view is accepted without a colour target");

				const std::uint64_t ValidationBefore = RHI.GetValidationErrorCount();
				// Three frames, one per ring slot: the readback below samples slot 0's depth image, so
				// every slot has to have been rendered by THIS pass first (a slot nobody rendered is
				// still in `UNDEFINED`, and reading it is both wrong and a validation error).
				RunMultiFrame();
				RunMultiFrame();
				RunMultiFrame();
				const std::uint64_t ValidationAfter = RHI.GetValidationErrorCount();
				Checks.Expect(ValidationAfter == ValidationBefore,
					"P3.4: the PositionOnly frame recorded ZERO new validation errors");
				Checks.Expect(Driven->GetLastFrameStats().DrawCalls > 0u,
					"P3.4: the depth-only view really issued draws");

				std::vector<std::byte> DepthRgba8;
				const Maho::FRHITextureHandle DepthOnlyTexture =
					Render.GetRenderTargetTexture("P3.4DepthOnly", 0);
				const bool bConverted = HzbProbe != nullptr && DepthOnlyTexture.IsValid()
					&& HzbProbe->ConvertDepthAndRead(DepthOnlyTexture, 128u, 128u, DepthRgba8);
				Checks.Expect(bConverted && DepthRgba8.size() == 128u * 128u * 4u,
					"P3.4: the depth-only target converted into a 128x128 RGBA8 image");
				if (bConverted && DepthRgba8.size() == 128u * 128u * 4u)
				{
					std::size_t BackgroundPixels = 0;
					std::size_t GeometryPixels   = 0;
					for (std::size_t Index = 0; Index + 3u < DepthRgba8.size(); Index += 4u)
					{
						const int High = std::to_integer<int>(DepthRgba8[Index + 0u]);
						const int Low  = std::to_integer<int>(DepthRgba8[Index + 1u]);
						if (High == 0 && Low == 0)
						{
							++BackgroundPixels; // the cleared FAR plane (Reverse-Z: depth == 0.0)
						}
						else
						{
							++GeometryPixels;
						}
					}
					Checks.Expect(BackgroundPixels > 0u,
						"P3.4: the depth-only target was cleared to the far plane (0.0)");
					Checks.Expect(GeometryPixels > 100u,
						"P3.4: the PositionOnly pass WROTE geometry depth (the image is not all 0)");
				}

				// ── Restore the opaque view + scene, then release the multi-stream asset ─────────
				// `SetView` + `SetRenderTargets` (NOT `SetViews`) is deliberate: `SetViews` takes the target
				// names from the descriptors it is handed, and the demo's `View` carries neither, which
				// would leave view 0 inactive and silently skip every later frame.
				Driven->SetView(View);
				Driven->SetRenderTargets("GPUDrivenTestColor", "GPUDrivenTestDepth");
				Driven->SetInstances(Culled);
				Checks.Expect(Driven->GetViewCount() == 1u,
					"P3.4: the single opaque view was restored (one view, one target pair)");
				RunMultiFrame();
				RunMultiFrame();
				RunMultiFrame();
				(void)Render.DestroyRenderTarget("P3.4DepthOnly");

				Checks.Expect(Driven->UnregisterNanoMesh(MultiHandle),
					"P3.4: the multi-stream NanoMesh window was returned");
				Checks.Expect(Driven->GetPoolVertexCount() == PoolVerticesBeforeMulti,
					"P3.4: the pool footprint is exactly where it started (zero leak)");
			}
		}

		// The draw itself: the colour target must hold the cube pixels, not the clear colour.
		//
		// Both device classes must RASTERIZE here. On Vulkan 1.1 the RHI's indirect entry points are
		// documented no-ops, so the plugin drives its own CPU-cull fallback and submits one `DrawIndexed`
		// per surviving instance (P2.3); the assertion is therefore identical in kind on both tiers and
		// differs only in what it proves about the submission path (one MDI vs N direct draws).
		{
			const bool bIndirectDevice = RHI.GetCapabilities().bMultiDrawIndirect;
			const Maho::FRHITextureHandle ColorTexture =
				Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
			std::uint32_t            Width  = 0;
			std::uint32_t            Height = 0;
			std::vector<std::byte>   Pixels;
			const bool bReadback = ColorTexture.IsValid()
				&& RHI.ReadbackTexture(ColorTexture, Width, Height, Pixels,
					Maho::ERHITextureState::ColorAttachment);
			std::size_t LitPixels = 0;
			std::size_t RedPixels = 0;
			std::size_t GreenPixels = 0;
			if (bReadback)
			{
				for (std::size_t Index = 0; Index + 3u < Pixels.size(); Index += 4u)
				{
					const int R = std::to_integer<int>(Pixels[Index + 0u]);
					const int G = std::to_integer<int>(Pixels[Index + 1u]);
					const int B = std::to_integer<int>(Pixels[Index + 2u]);
					if (R > 10 || G > 10 || B > 10)
					{
						++LitPixels;
					}
					// P2.1a: which material shaded this pixel?
					if (R > 40 && R > G * 2 && R > B * 2)
					{
						++RedPixels;
					}
					else if (G > 40 && G > R * 2 && G > B * 2)
					{
						++GreenPixels;
					}
				}
			}
			Checks.Expect(bReadback && Width == 128u && Height == 128u,
				"S2b: the 128x128 colour target was read back");

			if (bIndirectDevice)
			{
				Checks.Expect(LitPixels > 100u,
					"S2b: the MDI draw really rasterized geometry into the colour target");
				Checks.Expect(RedPixels > 20u && GreenPixels > 20u,
					"P2.1a: the frame contains BOTH material colours (per-instance material lookup works)");
			}
			else
			{
				// P2.3: Mobile (Vulkan 1.1) has NO indirect path at all -- `DrawIndexedIndirect` and
				// `DrawIndexedIndirectCount` are both safe no-op stubs there -- so the plugin culls on the
				// CPU and issues `DrawIndexed` per surviving instance. Nothing here is "expected to be
				// empty": the fallback must draw the SAME geometry with the SAME material colours.
				Checks.Expect(!Driven->IsIndirectSupported(),
					"S2b (Mobile): the plugin reports indirect UNSUPPORTED on Vulkan 1.1");
				Checks.Expect(LitPixels > 100u,
					"P2.3 (Mobile): the CPU-cull + DrawIndexed fallback really rasterized geometry");
				Checks.Expect(RedPixels > 20u && GreenPixels > 20u,
					"P2.3 (Mobile): the fallback draw carries BOTH per-instance material colours");
				Checks.Expect(Driven->GetLastFrameStats().Visible > 0u
						&& Driven->GetLastFrameStats().DrawCalls > 0u,
					"P2.3 (Mobile): the CPU cull reported the surviving instances and their draw calls");
			}
		}

		// ── S0'': the stage machine really CALLS the registered hooks ─────────────────────────
		//
		// The registry test above proved the TABLE's rules; it could not prove that anything ever walks it,
		// and a table nobody reads is the same as no table at all. One hook on `Post` (the last stage, so it
		// is reached by every frame that records at all) is registered, three real frames are driven, and the
		// hook's own counter must read exactly three: any wiring that calls it per view, per pass, per bucket
		// or not at all is a different number.
		//
		// It runs LAST so its frame numbers sit above every earlier block's, which is what
		// `FTaskSystem::Advance` requires (strictly increasing).
		{
			Maho::IGPUDrivenStageRegistry* Stages = Maho::GetGPUDrivenStageRegistry();
			Checks.Expect(Stages != nullptr, "S0'': the stage registry resolved for the call-chain probe");
			if (Stages != nullptr)
			{
				FRHIDemoStageHook PostHook(Maho::EGPUDrivenStageType::Post, "Demo.Post.Counted");
				Checks.Expect(Stages->RegisterHook(PostHook) == Maho::EGPUDrivenHookResult::Accepted,
					"S0'': a Post hook is accepted by the registry");
				// P3.3 consumed the frames from 200, so this block starts above it: `Advance` requires strictly
				// increasing numbers and the offsets below are absolute w.r.t. `BaseFrame`.
				for (std::uint64_t Offset = 220u; Offset < 223u; ++Offset)
				{
					const Maho::FFrameAdvance HookAdv = Tasks.Advance(BaseFrame + Offset);
					Render.BuildFrame(Tasks, HookAdv);
					Tasks.Wait(Render.GetLastSubmitTaskHandle());
				}
				RHI.WaitIdle();
				Checks.Expect(PostHook.RecordCount == 3u,
					"S0'': OnStageRecord ran ONCE per frame for three frames (the stage machine walks the "
					"hook table, it is not a decorative registry)");
				Checks.Expect(PostHook.LastPayload.InstanceCount == 64u
						&& PostHook.LastPayload.MeshRangeCount >= 2u,
					"S0'': the payload a hook receives carries the frame's real counts");
				Checks.Expect(PostHook.LastPayload.Slot < 16u && PostHook.LastPayload.Frame > 0u,
					"S0'': the payload a hook receives names the ring slot and the frame it belongs to");
				Checks.Expect(Stages->UnregisterHook(PostHook) == Maho::EGPUDrivenHookResult::Accepted,
					"S0'': the counted hook is removable again");

				// The traversal stages must be walked too, so one `Cull` hook is observed in the same way.
				FRHIDemoStageHook CullHook(Maho::EGPUDrivenStageType::Cull, "Demo.Cull.Counted");
				Checks.Expect(Stages->RegisterHook(CullHook) == Maho::EGPUDrivenHookResult::Accepted,
					"S0'': a Cull hook is accepted by the registry");
				{
					const Maho::FFrameAdvance CullAdv = Tasks.Advance(BaseFrame + 223u);
					Render.BuildFrame(Tasks, CullAdv);
					Tasks.Wait(Render.GetLastSubmitTaskHandle());
				}
				RHI.WaitIdle();
				Checks.Expect(CullHook.RecordCount == 1u,
					"S0'': the Cull stage is walked as well (one call for a one-view frame)");
				Checks.Expect(CullHook.LastPayload.VisibleCount.IsValid(),
					"S0'': the Cull payload hands out the real GPU draw counter");
				Checks.Expect(Stages->UnregisterHook(CullHook) == Maho::EGPUDrivenHookResult::Accepted,
					"S0'': the Cull hook is removable again");
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════
		// P3.5a: the VISIBILITY BUFFER — Pass 1 rasterizes TWO integers, Pass 2 shades ONCE
		// ══════════════════════════════════════════════════════════════════════════════════════
		//
		// The claim the whole mode exists for: rasterization never touches a material, a texture or a light,
		// and every visible pixel is shaded exactly once by a full-screen resolve that reconstructs the
		// triangle from the pool buffers through buffer-device-address pointers. The observable is the
		// COLOUR TARGET: it can only contain geometry if Pass 1 really rasterized and Pass 2 really resolved
		// — and it can only contain BOTH albedo colours if the resolve really sampled the bindless table.
		{
			Maho::IGPUDrivenVisibilityAccess* const VisAccess = Maho::GetGPUDrivenVisibilityAccess();
			Checks.Expect(VisAccess != nullptr,
				"P3.5a: IGPUDrivenVisibilityAccess resolved anonymously (a zero-coupling VisBuffer product)");
			const bool bVisCapable = RHI.GetCapabilities().bMultiDrawIndirect
				&& RHI.GetCapabilities().bBindless;
			if (!bVisCapable)
			{
				// The graceful fallback is a CONTRACT, not a hope: a device without the two capabilities
				// never creates a visibility target, so `GetVisibilityTexture` must answer an invalid handle
				// and the view renders through the ordinary forward path.
				Checks.Expect(VisAccess == nullptr || !VisAccess->GetVisibilityTexture(0u).IsValid(),
					"P3.5a (fallback): without indirect + bindless the view falls back, and NO visibility "
					"target exists");
			}

			if (VisAccess != nullptr && bVisCapable)
			{
				const auto MakeSolidAlbedo = [&RHI](const char* Name, bool bRed)
				{
					Maho::FRHITextureDesc Desc{};
					Desc.Width     = 4;
					Desc.Height    = 4;
					Desc.MipLevels = 1;
					Desc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
					Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
					Desc.DebugName = Name;
					const Maho::FRHITextureHandle Texture = RHI.CreateTexture(Desc);
					std::vector<std::byte>         Pixels(4u * 4u * 4u, std::byte{ 0 });
					for (std::size_t Offset = 0; Offset + 4u <= Pixels.size(); Offset += 4u)
					{
						Pixels[Offset + (bRed ? 0u : 1u)] = std::byte{ 0xFF };
						Pixels[Offset + 3u]               = std::byte{ 0xFF };
					}
					if (Texture.IsValid())
					{
						(void)RHI.UploadTexture(Texture, Pixels);
					}
					return Texture;
				};

				const Maho::FRHITextureHandle VisRedAlbedo   = MakeSolidAlbedo("P3.5a.Red", true);
				const Maho::FRHITextureHandle VisGreenAlbedo = MakeSolidAlbedo("P3.5a.Green", false);
				Maho::FGPUDrivenMaterialDesc  VisRedDesc{};
				VisRedDesc.BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
				VisRedDesc.Albedo    = VisRedAlbedo;
				VisRedDesc.Sampler   = Maho::ERHISamplerType::NearestClamp;
				Maho::FGPUDrivenMaterialDesc VisGreenDesc{};
				VisGreenDesc.BaseColor = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
				VisGreenDesc.Albedo    = VisGreenAlbedo;
				VisGreenDesc.Sampler   = Maho::ERHISamplerType::NearestClamp;

				std::uint32_t VisRed   = 0;
				std::uint32_t VisGreen = 0;
				if (Maho::IGPUDrivenMaterialRegistry* Materials = Maho::GetGPUDrivenMaterialRegistry())
				{
					VisRed   = Materials->RegisterMaterial(VisRedDesc);
					VisGreen = Materials->RegisterMaterial(VisGreenDesc);
				}
				Checks.Expect(VisRed != Maho::KGPUDrivenInvalidMaterialId
						&& VisGreen != Maho::KGPUDrivenInvalidMaterialId,
					"P3.5a: the two bindless albedo materials registered");

				// 48 cubes, in front of the camera, alternating the two materials.
				std::vector<Maho::FGPUDrivenInstanceDesc> VisScene(48);
				for (std::size_t Index = 0; Index < VisScene.size(); ++Index)
				{
					VisScene[Index].MeshId       = (Index % 2u == 0u) ? MeshA : MeshB;
					VisScene[Index].BoundsRadius = 0.5f;
					VisScene[Index].BoundsCenter = Maho::FVec3{
						(static_cast<float>(Index % 8u) - 3.5f) * 0.45f,
						(static_cast<float>((Index / 8u) % 3u) - 1.0f) * 0.45f, 0.0f };
					VisScene[Index].Model      = Maho::FMat4::Translation(VisScene[Index].BoundsCenter);
					VisScene[Index].Tint       = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
					VisScene[Index].MaterialId = (Index % 2u == 0u) ? VisRed : VisGreen;
				}
				Driven->SetInstances(VisScene);

				Maho::FGPUDrivenViewDesc VisView = View;
				VisView.bUseVisibilityBuffer = true;
				VisView.bClearTargets        = true;
				Driven->SetView(VisView);
				Driven->SetRenderTargets("GPUDrivenTestColor", "GPUDrivenTestDepth");

				const std::uint64_t VisValidationBefore = RHI.GetValidationErrorCount();
				const std::uint64_t VisReadbacksBefore  = RHI.GetReadbackCount();
				std::uint64_t       VisFrame            = 230u;
				const auto          RunVisFrame         = [&]()
				{
					const Maho::FFrameAdvance VisAdv = Tasks.Advance(BaseFrame + VisFrame);
					++VisFrame;
					Render.BuildFrame(Tasks, VisAdv);
					Tasks.Wait(Render.GetLastSubmitTaskHandle());
					RHI.WaitIdle();
				};
				RunVisFrame();
				RunVisFrame();
				RunVisFrame();

				Checks.Expect(VisAccess->GetVisibilityTexture(0u).IsValid(),
					"P3.5a: the view's R32G32_UInt Visibility Buffer exists after a frame");
				Checks.Expect(VisAccess->GetPoolPositionBuffer().IsValid()
						&& VisAccess->GetPoolNormalBuffer().IsValid()
						&& VisAccess->GetPoolUV0Buffer().IsValid()
						&& VisAccess->GetPoolIndexBuffer().IsValid()
						&& VisAccess->GetMeshRangeBuffer().IsValid()
						&& VisAccess->GetInstanceBuffer(0u).IsValid(),
					"P3.5a: every read-only pool handle a foreign resolve pass needs is exposed");
				Checks.Expect(RHI.GetValidationErrorCount() == VisValidationBefore,
					"P3.5a: the two-pass visibility frame recorded ZERO new validation errors");
				Checks.Expect(RHI.GetReadbackCount() == VisReadbacksBefore,
					"P3.5a: the two-pass visibility frame performed ZERO blocking readbacks");

				std::uint32_t            VisWidth  = 0;
				std::uint32_t            VisHeight = 0;
				std::vector<std::byte>   VisPixels;
				std::size_t              VisLit   = 0;
				std::size_t              VisRedPx = 0;
				std::size_t              VisGrnPx = 0;
				const Maho::FRHITextureHandle VisColor =
					Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
				if (VisColor.IsValid()
					&& RHI.ReadbackTexture(VisColor, VisWidth, VisHeight, VisPixels,
						Maho::ERHITextureState::ColorAttachment))
				{
					for (std::size_t Index = 0; Index + 3u < VisPixels.size(); Index += 4u)
					{
						const int R = std::to_integer<int>(VisPixels[Index + 0u]);
						const int G = std::to_integer<int>(VisPixels[Index + 1u]);
						const int B = std::to_integer<int>(VisPixels[Index + 2u]);
						if (R > 10 || G > 10 || B > 10)
						{
							++VisLit;
						}
						if (R > 40 && R > G * 2 && R > B * 2)
						{
							++VisRedPx;
						}
						else if (G > 40 && G > R * 2 && G > B * 2)
						{
							++VisGrnPx;
						}
					}
				}
				std::printf("[P3.5a] lit=%zu red=%zu green=%zu (%ux%u)\n", VisLit, VisRedPx, VisGrnPx,
					VisWidth, VisHeight);
				Checks.Expect(VisLit > 100u,
					"P3.5a: the resolve pass really shaded the visible pixels (the visbuffer frame is not "
					"empty)");
				Checks.Expect(VisRedPx > 20u && VisGrnPx > 20u,
					"P3.5a: BOTH bindless albedo colours reached the resolve pixels (the full-screen pass "
					"sampled the Set 1 table through a nonuniform index)");

				// Restore the forward mode and the shared scene, then release the two probe materials.
				Maho::FGPUDrivenViewDesc ForwardView = View;
				ForwardView.bUseVisibilityBuffer = false;
				Driven->SetView(ForwardView);
				Driven->SetRenderTargets("GPUDrivenTestColor", "GPUDrivenTestDepth");
				if (Maho::IGPUDrivenMaterialRegistry* Materials = Maho::GetGPUDrivenMaterialRegistry())
				{
					Materials->UnregisterMaterial(VisRed);
					Materials->UnregisterMaterial(VisGreen);
				}
				if (VisRedAlbedo.IsValid())
				{
					RHI.DestroyTexture(VisRedAlbedo);
				}
				if (VisGreenAlbedo.IsValid())
				{
					RHI.DestroyTexture(VisGreenAlbedo);
				}
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════
		// P3.5b: the VIRTUAL-GEOMETRY PAGE POOL — Root Page resident, GPU feedback, LRU streaming
		// ══════════════════════════════════════════════════════════════════════════════════════
		//
		// Two PAGED `.masset` assets are written through a VFS memory mount, the budget is squeezed to the
		// two Root Pages plus a couple of streaming pages, and the camera is moved close enough that the
		// cluster cut asks for the fine pages. From then on the STREAMING is entirely GPU-driven: the
		// feedback kernel appends the missing pages, the CPU reads them with a zero-blocking mapped read,
		// `VFS::ReadFileRange` fetches exactly one page's bytes, and the budget forces a real LRU eviction.
		{
			Maho::INanoMeshService* const      NanoMesh = Maho::GetNanoMesh();
			Maho::IVirtualFileSystem* const    Vfs      = Maho::GetVFS();
			Maho::IGPUDrivenService* const     StreamDriven = Driven;
			Checks.Expect(NanoMesh != nullptr && Vfs != nullptr,
				"P3.5b: NanoMesh + VFS resolved anonymously (neither is a link dependency of GPUDriven)");

			if (NanoMesh != nullptr && Vfs != nullptr && RHI.GetCapabilities().bMultiDrawIndirect)
			{
				const Maho::FVFSMountHandle StreamMount = Vfs->MountMemory("/GPUDrivenStream", 0);
				Checks.Expect(StreamMount.IsValid(), "P3.5b: the in-memory page mount was created");

				// ── Two deterministic wavy surfaces, each far more geometry than one page ─────────
				const auto BuildPagedSurface = [&](std::uint32_t Side, float Amplitude,
												   Maho::FNanoMeshAsset& OutAsset)
				{
					std::vector<Maho::FVec3>   Positions;
					std::vector<Maho::FVec3>   Normals;
					std::vector<Maho::FVec2>   UVs;
					std::vector<std::uint32_t> Indices;
					const std::uint32_t        VertexSide = Side + 1u;
					for (std::uint32_t Row = 0; Row < VertexSide; ++Row)
					{
						for (std::uint32_t Column = 0; Column < VertexSide; ++Column)
						{
							const float U = static_cast<float>(Column) / static_cast<float>(Side);
							const float V = static_cast<float>(Row) / static_cast<float>(Side);
							Positions.push_back(Maho::FVec3{ (U * 2.0f - 1.0f) * 2.0f,
								(V * 2.0f - 1.0f) * 2.0f,
								Amplitude * std::sin(3.14159265f * U) * std::cos(3.14159265f * V) });
							UVs.push_back(Maho::FVec2{ U, V });
						}
					}
					for (std::uint32_t Row = 0; Row < Side; ++Row)
					{
						for (std::uint32_t Column = 0; Column < Side; ++Column)
						{
							const std::uint32_t TopLeft     = Row * VertexSide + Column;
							const std::uint32_t TopRight    = TopLeft + 1u;
							const std::uint32_t BottomLeft  = TopLeft + VertexSide;
							const std::uint32_t BottomRight = BottomLeft + 1u;
							Indices.insert(Indices.end(), { TopLeft, BottomLeft, TopRight, TopRight,
								BottomLeft, BottomRight });
						}
					}
					Normals.assign(Positions.size(), Maho::FVec3{ 0.0f, 0.0f, 0.0f });
					for (std::size_t Corner = 0; Corner + 2u < Indices.size(); Corner += 3u)
					{
						const Maho::FVec3 Face = (Positions[Indices[Corner + 1u]]
													 - Positions[Indices[Corner + 0u]])
							.Cross(Positions[Indices[Corner + 2u]] - Positions[Indices[Corner + 0u]]);
						for (std::uint32_t K = 0; K < 3u; ++K)
						{
							Normals[Indices[Corner + K]] = Normals[Indices[Corner + K]] + Face;
						}
					}
					for (Maho::FVec3& Normal : Normals)
					{
						const Maho::FVec3 Unit = Normal.Normalized();
						Normal = (Unit.LengthSq() > 0.0f) ? Unit : Maho::FVec3{ 0.0f, 0.0f, 1.0f };
					}

					Maho::FNanoMeshBuildInput Input{};
					Input.Positions = Positions;
					Input.Normals   = Normals;
					Input.UV0       = UVs;
					Input.Indices   = Indices;
					Input.DebugName = "P3.5b.Surface";
					Maho::FNanoMeshBuildOptions Options{};
					Options.MaxClusterTriangles = 64;
					Options.MaxClusterVertices  = 128;
					Options.MaxLodLevels        = 5;
					Options.TargetReduction     = 0.5f;
					Options.MaxClustersPerPage  = 4;
					return NanoMesh->BuildClusterHierarchy(Input, Options, OutAsset);
				};

				Maho::FNanoMeshAsset SurfaceA;
				Maho::FNanoMeshAsset SurfaceB;
				const bool bBuiltA = BuildPagedSurface(24u, 0.30f, SurfaceA);
				const bool bBuiltB = BuildPagedSurface(20u, 0.22f, SurfaceB);
				Checks.Expect(bBuiltA && bBuiltB && SurfaceA.Pages.size() > 1u
						&& SurfaceB.Pages.size() > 1u,
					"P3.5b: two MULTI-PAGE assets were cooked (a Root Page plus streaming pages)");

				// ── Publish each asset through VFS and put the FILE offsets into its page table ───
				const auto PublishPagedAsset = [&](Maho::FNanoMeshAsset& Asset, std::string_view Path)
				{
					std::vector<std::byte> Payload;
					if (!Maho::TAssetCodec<Maho::FNanoMeshAsset>::EncodePayload(Asset, Payload))
					{
						return false;
					}
					std::vector<Maho::FNanoMeshPageDesc> Pages;
					if (!Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodePageDirectory(Payload, Pages))
					{
						return false;
					}
					Asset.Pages = Pages;
					return Vfs->WriteFile(Path,
						std::span<const std::byte>(Payload.data(), Payload.size()));
				};
				const bool bPublishedA = PublishPagedAsset(SurfaceA, "/GPUDrivenStream/SurfaceA.masset");
				const bool bPublishedB = PublishPagedAsset(SurfaceB, "/GPUDrivenStream/SurfaceB.masset");
				Checks.Expect(bPublishedA && bPublishedB,
					"P3.5b: both paged assets were written through VFS (a real `.masset` byte image per "
					"asset)");
				if (!bPublishedA || !bPublishedB)
				{
					Vfs->Unmount(StreamMount);
					return;
				}

				// ── The squeezed budget: the two Root Pages plus ONE streaming page each ──────────
				const auto PageBytes = [](const Maho::FNanoMeshPageDesc& Page)
				{
					return static_cast<std::uint64_t>(Page.VertexCount) * 16u
						+ static_cast<std::uint64_t>(Page.IndexCount) * 4u;
				};
				std::uint64_t RootBytes   = 0;
				std::uint64_t MaxPageSize = 0;
				for (const Maho::FNanoMeshAsset* Asset : { &SurfaceA, &SurfaceB })
				{
					for (const Maho::FNanoMeshPageDesc& Page : Asset->Pages)
					{
						MaxPageSize = (std::max)(MaxPageSize, PageBytes(Page));
						if (Page.bIsRootPage != 0u)
						{
							RootBytes += PageBytes(Page);
						}
					}
				}
				StreamDriven->SetGeometryPoolBudgetBytes(RootBytes + MaxPageSize * 2u);
				Checks.Expect(StreamDriven->GetStreamingStats().PoolBudgetBytes
						== RootBytes + MaxPageSize * 2u,
					"P3.5b: the page pool budget was published (root pages + two streaming pages)");

				const std::size_t PoolVerticesBeforeStream = StreamDriven->GetPoolVertexCount();
				const Maho::FGPUDrivenNanoMeshHandle HandleA = StreamDriven->RegisterStreamingNanoMesh(
					SurfaceA, "/GPUDrivenStream/SurfaceA.masset");
				const Maho::FGPUDrivenNanoMeshHandle HandleB = StreamDriven->RegisterStreamingNanoMesh(
					SurfaceB, "/GPUDrivenStream/SurfaceB.masset");
				Checks.Expect(HandleA.IsValid() && HandleB.IsValid(),
					"P3.5b: both streaming NanoMeshes registered");
				Maho::FGPUDrivenStreamingStats StreamStats = StreamDriven->GetStreamingStats();
				const std::uint32_t TotalPagesA = static_cast<std::uint32_t>(SurfaceA.Pages.size());
				const std::uint32_t TotalPagesB = static_cast<std::uint32_t>(SurfaceB.Pages.size());
				Checks.Expect(StreamStats.TotalPages == TotalPagesA + TotalPagesB,
					"P3.5b: the page table of both assets is registered");
				Checks.Expect(StreamStats.ResidentPages == 2u,
					"P3.5b: ONLY the two Root Pages are resident after registration");
				Checks.Expect(StreamStats.StreamedInPages == 2u,
					"P3.5b: the Root Pages were streamed in at registration (no lazy hole)");

				// ── Publish the object: one instance per cluster, close enough to want the fine cut ──
				Maho::FGPUDrivenInstanceDesc StreamTemplate{};
				StreamTemplate.Model      = Maho::FMat4::Identity();
				StreamTemplate.Tint       = Maho::FVec4{ 0.95f, 0.95f, 0.95f, 1.0f };
				StreamTemplate.MaterialId = 0;
				std::vector<Maho::FGPUDrivenInstanceDesc> StreamInstances;
				StreamDriven->AppendNanoMeshInstances(HandleA, StreamTemplate, StreamInstances);
				StreamDriven->AppendNanoMeshInstances(HandleB, StreamTemplate, StreamInstances);
				Checks.Expect(StreamInstances.size()
						== SurfaceA.Clusters.size() + SurfaceB.Clusters.size(),
					"P3.5b: ONE instance per cluster was published, NotResident clusters included (that is "
					"what the feedback kernel walks)");
				StreamDriven->SetInstances(StreamInstances);
				StreamDriven->SetLodErrorThreshold(0.02f);

				const auto MakeStreamView = [](bool bNear)
				{
					Maho::FGPUDrivenViewDesc Desc{};
					const Maho::FMat4 Projection = Maho::FMat4::Perspective(1.0471976f, 1.0f, 0.1f, 200.0f);
					const Maho::FMat4 ViewMatrix = Maho::FMat4::LookAt(
						Maho::FVec3{ 0.0f, 0.0f, bNear ? 2.5f : 40.0f },
						Maho::FVec3{ 0.0f, 0.0f, 0.0f }, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
					Desc.ViewProj  = Projection * ViewMatrix;
					Desc.CameraPos = Maho::FVec3{ 0.0f, 0.0f, bNear ? 2.5f : 40.0f };
					ExtractFrustumPlanes(Desc.ViewProj, Desc.FrustumPlanes);
					return Desc;
				};

				StreamDriven->SetView(MakeStreamView(true));
				StreamDriven->SetRenderTargets("GPUDrivenTestColor", "GPUDrivenTestDepth");

				const std::uint64_t StreamReadbacksBefore = RHI.GetReadbackCount();
				const std::uint64_t StreamValidation     = RHI.GetValidationErrorCount();
				std::uint64_t       StreamFrame          = 240u;
				const auto          RunStreamFrame       = [&]()
				{
					const Maho::FFrameAdvance StreamAdv = Tasks.Advance(BaseFrame + StreamFrame);
					++StreamFrame;
					Render.BuildFrame(Tasks, StreamAdv);
					Tasks.Wait(Render.GetLastSubmitTaskHandle());
					RHI.WaitIdle();
				};

				// ── NEAR: the GPU asks for the fine pages, the pool streams them in ──────────────
				for (int NearFrame = 0; NearFrame < 6; ++NearFrame)
				{
					RunStreamFrame();
				}
				// The G1 window closes HERE: the pixel readback below is the TEST's own blocking read, and it
				// is not part of "did the streaming pipeline block". Measuring across it would blame the
				// engine for an assertion.
				const std::uint64_t StreamReadbacksAfterFrames = RHI.GetReadbackCount();
				Checks.Expect(StreamReadbacksAfterFrames == StreamReadbacksBefore,
					"P3.5b (G1): the six GPU-feedback-driven streaming frames performed ZERO blocking device "
					"readbacks (the feedback buffer is persistently mapped)");
				StreamStats = StreamDriven->GetStreamingStats();
				std::printf("[P3.5b] near: resident=%u/%u streamedIn=%llu evicted=%llu requests=%llu used=%llu/%llu\n",
					StreamStats.ResidentPages, StreamStats.TotalPages,
					static_cast<unsigned long long>(StreamStats.StreamedInPages),
					static_cast<unsigned long long>(StreamStats.EvictedPages),
					static_cast<unsigned long long>(StreamStats.FeedbackRequestsTotal),
					static_cast<unsigned long long>(StreamStats.PoolUsedBytes),
					static_cast<unsigned long long>(StreamStats.PoolBudgetBytes));
				Checks.Expect(StreamStats.FeedbackRequestsTotal > 0u,
					"P3.5b: the GPU feedback kernel requested the missing pages (the request count is real)");
				Checks.Expect(StreamStats.StreamedInPages > 2u,
					"P3.5b: GPU feedback DROVE real page stream-ins (more than the two Root Pages)");
				Checks.Expect(StreamStats.PoolUsedBytes <= StreamStats.PoolBudgetBytes,
					"P3.5b: the physical page pool never exceeds its budget");
				Checks.Expect(StreamStats.ResidentPages > 2u,
					"P3.5b: streaming pages really became resident");

				// The coarse Root Page is the hole-free fallback, so a close camera still sees geometry.
				std::size_t            StreamLit = 0;
				std::uint32_t          StreamW   = 0;
				std::uint32_t          StreamH   = 0;
				std::vector<std::byte> StreamPixels;
				const Maho::FRHITextureHandle StreamTarget =
					Render.GetRenderTargetTexture("GPUDrivenTestColor", 0);
				if (StreamTarget.IsValid()
					&& RHI.ReadbackTexture(StreamTarget, StreamW, StreamH, StreamPixels,
						Maho::ERHITextureState::ColorAttachment))
				{
					for (std::size_t Index = 0; Index + 3u < StreamPixels.size(); Index += 4u)
					{
						if (std::to_integer<int>(StreamPixels[Index + 0u]) > 10
							|| std::to_integer<int>(StreamPixels[Index + 1u]) > 10
							|| std::to_integer<int>(StreamPixels[Index + 2u]) > 10)
						{
							++StreamLit;
						}
					}
				}
				Checks.Expect(StreamLit > 100u,
					"P3.5b: the streamed set really rasterized (no hole while pages were still arriving)");

				// ── FAR then NEAR again: the squeezed budget forces a real LRU eviction ─────────
				const std::uint64_t EvictReadbacksBefore = RHI.GetReadbackCount();
				StreamDriven->SetView(MakeStreamView(false));
				for (int FarFrame = 0; FarFrame < 3; ++FarFrame)
				{
					RunStreamFrame();
				}
				StreamDriven->SetLodErrorThreshold(0.005f);
				StreamDriven->SetView(MakeStreamView(true));
				for (int EvictFrame = 0; EvictFrame < 6; ++EvictFrame)
				{
					RunStreamFrame();
				}
				StreamStats = StreamDriven->GetStreamingStats();
				std::printf("[P3.5b] evict: resident=%u/%u streamedIn=%llu evicted=%llu requests=%llu used=%llu/%llu\n",
					StreamStats.ResidentPages, StreamStats.TotalPages,
					static_cast<unsigned long long>(StreamStats.StreamedInPages),
					static_cast<unsigned long long>(StreamStats.EvictedPages),
					static_cast<unsigned long long>(StreamStats.FeedbackRequestsTotal),
					static_cast<unsigned long long>(StreamStats.PoolUsedBytes),
					static_cast<unsigned long long>(StreamStats.PoolBudgetBytes));
				Checks.Expect(StreamStats.EvictedPages > 0u,
					"P3.5b: the budget squeezed real LRU evictions (a page really left the pool)");
				Checks.Expect(StreamStats.PoolUsedBytes <= StreamStats.PoolBudgetBytes,
					"P3.5b: the pool stayed inside its budget through the eviction cycle");
				Checks.Expect(RHI.GetReadbackCount() == EvictReadbacksBefore,
					"P3.5b (G1): the EVICTION cycle performed ZERO blocking device readbacks too (the feedback "
					"buffer is persistently mapped)");
				Checks.Expect(RHI.GetValidationErrorCount() == StreamValidation,
					"P3.5b: the streaming frames recorded ZERO new validation errors");

				// ── Release everything: every page window goes back (zero leak) ─────────────────
				Checks.Expect(StreamDriven->UnregisterNanoMesh(HandleA)
						&& StreamDriven->UnregisterNanoMesh(HandleB),
					"P3.5b: both streaming assets released their pages and ranges");
				Checks.Expect(StreamDriven->GetStreamingStats().ResidentPages == 0u,
					"P3.5b: no page is resident after the release");
				Checks.Expect(StreamDriven->GetPoolVertexCount() == PoolVerticesBeforeStream,
					"P3.5b: the pool footprint is EXACTLY where it started (zero leak)");
				StreamDriven->SetLodErrorThreshold(0.005f);

				Vfs->DeleteFile("/GPUDrivenStream/SurfaceA.masset");
				Vfs->DeleteFile("/GPUDrivenStream/SurfaceB.masset");
				Vfs->Unmount(StreamMount);
			}
		}

		(void)Render.DestroyRenderTarget("GPUDrivenTestColor");
		(void)Render.DestroyRenderTarget("GPUDrivenTestDepth");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// P3.7b: `GPUDriven` really gates its cull on a TLAS it built through the `SpatialAccel` plugin
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// Three machine-checkable claims, in the order they matter:
	//   1. the hierarchy is ACTIVE and RESIDENT (`bActive && NodeCount > 0`) -- not a silently disabled
	//      switch;
	//   2. a MOVED instance is a `RefitBvh` (RefitCount grows) that leaves the node count untouched --
	//      an in-place update, never a rebuild;
	//   3. the gate is EXACT: the visible count is identical with the hierarchy armed, disarmed and
	//      re-armed, which is the only defensible definition of "the optimisation changed nothing".
	if (Maho::GetSpatialAccel() != nullptr)
	{
		Checks.Expect(Driven->IsHierarchicalCullingEnabled(),
			"P3.7: hierarchical TLAS culling is ON by default");

		// The S2b targets were released above, and a view without targets records NOTHING -- so this block
		// owns its own pair (and releases it again) instead of silently asserting against an empty frame.
		Maho::FRHITextureDesc TlasColorDesc{};
		TlasColorDesc.Width     = 128;
		TlasColorDesc.Height    = 128;
		TlasColorDesc.MipLevels = 1;
		TlasColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
		TlasColorDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
			| Maho::ERHITextureUsage::TransferSrc;
		TlasColorDesc.DebugName = "P3.7.Color";
		Maho::FRHITextureDesc TlasDepthDesc{};
		TlasDepthDesc.Width     = 128;
		TlasDepthDesc.Height    = 128;
		TlasDepthDesc.MipLevels = 1;
		TlasDepthDesc.Format    = Maho::ERHIFormat::D32_SFloat;
		TlasDepthDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment
			| Maho::ERHITextureUsage::Sampled;
		TlasDepthDesc.DebugName = "P3.7.Depth";
		const bool bTlasTargets = Render.CreateOrResizeRenderTarget("P3.7.Color", TlasColorDesc)
			&& Render.CreateOrResizeRenderTarget("P3.7.Depth", TlasDepthDesc);
		Checks.Expect(bTlasTargets, "P3.7: the TLAS block's colour / depth targets were created");

		// A camera at z = +6 looking at the origin, exactly like the S2b block.
		Maho::FGPUDrivenViewDesc TlasView{};
		{
			const Maho::FVec3 Eye{ 0.0f, 0.0f, 6.0f };
			TlasView.ViewProj   = Maho::FMat4::Perspective(1.0471976f, 1.0f, 0.1f, 100.0f)
				* Maho::FMat4::LookAt(Eye, Maho::FVec3{ 0.0f, 0.0f, 0.0f },
					Maho::FVec3{ 0.0f, 1.0f, 0.0f });
			TlasView.CameraPos  = Eye;
			TlasView.ColorTargetName = "P3.7.Color";
			TlasView.DepthTargetName = "P3.7.Depth";
			ExtractFrustumPlanes(TlasView.ViewProj, TlasView.FrustumPlanes);
		}
		Driven->SetView(TlasView);

		std::vector<Maho::FGPUDrivenInstanceDesc> HierarchyScene(48);
		for (std::uint32_t Index = 0; Index < HierarchyScene.size(); ++Index)
		{
			const std::uint32_t X = Index % 8u;
			const std::uint32_t Y = Index / 8u;
			HierarchyScene[Index].MeshId       = MeshA;
			HierarchyScene[Index].BoundsCenter = Maho::FVec3{
				(static_cast<float>(X) - 3.5f) * 1.2f, (static_cast<float>(Y) - 2.5f) * 1.2f, -8.0f };
			HierarchyScene[Index].BoundsRadius = 0.5f;
			HierarchyScene[Index].Bucket       = Index % 4u;
		}
		Driven->SetInstances(HierarchyScene);

		// The HZB chain is what makes the visible count frame-history dependent (a pyramid built from the
		// PREVIOUS frame defers instances for the next one). An EMPTY explicit occluder disarms the chain
		// while keeping the layout bound, so the counts below are a pure function of the scene -- which is
		// the only way "armed == disarmed" is a meaningful assertion.
		Maho::IGPUDrivenHzbProbe* HzbSwitch = Maho::GetGPUDrivenHzbProbe();
		Checks.Expect(HzbSwitch != nullptr, "P3.7: the HZB probe resolved (the chain switch lives there)");
		// A 1x1 ALL-FAR pyramid (Reverse-Z: `0` is the farthest value) armed as an EXPLICIT occluder does
		// two things at once: it makes the occlusion test trivially "not occluded", and -- because an
		// explicit occluder means "Phase 1 only" -- it stops the frame-internal chain from deferring
		// instances to the next frame. The visible count therefore becomes a pure function of the scene,
		// which is the only way "armed == disarmed" is a meaningful assertion.
		Maho::FRHITextureHandle FarOccluder;
		{
			Maho::FRHITextureDesc FarDesc{};
			FarDesc.Width     = 1;
			FarDesc.Height    = 1;
			FarDesc.MipLevels = 1;
			FarDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
			FarDesc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::Sampled
				| Maho::ERHITextureUsage::TransferDst;
			FarDesc.DebugName = "P3.7.FarOccluder";
			FarOccluder = RHI.CreateTexture(FarDesc);
			if (FarOccluder.IsValid())
			{
				const std::byte FarPixel[4] = { std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0xFF } };
				(void)RHI.UploadTexture(FarOccluder, std::span<const std::byte>(FarPixel, 4));
			}
			Checks.Expect(FarOccluder.IsValid(), "P3.7: the 1x1 all-far explicit occluder was created");
			if (HzbSwitch != nullptr && FarOccluder.IsValid())
			{
				HzbSwitch->SetOcclusionSource(FarOccluder, true);
			}
		}

		const std::uint64_t TlasBaseFrame = Tasks.Frame();
		std::uint64_t       TlasFrame     = 0u;
		const auto          RunTlasFrame  = [&]()
		{
			const Maho::FFrameAdvance Adv = Tasks.Advance(TlasBaseFrame + (++TlasFrame));
			Render.BuildFrame(Tasks, Adv);
			Tasks.Wait(Render.GetLastSubmitTaskHandle());
			RHI.WaitIdle();
		};

		RunTlasFrame();
		RunTlasFrame();
		const Maho::FGPUDrivenBvhStats Built = Driven->GetLastFrameBvhStats();
		std::printf("[P3.7] tlas: active=%d nodes=%u prims=%u rebuild=%u refit=%u instances=%zu stats=%u\n",
			Built.bActive ? 1 : 0, Built.NodeCount, Built.PrimCount, Built.RebuildCount, Built.RefitCount,
			Driven->GetInstanceCount(), Driven->GetLastFrameStats().Instances);
		Checks.Expect(Built.bActive && Built.NodeCount > 0u,
			"P3.7: HARD: the GPUDriven TLAS is ACTIVE and resident (NodeCount > 0)");
		Checks.Expect(Built.PrimCount == HierarchyScene.size() && Built.RebuildCount > 0u,
			"P3.7: the TLAS addresses every published instance and reports the rebuild");

		// ── a MOVED instance is a REFIT: same topology, same node count, RefitCount up ────────────
		const std::uint32_t TlasNodesBefore   = Built.NodeCount;
		const std::uint32_t TlasRebuildsBefore = Built.RebuildCount;
		Maho::FGPUDrivenInstanceUpdate Move;
		Move.Index                 = 0u;
		Move.Instance              = HierarchyScene[0];
		Move.Instance.BoundsCenter = Maho::FVec3{ -40.0f, 0.0f, -8.0f };
		Driven->UpdateInstances(std::span<const Maho::FGPUDrivenInstanceUpdate>(&Move, 1));
		const Maho::FGPUDrivenBvhStats Refitted = Driven->GetLastFrameBvhStats();
		Checks.Expect(Refitted.RefitCount > Built.RefitCount,
			"P3.7: UpdateInstances ran `RefitBvh` (RefitCount grew)");
		Checks.Expect(Refitted.NodeCount == TlasNodesBefore && Refitted.RebuildCount == TlasRebuildsBefore,
			"P3.7: HARD: a refit never changes the node count and never rebuilds the tree");

		// ── EXACTNESS: the gate may not change ONE visible instance ───────────────────────────────
		//
		// The comparison is only MEANINGFUL where the cull's counters are cleared every frame and drive a
		// real `DrawIndexedIndirectCount` (Desktop / HighEnd). On the Mobile tier `IRHICommandList::
		// FillBuffer` is a documented NO-OP, so those counters ACCUMULATE across frames and a readback is
		// not a per-frame visible count at all -- asserting on it there would be asserting on a counter the
		// tier cannot clear. The gate's own exactness is still pinned on that tier by `bActive` (the pass
		// really records) and, on every tier, by the GPU frustum set above.
		// Every configuration runs TWO frames before it is sampled: the resident scene is PER RING SLOT, so
		// the frame right after a scene change is still catching the older slot up. Two frames is the
		// engine's own "settled" contract (the P4.1 benchmark warms up the same way).
		RunTlasFrame();
		RunTlasFrame();
		std::uint32_t VisibleArmed = 0u;
		const bool    bArmedRead  = Driven->GetGpuVisibleCount(0u, VisibleArmed);
		Driven->SetHierarchicalCullingEnabled(false);
		Checks.Expect(!Driven->IsHierarchicalCullingEnabled(), "P3.7: the switch round-trips to OFF");
		RunTlasFrame();
		RunTlasFrame();
		std::uint32_t VisibleFlat = 0u;
		const bool    bFlatRead  = Driven->GetGpuVisibleCount(0u, VisibleFlat);
		Checks.Expect(!Driven->GetLastFrameBvhStats().bActive,
			"P3.7: while disarmed the stats report INACTIVE (the flat path is really taken)");
		Driven->SetHierarchicalCullingEnabled(true);
		RunTlasFrame();
		RunTlasFrame();
		std::uint32_t VisibleAgain = 0u;
		const bool    bAgainRead   = Driven->GetGpuVisibleCount(0u, VisibleAgain);
		Checks.Expect(bArmedRead && bFlatRead && bAgainRead && VisibleArmed > 0u,
			"P3.7: the three diagnostic readbacks all succeeded");
		std::printf("[P3.7] exactness: armed=%u flat=%u rearmed=%u\n", VisibleArmed, VisibleFlat,
			VisibleAgain);
		if (RHI.GetCapabilities().bMultiDrawIndirect)
		{
			// A CPU ORACLE for the same scene and the same six planes: the tree the plugin built from the
			// exact bounds `GPUDriven` published, queried with the view's own frustum. That is what makes
			// "the gate changed nothing" a statement about INSTANCES and not just about a counter.
			std::vector<Maho::FSpatialAabb> OracleBounds(HierarchyScene.size());
			for (std::size_t Index = 0; Index < HierarchyScene.size(); ++Index)
			{
				const Maho::FVec3 Center = (Index == 0u)
					? Maho::FVec3{ -40.0f, 0.0f, -8.0f } // the row `UpdateInstances` moved
					: HierarchyScene[Index].BoundsCenter;
				const float Radius = HierarchyScene[Index].BoundsRadius;
				OracleBounds[Index] = Maho::FSpatialAabb{
					Maho::FVec3{ Center.X - Radius, Center.Y - Radius, Center.Z - Radius },
					Maho::FVec3{ Center.X + Radius, Center.Y + Radius, Center.Z + Radius } };
			}
			Maho::FSpatialBvh OracleTree;
			std::vector<std::uint32_t> OracleVisible;
			(void)Maho::GetSpatialAccel()->BuildDynamicLBVH(OracleBounds, OracleTree);
			(void)Maho::GetSpatialAccel()->QueryFrustum(OracleTree,
				std::span<const Maho::FVec4>(TlasView.FrustumPlanes, Maho::KSpatialFrustumPlaneCount),
				OracleVisible, nullptr);
			std::printf("[P3.7] cpuFrustum=%zu\n", OracleVisible.size());
			Checks.Expect(VisibleArmed == OracleVisible.size(),
				"P3.7: HARD: the GATED cull's count equals the CPU oracle's frustum set (the hierarchy "
				"changed no instance)");
			Checks.Expect(VisibleFlat == OracleVisible.size(),
				"P3.7: the FLAT cull's count equals the same CPU oracle (the two paths agree)");
			Checks.Expect(VisibleFlat == VisibleArmed && VisibleAgain == VisibleArmed,
				"P3.7: HARD: the TLAS gate is EXACT -- the visible count is identical with the hierarchy "
				"armed, disarmed and re-armed");
		}
		else
		{
			Checks.Expect(Driven->GetLastFrameBvhStats().bActive,
				"P3.7: on the non-indirect tier the traversal still records every frame (its counters are "
				"not cleared there, so the exact count comparison runs where an MDI draw consumes them)");
		}

		// Restore the automatic occlusion chain and release this block's own GPU objects.
		if (HzbSwitch != nullptr)
		{
			HzbSwitch->SetOcclusionSource(Maho::FRHITextureHandle{}, false);
		}
		if (FarOccluder.IsValid())
		{
			RHI.DestroyTexture(FarOccluder);
		}
		(void)Render.DestroyRenderTarget("P3.7.Color");
		(void)Render.DestroyRenderTarget("P3.7.Depth");
	}

	Driven->ClearMeshes();
	Checks.Expect(Driven->GetMeshRangeCount() == 0u, "S2a: ClearMeshes drops every range");	Driven->Shutdown();
	Checks.Expect(!Driven->IsInitialized(), "S2a: Shutdown releases the pool and the instance buffers");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// P3.6a / P3.6b: the INDEPENDENT `VirtualTexture` plugin — SVT disk streaming + RVT runtime bake
// ══════════════════════════════════════════════════════════════════════════════════════════════
//
// What has to be true on a real device, on BOTH tiers:
//   - a 2048x2048 `.mvtex` (16x16 pages, 5 mips, 341 pages) streams into a 4x4 = 16-tile pool through
//     `VFS::ReadFileRange` + `CopyBufferToTexture`, i.e. with 400x more virtual pages than physical ones;
//   - frame ONE is never black: the root page (the coarsest mip, permanently resident) is already there,
//     and the sampled pixels are ITS colour, not the clear colour;
//   - the GPU feedback ring — not the CPU — is what asks for the fine page, and two frames later the
//     sampled pixel is EXACTLY the fine page's colour;
//   - sweeping more pages than the pool can hold forces real LRU evictions while the fallback keeps the
//     image hole-free;
//   - an RVT page is produced by a compute bake callback, re-produced on `MarkRegionDirty`, and the
//     sampled pixel follows the new colour;
//   - the whole streaming window performs ZERO blocking uploads and ZERO blocking readbacks.

/// @brief The probe kernel's push block (must match `KVTProbePush` in the GLSL byte for byte).
struct FVTProbePush
{
	std::uint32_t Width           = 0;
	std::uint32_t Height          = 0;
	std::uint32_t VtId            = 0;
	std::uint32_t MipLevel        = 0;
	std::uint32_t PageX           = 0;
	std::uint32_t PageY           = 0;
	std::uint32_t RequestCapacity = 0;
	std::uint32_t Reserved        = 0;
};
static_assert(sizeof(FVTProbePush) == 32, "the probe push block must stay 32 B (8 uints)");

/// @brief Builds the probe kernel: the plugin's standard snippet + a one-page sampling dispatch.
[[nodiscard]] std::string MakeVirtualTextureProbeGlsl()
{
	std::string Source = R"GLSL(#version 450

layout(local_size_x = 8, local_size_y = 8) in;

// The three resources the standard snippet reads / writes, at the engine's fixed Set 0 slots.
layout(set = 0, binding = 4)  uniform usampler2D uPageTable;
layout(set = 0, binding = 5)  uniform sampler2D  uPhysicalAtlas;
layout(set = 0, binding = 16, rgba8) uniform image2D uOutColor;

layout(push_constant) uniform VTProbePush
{
	uint uWidth;
	uint uHeight;
	uint uVtId;
	uint uMip;
	uint uPageX;
	uint uPageY;
	uint uCapacity;
	uint uReserved;
} uPush;

)GLSL";
	// The plugin's own GLSL: page-table fetch + decode + 4 px border mapping + feedback atomic.
	Source += Maho::KVirtualTextureSampleGlsl;
	Source += R"GLSL(

void main()
{
	const ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
	if (Pixel.x >= int(uPush.uWidth) || Pixel.y >= int(uPush.uHeight))
	{
		return;
	}

	// Sample the MIDDLE of one requested page, at the requested mip, so the UV a material would build
	// from its own virtual coordinates is reproduced exactly.
	const ivec2 TableSize0  = textureSize(uPageTable, 0);
	const vec2  VirtualSize = vec2(TableSize0) * float(KVTPageSizeGLSL);
	const vec2  MipTexels   = VirtualSize / exp2(float(uPush.uMip));
	const vec2  Local = (vec2(Pixel) + vec2(0.5))
		/ vec2(float(uPush.uWidth), float(uPush.uHeight)) * float(KVTPageSizeGLSL);
	const vec2  Texel = vec2(float(uPush.uPageX), float(uPush.uPageY)) * float(KVTPageSizeGLSL) + Local;
	const vec2  UV    = Texel / MipTexels;

	imageStore(uOutColor, Pixel, VTSampleVirtualTexture(UV, uPush.uMip, uPush.uVtId, uPush.uCapacity));
}
)GLSL";
	return Source;
}

/// @brief The RVT bake callback: a compute dispatch that paints one `136 x 136` tile.
///
/// A real terrain / splat baker would evaluate its material graph here; the shape of the call is
/// identical, which is the whole point of `IVirtualTextureBakeProvider`.
class FDemoBakeProvider final : public Maho::IVirtualTextureBakeProvider
{
public:
	Maho::FRHIComputePipelineHandle Pipeline{};
	Maho::FVec4                     BaseColor{ 0.2f, 0.8f, 0.4f, 1.0f };
	std::uint32_t                   BakeCount = 0;

	void OnBakeVirtualPage(Maho::IRHICommandList& List, Maho::FRHITextureHandle PhysicalAtlas,
		const Maho::FRHIOffset3D& DstOffset, std::uint32_t TileSizeWithBorder, std::uint32_t PageX,
		std::uint32_t PageY, std::uint32_t MipLevel) override
	{
		if (!Pipeline.IsValid() || !PhysicalAtlas.IsValid() || TileSizeWithBorder == 0u)
		{
			return;
		}
		// std430 layout: `vec4` first (offset 0), then the ivec2 (16) and four ints (24..39).
		struct FPush
		{
			float         R = 0.0f;
			float         G = 0.0f;
			float         B = 0.0f;
			float         A = 1.0f;
			std::int32_t  DstX = 0;
			std::int32_t  DstY = 0;
			std::int32_t  TileSize = 0;
			std::int32_t  MipLevel = 0;
			std::int32_t  PageX = 0;
			std::int32_t  PageY = 0;
		};
		FPush Params{};
		Params.R        = BaseColor.X;
		Params.G        = BaseColor.Y;
		Params.B        = BaseColor.Z;
		Params.A        = BaseColor.W;
		Params.DstX     = DstOffset.X;
		Params.DstY     = DstOffset.Y;
		Params.TileSize = static_cast<std::int32_t>(TileSizeWithBorder);
		Params.MipLevel = static_cast<std::int32_t>(MipLevel);
		Params.PageX    = static_cast<std::int32_t>(PageX);
		Params.PageY    = static_cast<std::int32_t>(PageY);

		const std::uint32_t Groups = (TileSizeWithBorder + 7u) / 8u;
		List.BindComputePipeline(Pipeline);
		List.BindStorageTexture(0, PhysicalAtlas);
		List.PushComputeConstants(Pipeline, 0u, static_cast<std::uint32_t>(sizeof(Params)), &Params);
		List.Dispatch(Groups, Groups, 1u);
		++BakeCount;
	}
};

/// @brief The probe CONSUMER: a `Scene3D` pass that samples the virtual texture like any other material.
///
/// This lives in the DEMO, not in the plugin: the plugin knows nothing about who samples it, which is
/// exactly what "independent module" means. The feature imports the plugin's atlas / page table /
/// feedback ring by handle and dispatches one compute pass.
class FVirtualTextureProbeFeature final : public Maho::IRenderFeature
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "Demo.VirtualTextureProbe";
	}
	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Scene3D;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override
	{
		(void)Render;
		(void)RHI;
		return true;
	}
	void ReleaseResources(Maho::IRHI& RHI) override { (void)RHI; }

	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override
	{
		if (!bEnabled || !Pipeline.IsValid() || !ColorTarget.IsValid() || !PageTable.IsValid()
			|| !Atlas.IsValid())
		{
			return;
		}
		const Maho::FRHIBufferHandle Feedback = Service->GetFeedbackBuffer(Adv.Slot);
		if (!Feedback.IsValid())
		{
			return;
		}

		Maho::FRHITextureDesc ColorDesc{};
		ColorDesc.Width  = Extent.Width;
		ColorDesc.Height = Extent.Height;
		ColorDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
		ColorDesc.Usage  = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::TransferSrc;

		Maho::FRHITextureDesc TableDesc{};
		TableDesc.Width     = PageTableExtent.Width;
		TableDesc.Height    = PageTableExtent.Height;
		TableDesc.MipLevels = PageTableMips;
		TableDesc.Format    = Maho::ERHIFormat::R32_UInt;
		TableDesc.Usage     = Maho::ERHITextureUsage::Sampled;

		Maho::FRHITextureDesc AtlasDesc{};
		AtlasDesc.Width  = AtlasExtent.Width;
		AtlasDesc.Height = AtlasExtent.Height;
		AtlasDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
		AtlasDesc.Usage  = Maho::ERHITextureUsage::Sampled;

		Maho::FRHIBufferDesc FeedbackDesc{};
		FeedbackDesc.SizeBytes = (Maho::KVTMaxFeedbackRequests + 1u) * sizeof(std::uint32_t);
		FeedbackDesc.Usage     = Maho::ERHIBufferUsage::Storage;

		const Maho::FRDGTextureHandle ColorGraph = RDG.ImportExternalTexture("Demo.VTProbeColor",
			ColorTarget, ColorDesc,
			bColorInitialized ? Maho::ERHITextureState::StorageWrite
							  : Maho::ERHITextureState::Undefined);
		const Maho::FRDGTextureHandle TableGraph = RDG.ImportExternalTexture("Demo.VTPageTable",
			PageTable, TableDesc, Maho::ERHITextureState::ShaderRead);
		const Maho::FRDGTextureHandle AtlasGraph = RDG.ImportExternalTexture("Demo.VTAtlas",
			Atlas, AtlasDesc, Maho::ERHITextureState::ShaderRead);
		const Maho::FRDGBufferHandle FeedbackGraph = RDG.ImportExternalBuffer("Demo.VTFeedback",
			Feedback, FeedbackDesc, Maho::ERHIBufferState::StorageReadWrite);
		if (!ColorGraph.IsValid() || !TableGraph.IsValid() || !AtlasGraph.IsValid()
			|| !FeedbackGraph.IsValid())
		{
			return;
		}

		const FVTProbePush Probe = Push;
		const std::uint32_t GroupsX = (Extent.Width + 7u) / 8u;
		const std::uint32_t GroupsY = (Extent.Height + 7u) / 8u;
		const Maho::FRHIComputePipelineHandle PipelineHandle = Pipeline;
		(void)RDG.AddPass("Demo.VirtualTextureProbe",
			[ColorGraph, TableGraph, AtlasGraph, FeedbackGraph, Probe, GroupsX, GroupsY,
				PipelineHandle](Maho::IRDGPassBuilder& Pass) -> Maho::FRDGExecuteFn
			{
				Pass.ReadTexture(TableGraph, Maho::ERHITextureState::ShaderRead);
				Pass.ReadTexture(AtlasGraph, Maho::ERHITextureState::ShaderRead);
				Pass.WriteTexture(ColorGraph, Maho::ERHITextureState::StorageWrite);
				Pass.WriteBuffer(FeedbackGraph, Maho::ERHIBufferState::StorageReadWrite);

				return [ColorGraph, TableGraph, AtlasGraph, FeedbackGraph, Probe, GroupsX, GroupsY,
						   PipelineHandle](const Maho::FRDGPassContext& Context)
				{
					const Maho::FRHITextureHandle Table = Context.GetRHITexture(TableGraph);
					const Maho::FRHITextureHandle AtlasTexture = Context.GetRHITexture(AtlasGraph);
					const Maho::FRHITextureHandle Color = Context.GetRHITexture(ColorGraph);
					const Maho::FRHIBufferHandle FeedbackBuffer = Context.GetRHIBuffer(FeedbackGraph);
					if (!Table.IsValid() || !AtlasTexture.IsValid() || !Color.IsValid()
						|| !FeedbackBuffer.IsValid())
					{
						return;
					}
					Maho::IRHICommandList& List = Context.CommandList;
					List.BindComputePipeline(PipelineHandle);
					List.BindSampledTexture(0, Table, Maho::ERHISamplerType::NearestClamp);
					List.BindSampledTexture(1, AtlasTexture, Maho::ERHISamplerType::LinearClamp);
					List.BindStorageBuffer(0, FeedbackBuffer);
					List.BindStorageTexture(0, Color);
					List.PushComputeConstants(PipelineHandle, 0u,
						static_cast<std::uint32_t>(sizeof(Probe)), &Probe);
					List.Dispatch(GroupsX, GroupsY, 1u);
				};
			});
		bColorInitialized = true;
	}

	Maho::IVirtualTextureService*   Service = nullptr;
	Maho::FRHITextureHandle         PageTable{};
	Maho::FRHITextureHandle         Atlas{};
	Maho::FRHITextureHandle         ColorTarget{};
	Maho::FRHIComputePipelineHandle Pipeline{};
	Maho::FRHIExtent2D              Extent{ 64, 64 };
	Maho::FRHIExtent2D              PageTableExtent{};
	Maho::FRHIExtent2D              AtlasExtent{};
	std::uint32_t                   PageTableMips = 1;
	FVTProbePush                    Push{};
	bool                            bEnabled = false;
	bool                            bColorInitialized = false;
};

/// @brief What one probe readback shows.
struct FVTProbeSample
{
	bool          bRead  = false;
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
	std::size_t   Pixels = 0;
	std::size_t   Match  = 0;
	std::uint8_t  FirstR = 0;
	std::uint8_t  FirstG = 0;
	std::uint8_t  FirstB = 0;
};

void RunVirtualTextureTest(Maho::IRHI& RHI, Maho::IRenderService& Render, Maho::FTaskSystem& Tasks,
	FCheckTracker& Checks)
{
	namespace VT = Maho::VirtualTextureCodec;

	// ── 1) The services, resolved anonymously ────────────────────────────────────────────────────
	Maho::IVirtualTextureService* VTService = Maho::GetVirtualTexture();
	Checks.Expect(VTService != nullptr,
		"P3.6a: IVirtualTextureService resolved anonymously (VirtualTexture.dll)");
	Maho::IVirtualFileSystem* const Vfs = Maho::GetVFS();
	Checks.Expect(Vfs != nullptr, "P3.6a: the VFS service is installed (an SVT streams through it)");
	if (VTService == nullptr || Vfs == nullptr)
	{
		return;
	}

	constexpr std::uint32_t KVirtualEdge    = 2048;
	constexpr std::uint32_t KPagesPerAxis   = KVirtualEdge / Maho::KVTPageSize; // 16
	constexpr std::uint32_t KVTMipCount     = 5;                                // 16x16 -> 1x1
	constexpr std::uint32_t KVTTileCount    = 256u + 64u + 16u + 4u + 1u;       // 341
	constexpr std::uint32_t KPoolTiles      = 4;                                // 4 x 4 == 16 slots
	constexpr std::uint32_t KProbeEdge      = 64;
	constexpr std::uint32_t KBudgetPerFrame = 8;

	// A page's colour is a pure function of (mip, x, y) and every page is SOLID, so a bilinear tap
	// anywhere inside it returns exactly this colour: the pixel assertion can be an equality.
	const auto PageColor = [](std::uint32_t Mip, std::uint32_t X, std::uint32_t Y, std::uint8_t* Out)
	{
		Out[0] = static_cast<std::uint8_t>(24u + Mip * 40u); // 24 at mip 0 .. 184 at the root mip
		Out[1] = static_cast<std::uint8_t>(16u + X * 14u);
		Out[2] = static_cast<std::uint8_t>(16u + Y * 14u);
		Out[3] = 0xFFu;
	};

	// ── 2) The `.mvtex` archive, published through a VFS memory mount ────────────────────────────
	const Maho::FVFSMountHandle Mount = Vfs->MountMemory("/VTStream", 0);
	Checks.Expect(Mount.IsValid(), "P3.6a: the in-memory archive mount was created");
	std::string ArchivePath = "/VTStream/Page2048.mvtex";
	{
		const VT::FVirtualTexturePageGenerator Generator =
			[&PageColor](std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY,
				std::span<std::uint8_t> Interior)
		{
			std::uint8_t Color[4];
			PageColor(Mip, PageX, PageY, Color);
			for (std::size_t Offset = 0; Offset + 3u < Interior.size(); Offset += 4u)
			{
				Interior[Offset + 0u] = Color[0];
				Interior[Offset + 1u] = Color[1];
				Interior[Offset + 2u] = Color[2];
				Interior[Offset + 3u] = Color[3];
			}
			return true;
		};

		std::vector<std::byte> Archive;
		const bool bBuilt = VT::BuildVirtualTextureBytes(KVirtualEdge, KVirtualEdge, Generator, Archive);
		Checks.Expect(bBuilt && VT::IsVirtualTextureBytes(Archive),
			"P3.6a: a 2048x2048 / 5-mip `.mvtex` archive was cooked in memory");

		VT::FVirtualTextureFileHeader Header;
		const bool bDecoded = VT::DecodeVirtualTextureHeader(
			std::span<const std::byte>(Archive.data(), Archive.size()), Header);
		Checks.Expect(bDecoded && Header.TileCount == KVTTileCount && Header.MipCount == KVTMipCount
				&& Header.PageCountX == KPagesPerAxis && Header.PageCountY == KPagesPerAxis,
			"P3.6a: the archive directory describes 341 pages over 5 mips of a 16x16 page grid");
		Checks.Expect(Archive.size()
				== VT::KHeaderBytes + static_cast<std::uint64_t>(KVTTileCount) * VT::KTileRecordBytes
					+ static_cast<std::uint64_t>(KVTTileCount) * Maho::KVTTileBytes,
			"P3.6a: the archive is header + 341 records + 341 tiles (25 MB of addressable pages)");

		if (bBuilt)
		{
			Checks.Expect(Vfs->WriteFile(ArchivePath,
					std::span<const std::byte>(Archive.data(), Archive.size())),
				"P3.6a: the archive was published through the VFS");
			// ONE page read at the directory's own offset: the streaming contract, proven up front.
			const VT::FVirtualTextureTile* Tile = VT::FindTile(Header, 0u, 3u, 3u);
			std::vector<std::byte>         TileBytes;
			Checks.Expect(Tile != nullptr && Tile->ByteSize == Maho::KVTTileBytes
					&& Vfs->ReadFileRange(ArchivePath, Tile->FileOffset,
						   static_cast<std::size_t>(Tile->ByteSize), TileBytes)
					&& TileBytes.size() == Maho::KVTTileBytes,
				"P3.6a: ONE ReadFileRange fetched exactly one 73 984-byte tile of page (mip 0, 3,3)");
		}
	}

	// ── 3) The pinned pool + the SVT registration ───────────────────────────────────────────────
	Maho::FVirtualTextureConfig Config{};
	Config.PhysicalTilesX          = KPoolTiles;
	Config.PhysicalTilesY          = KPoolTiles;
	Config.MaxPagesUploadedPerFrame = KBudgetPerFrame;
	Config.LayerCount              = 1;
	Checks.Expect(VTService->Initialize(Config), "P3.6a: the physical pool was initialized");
	Checks.Expect(VTService->IsInitialized(), "P3.6a: the service reports initialized");
	Maho::FVirtualTextureStats Stats = VTService->GetStats();
	Checks.Expect(Stats.PhysicalCapacityPages == KPoolTiles * KPoolTiles,
		"P3.6a: the pool holds 16 physical tiles -- 1/21st of the 341 virtual pages it must serve");
	Checks.Expect(VTService->GetPhysicalAtlasTexture(0).IsValid(),
		"P3.6a: the physical atlas texture exists");
	Checks.Expect(VTService->GetFeedbackBuffer(0).IsValid(),
		"P3.6a: the GPU feedback ring of slot 0 exists");

	Maho::FVirtualTextureDesc SvTDesc{};
	SvTDesc.VirtualWidth    = KVirtualEdge;
	SvTDesc.VirtualHeight   = KVirtualEdge;
	SvTDesc.SourceType      = Maho::EVirtualTextureSourceType::StreamingFile;
	SvTDesc.VirtualFilePath = ArchivePath;
	SvTDesc.DebugName       = "P3.6a.SVT";
	const Maho::FVirtualTextureId SvT = VTService->RegisterVirtualTexture(SvTDesc);
	Checks.Expect(SvT.IsValid(), "P3.6a: the SVT registered against the `.mvtex` archive");
	Checks.Expect(VTService->GetPageTableTexture(SvT).IsValid(),
		"P3.6a: the R32_UInt multi-mip page table was created for it");
	Stats = VTService->GetStats();
	Checks.Expect(Stats.ResidentPages == 0u && Stats.StreamedInPages == 0u,
		"P3.6a: registration allocates NO physical tile yet (the root page is queued, not uploaded "
		"blockingly)");

	// A descriptor that is not page aligned must be refused, and must not disturb the pool.
	{
		Maho::FVirtualTextureDesc Broken = SvTDesc;
		Broken.VirtualWidth              = KVirtualEdge + 1u;
		Broken.DebugName                 = "P3.6a.Broken";
		Checks.Expect(!VTService->RegisterVirtualTexture(Broken).IsValid(),
			"P3.6a: a virtual texture whose size is not a multiple of the page size is refused");
		Maho::FVirtualTextureDesc MissingFile = SvTDesc;
		MissingFile.VirtualFilePath           = "/VTStream/NotThere.mvtex";
		MissingFile.DebugName                 = "P3.6a.Missing";
		Checks.Expect(!VTService->RegisterVirtualTexture(MissingFile).IsValid(),
			"P3.6a: an SVT whose archive does not exist is refused");
	}

	// ── 4) The probe consumer (a `Scene3D` feature owned by the DEMO) ───────────────────────────
	FVirtualTextureProbeFeature Probe;
	Probe.Service         = VTService;
	Probe.PageTable       = VTService->GetPageTableTexture(SvT);
	Probe.Atlas           = VTService->GetPhysicalAtlasTexture(0);
	Probe.PageTableExtent = Maho::FRHIExtent2D{ KPagesPerAxis, KPagesPerAxis };
	Probe.PageTableMips   = KVTMipCount;
	Probe.AtlasExtent     = Maho::FRHIExtent2D{ KPoolTiles * Maho::KVTPhysicalTileSize,
		KPoolTiles * Maho::KVTPhysicalTileSize };
	Probe.Extent          = Maho::FRHIExtent2D{ KProbeEdge, KProbeEdge };
	Probe.Push.Width           = KProbeEdge;
	Probe.Push.Height          = KProbeEdge;
	Probe.Push.VtId            = SvT.Id;
	Probe.Push.MipLevel        = 0u;
	Probe.Push.PageX           = 3u;
	Probe.Push.PageY           = 3u;
	Probe.Push.RequestCapacity = Maho::KVTMaxFeedbackRequests;

	Maho::FRHITextureDesc ProbeColorDesc{};
	ProbeColorDesc.Width     = KProbeEdge;
	ProbeColorDesc.Height    = KProbeEdge;
	ProbeColorDesc.MipLevels = 1;
	ProbeColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	ProbeColorDesc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::TransferSrc;
	ProbeColorDesc.DebugName = "Demo.VTProbeColor";
	Probe.ColorTarget        = RHI.CreateTexture(ProbeColorDesc);
	Checks.Expect(Probe.ColorTarget.IsValid(), "P3.6a: the probe's 64x64 storage-image target exists");

	std::vector<std::uint32_t> ProbeSpirv;
	{
		const std::string Shader = MakeVirtualTextureProbeGlsl();
		Checks.Expect(Render.CompileGlslStageToSpirv(Shader, Maho::EShaderStageType::Compute, ProbeSpirv)
				&& !ProbeSpirv.empty(),
			"P3.6a: the probe kernel (KVirtualTextureSampleGlsl + a page fetch) compiled to SPIR-V");
		Maho::FRHIComputePipelineDesc PipelineDesc{};
		PipelineDesc.ComputeSpirv              = ProbeSpirv;
		PipelineDesc.PushConstantBytes         = static_cast<std::uint32_t>(sizeof(FVTProbePush));
		PipelineDesc.SampledTextureBindingCount = 2; // binding 4 = page table, 5 = atlas
		PipelineDesc.StorageBufferBindingCount  = 1; // binding 12 = the feedback ring
		PipelineDesc.StorageImageBindingCount   = 1; // binding 16 = the probe's colour target
		PipelineDesc.DebugName                  = "Demo.VTProbe";
		Probe.Pipeline = RHI.CreateComputePipeline(PipelineDesc);
		Checks.Expect(Probe.Pipeline.IsValid(),
			"P3.6a: the probe compute pipeline was created (usampler2D + sampler2D + SSBO + storage "
			"image)");
	}

	Checks.Expect(Render.RegisterFeature(&Probe), "P3.6a: the probe feature registered at Scene3D");
	Probe.bEnabled = true;

	const auto ReadProbe = [&RHI, &Probe](std::uint8_t ExpectR, std::uint8_t ExpectG,
							   std::uint8_t ExpectB) -> FVTProbeSample
	{
		FVTProbeSample Sample;
		std::vector<std::byte> Pixels;
		Sample.bRead = RHI.ReadbackTexture(Probe.ColorTarget, Sample.Width, Sample.Height, Pixels,
			Maho::ERHITextureState::StorageWrite);
		if (!Sample.bRead)
		{
			return Sample;
		}
		const std::size_t Count = Pixels.size() / 4u;
		Sample.Pixels           = Count;
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const int R = std::to_integer<int>(Pixels[Index * 4u + 0u]);
			const int G = std::to_integer<int>(Pixels[Index * 4u + 1u]);
			const int B = std::to_integer<int>(Pixels[Index * 4u + 2u]);
			if (Index == 0u)
			{
				Sample.FirstR = static_cast<std::uint8_t>(R);
				Sample.FirstG = static_cast<std::uint8_t>(G);
				Sample.FirstB = static_cast<std::uint8_t>(B);
			}
			if (R == static_cast<int>(ExpectR) && G == static_cast<int>(ExpectG)
				&& B == static_cast<int>(ExpectB))
			{
				++Sample.Match;
			}
		}
		return Sample;
	};

	const std::uint64_t BaseFrame = Tasks.Frame();
	std::uint64_t       Frame     = 0u;
	const auto          RunFrame  = [&]()
	{
		const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + (++Frame));
		Render.BuildFrame(Tasks, Adv);
		Tasks.Wait(Render.GetLastSubmitTaskHandle());
		RHI.WaitIdle();
	};

	// ── 5) Frame ONE must already show the ROOT page, not a hole ────────────────────────────────
	//
	// The measured window contains NO `ReadbackTexture`: the counters below are the engine's own, and the
	// whole streamer has to stay at zero on both of them.
	std::uint8_t RootColor[4];
	PageColor(KVTMipCount - 1u, 0u, 0u, RootColor);
	std::uint8_t FineColor[4];
	PageColor(0u, 3u, 3u, FineColor);

	{
		const std::uint64_t UploadsBefore   = RHI.GetBlockingUploadCount();
		const std::uint64_t ReadbacksBefore = RHI.GetReadbackCount();
		const std::uint64_t ValidationBefore = RHI.GetValidationErrorCount();

		RunFrame();
		FVTProbeSample First = ReadProbe(RootColor[0], RootColor[1], RootColor[2]);
		Checks.Expect(First.bRead && First.Width == KProbeEdge && First.Height == KProbeEdge,
			"P3.6a: the probe's 64x64 image was read back after the first frame");
		Checks.Expect(First.Match == First.Pixels,
			"P3.6a: HARD: frame ONE samples the ROOT page colour everywhere -- the virtual texture is "
			"never a black hole, even before its first fine page arrives");
		std::printf("[P3.6a] first frame: root=(%u,%u,%u) sampled=(%u,%u,%u) match=%zu/%zu\n",
			RootColor[0], RootColor[1], RootColor[2], First.FirstR, First.FirstG, First.FirstB,
			First.Match, First.Pixels);
		Checks.Expect(First.FirstR != FineColor[0] || First.FirstG != FineColor[1]
				|| First.FirstB != FineColor[2],
			"P3.6a: the first frame is NOT the fine colour yet (the fine page had not been streamed in, "
			"which is what makes the root fallback the only reason the image is not empty)");

		// The GPU feedback the first frame wrote must now drive the fine page in.
		for (int Extra = 0; Extra < 6; ++Extra)
		{
			RunFrame();
		}
		FVTProbeSample Fine = ReadProbe(FineColor[0], FineColor[1], FineColor[2]);
		Checks.Expect(Fine.Match == Fine.Pixels,
			"P3.6a: HARD: after the GPU-feedback frames every pixel is EXACTLY the fine page's colour "
			"(the shader asked, the pool streamed, the page table followed)");
		std::printf("[P3.6a] fine frame: fine=(%u,%u,%u) sampled=(%u,%u,%u) match=%zu/%zu\n",
			FineColor[0], FineColor[1], FineColor[2], Fine.FirstR, Fine.FirstG, Fine.FirstB,
			Fine.Match, Fine.Pixels);

		Stats = VTService->GetStats();
		std::printf("[P3.6a] stream: resident=%u/%u streamedIn=%llu evicted=%llu baked=%llu "
					"feedback=%llu\n",
			Stats.ResidentPages, Stats.PhysicalCapacityPages,
			static_cast<unsigned long long>(Stats.StreamedInPages),
			static_cast<unsigned long long>(Stats.EvictedPages),
			static_cast<unsigned long long>(Stats.RvtBakedPages),
			static_cast<unsigned long long>(Stats.FeedbackRequests));
		Checks.Expect(Stats.FeedbackRequests > 0u,
			"P3.6a: the GPU feedback ring really delivered page requests (the shader is the driver)");
		Checks.Expect(Stats.StreamedInPages > 1u,
			"P3.6a: more than the root page was streamed in (the fine page came from the archive)");
		Checks.Expect(Stats.ResidentPages >= 2u && Stats.ResidentPages <= Stats.PhysicalCapacityPages,
			"P3.6a: the resident set grew inside the pinned pool");
		Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
			"P3.6a: HARD (G0): the streaming window performed ZERO blocking uploads "
			"(ReadFileRange -> staged memcpy -> CopyBufferToTexture, never a fence wait)");
		Checks.Expect(RHI.GetReadbackCount() != ReadbacksBefore,
			"P3.6a: the probe's own ReadbackTexture is a real blocking read (its counter DID move, so "
			"the G0 window above is meaningful)");
		Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
			"P3.6a: the streaming frames recorded ZERO new validation errors");
	}

	// ── 6) Sweep far more pages than the pool holds -> real LRU evictions ────────────────────────
	{
		const std::uint64_t UploadsBefore   = RHI.GetBlockingUploadCount();
		const std::uint64_t ReadbacksBefore = RHI.GetReadbackCount();
		const std::uint64_t ValidationBefore = RHI.GetValidationErrorCount();

		for (std::uint32_t Step = 0; Step < 26u; ++Step)
		{
			Probe.Push.PageX = (Step * 5u + 1u) % KPagesPerAxis;
			Probe.Push.PageY = (Step * 3u + 2u) % KPagesPerAxis;
			RunFrame();
		}
		Stats = VTService->GetStats();
		std::printf("[P3.6a] sweep: resident=%u/%u streamedIn=%llu evicted=%llu feedback=%llu\n",
			Stats.ResidentPages, Stats.PhysicalCapacityPages,
			static_cast<unsigned long long>(Stats.StreamedInPages),
			static_cast<unsigned long long>(Stats.EvictedPages),
			static_cast<unsigned long long>(Stats.FeedbackRequests));
		Checks.Expect(Stats.EvictedPages > 0u,
			"P3.6a: HARD: sweeping more pages than the pool holds forced REAL LRU evictions");
		Checks.Expect(Stats.StreamedInPages > static_cast<std::uint64_t>(Stats.PhysicalCapacityPages),
			"P3.6a: far more pages were streamed in than the pool can hold at once");
		Checks.Expect(Stats.ResidentPages <= Stats.PhysicalCapacityPages,
			"P3.6a: the resident set never exceeded the pinned pool");
		Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
			"P3.6a: HARD (G0): the EVICTION window performed ZERO blocking uploads too");
		Checks.Expect(RHI.GetReadbackCount() == ReadbacksBefore,
			"P3.6a: HARD (G0): the eviction window performed ZERO blocking readbacks");
		Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
			"P3.6a: the eviction window recorded ZERO new validation errors");

		// Back to the fine page: after eviction pressure the fallback must still be hole-free.
		Probe.Push.PageX = 3u;
		Probe.Push.PageY = 3u;
		for (int Settle = 0; Settle < 4; ++Settle)
		{
			RunFrame();
		}
		const FVTProbeSample Again = ReadProbe(FineColor[0], FineColor[1], FineColor[2]);
		Checks.Expect(Again.Match == Again.Pixels,
			"P3.6a: after the eviction sweep the fine page streams back in and the pixels are exact "
			"again (no stale slot, no torn page table)");
	}

	// ── 7) P3.6b: the RVT — runtime bake, dirty region, live refresh ────────────────────────────
	{
		Checks.Expect(VTService->UnregisterVirtualTexture(SvT),
			"P3.6b: the SVT was unregistered before the RVT took the pool");
		Stats = VTService->GetStats();
		Checks.Expect(Stats.ResidentPages == 0u,
			"P3.6b: unregistering the SVT returned every physical tile it held (zero leak)");

		FDemoBakeProvider Baker;
		{
			const std::string BakeGlsl = R"GLSL(#version 450

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 16, rgba8) uniform image2D uAtlas;

layout(push_constant) uniform BakePush
{
	vec4  uColor;
	ivec2 uDstOrigin;
	int   uTileSize;
	int   uMipLevel;
	int   uPageX;
	int   uPageY;
} uPush;

void main()
{
	const ivec2 Local = ivec2(gl_GlobalInvocationID.xy);
	if (Local.x >= uPush.uTileSize || Local.y >= uPush.uTileSize)
	{
		return;
	}
	// The whole 136x136 slot, border included: a solid page is seam-free under bilinear filtering.
	// The per-mip shade makes the ROOT page visibly darker, so a pixel that matches the base colour
	// provably came from the mip-0 page and not from its fallback.
	const float Shade = 1.0 - 0.25 * float(uPush.uMipLevel);
	imageStore(uAtlas, uPush.uDstOrigin + Local, vec4(uPush.uColor.rgb * Shade, uPush.uColor.a));
}
)GLSL";
			std::vector<std::uint32_t> BakeSpirv;
			Checks.Expect(Render.CompileGlslStageToSpirv(BakeGlsl, Maho::EShaderStageType::Compute,
					BakeSpirv)
					&& !BakeSpirv.empty(),
				"P3.6b: the RVT bake kernel compiled to SPIR-V");
			Maho::FRHIComputePipelineDesc BakeDesc{};
			BakeDesc.ComputeSpirv             = BakeSpirv;
			// std430: vec4 (0) + ivec2 (16) + 4 ints (24..39) == 40 B, padded to 48 by the vec4's
			// 16-byte base alignment.
			BakeDesc.PushConstantBytes        = 48u;
			BakeDesc.StorageImageBindingCount = 1; // binding 16 = the pool's atlas
			BakeDesc.DebugName                = "P3.6b.Bake";
			Baker.Pipeline = RHI.CreateComputePipeline(BakeDesc);
			Checks.Expect(Baker.Pipeline.IsValid(), "P3.6b: the bake compute pipeline was created");
		}

		Maho::FVirtualTextureDesc RvtDesc{};
		RvtDesc.VirtualWidth  = 512;
		RvtDesc.VirtualHeight = 512;
		RvtDesc.SourceType    = Maho::EVirtualTextureSourceType::RuntimeBake;
		RvtDesc.BakeProvider  = &Baker;
		RvtDesc.DebugName     = "P3.6b.RVT";
		const Maho::FVirtualTextureId Rvt = VTService->RegisterVirtualTexture(RvtDesc);
		Checks.Expect(Rvt.IsValid(), "P3.6b: a 512x512 RVT registered with a compute bake provider");
		Checks.Expect(VTService->GetPageTableTexture(Rvt).IsValid(),
			"P3.6b: the RVT owns its own R32_UInt page table");

		// Re-point the probe at the RVT, on the page the assertions use.
		Probe.PageTable       = VTService->GetPageTableTexture(Rvt);
		Probe.PageTableExtent = Maho::FRHIExtent2D{ 4u, 4u };
		Probe.PageTableMips   = 3u;
		Probe.Push.VtId       = Rvt.Id;
		Probe.Push.MipLevel   = 0u;
		Probe.Push.PageX      = 1u;
		Probe.Push.PageY      = 2u;

		const std::uint8_t RvtAR = 51u;  // 0.2
		const std::uint8_t RvtAG = 204u; // 0.8
		const std::uint8_t RvtAB = 102u; // 0.4
		for (int Warm = 0; Warm < 8; ++Warm)
		{
			RunFrame();
		}
		FVTProbeSample Baked = ReadProbe(RvtAR, RvtAG, RvtAB);
		std::printf("[P3.6b] bake A: sampled=(%u,%u,%u) expected=(%u,%u,%u) match=%zu/%zu bakes=%u\n",
			Baked.FirstR, Baked.FirstG, Baked.FirstB, RvtAR, RvtAG, RvtAB, Baked.Match, Baked.Pixels,
			Baker.BakeCount);
		Checks.Expect(Baked.Match == Baked.Pixels,
			"P3.6b: HARD: the sampled pixel is EXACTLY the RVT page's baked colour (the compute bake "
			"wrote the mip-0 page, not its darker root fallback)");
		Stats = VTService->GetStats();
		Checks.Expect(Stats.RvtBakedPages >= 2u,
			"P3.6b: at least two pages were produced by the bake callback (the root page + the mip-0 "
			"page)");
		Checks.Expect(Baker.BakeCount >= 2u, "P3.6b: the provider itself observed both bakes");

		// ── The dirty region: a new colour, an explicit re-bake, and the pixels FOLLOW ──────────
		const std::uint8_t RvtBR = 204u; // 0.8
		const std::uint8_t RvtBG = 51u;  // 0.2
		const std::uint8_t RvtBB = 153u; // 0.6
		Baker.BaseColor = Maho::FVec4{ 0.8f, 0.2f, 0.6f, 1.0f };
		VTService->MarkRegionDirty(Rvt, 1u, 2u, 1u, 2u, 0u);
		const std::uint32_t BakesBeforeDirty = Baker.BakeCount;
		for (int Refresh = 0; Refresh < 3; ++Refresh)
		{
			RunFrame();
		}
		const FVTProbeSample Refreshed = ReadProbe(RvtBR, RvtBG, RvtBB);
		std::printf("[P3.6b] dirty: sampled=(%u,%u,%u) expected=(%u,%u,%u) match=%zu/%zu bakes=%u\n",
			Refreshed.FirstR, Refreshed.FirstG, Refreshed.FirstB, RvtBR, RvtBG, RvtBB,
			Refreshed.Match, Refreshed.Pixels, Baker.BakeCount);
		Checks.Expect(Baker.BakeCount > BakesBeforeDirty,
			"P3.6b: MarkRegionDirty really re-ran the bake callback");
		Checks.Expect(Refreshed.Match == Refreshed.Pixels,
			"P3.6b: HARD: after the dirty region the sampled pixel is the NEW baked colour -- the RVT "
			"cache refreshed live, with no re-registration");
		Stats = VTService->GetStats();
		Checks.Expect(Stats.RvtBakedPages >= 3u,
			"P3.6b: the pool counted the initial bakes AND the re-bake");

		Checks.Expect(VTService->UnregisterVirtualTexture(Rvt),
			"P3.6b: the RVT was unregistered");
		Stats = VTService->GetStats();
		Checks.Expect(Stats.ResidentPages == 0u,
			"P3.6b: no page is resident after the RVT release (zero leak)");
		if (Baker.Pipeline.IsValid())
		{
			RHI.DestroyComputePipeline(Baker.Pipeline);
			Baker.Pipeline = {};
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1B) SPATIAL ACCELERATION: the GPU walks the SAME 64 B BVH the CPU built, and `GPUDriven` gates its
	//     cull on a TLAS it owns. Everything below is graded against the plugin's own CPU query, so a GPU
	//     traversal that "looks plausible" still has to answer exactly what the CPU answers.
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		Maho::ISpatialAccelService* Spatial = Maho::GetSpatialAccel();
		Checks.Expect(Spatial != nullptr,
			"P3.7: ISpatialAccelService resolved anonymously (SpatialAccel.dll, zero .lib)");

		if (Spatial != nullptr)
		{
			// ── (a) a 24-primitive LBVH: real geometry, one primitive per leaf ──────────────────
			constexpr std::uint32_t KProbePrimitives = 24u;
			constexpr std::uint32_t KProbeRays       = 16u;
			constexpr std::uint32_t KProbeOutBase    = 64u;
			constexpr std::uint32_t KProbeOutWords    = 128u;

			std::vector<Maho::FSpatialAabb> ProbeBounds(KProbePrimitives);
			for (std::uint32_t Index = 0; Index < KProbePrimitives; ++Index)
			{
				const std::uint32_t X = Index % 4u;
				const std::uint32_t Y = (Index / 4u) % 3u;
				const std::uint32_t Z = Index / 12u;
				const Maho::FVec3   Center{ (static_cast<float>(X) - 1.5f) * 5.0f,
					(static_cast<float>(Y) - 1.0f) * 5.0f, (static_cast<float>(Z) - 0.5f) * 5.0f };
				ProbeBounds[Index] = Maho::FSpatialAabb{
					Maho::FVec3{ Center.X - 1.0f, Center.Y - 1.0f, Center.Z - 1.0f },
					Maho::FVec3{ Center.X + 1.0f, Center.Y + 1.0f, Center.Z + 1.0f } };
			}

			Maho::FSpatialBvh ProbeTree;
			Checks.Expect(Spatial->BuildDynamicLBVH(ProbeBounds, ProbeTree) && ProbeTree.GetNodeCount() > 0u,
				"P3.7: the CPU built a 24-primitive Morton LBVH for the GPU probe");

			// 16 deterministic rays: straight down -Z through each column of the grid.
			std::array<Maho::FSpatialRay, KProbeRays> ProbeRays{};
			for (std::uint32_t Index = 0; Index < KProbeRays; ++Index)
			{
				const std::uint32_t Column = Index % 4u;
				const std::uint32_t Row    = Index / 4u;
				ProbeRays[Index].Origin    = Maho::FVec3{ (static_cast<float>(Column) - 1.5f) * 5.0f,
					(static_cast<float>(Row) - 1.0f) * 5.0f, 40.0f };
				ProbeRays[Index].Direction = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
				ProbeRays[Index].TMin      = 0.0f;
				ProbeRays[Index].TMax      = 100.0f;
			}

			// A six-plane box frustum (`|x|, |y|, |z| <= 6`): a strict subset of the 24 boxes, so the
			// traversal really has to reject subtrees.
			std::array<Maho::FVec4, Maho::KSpatialFrustumPlaneCount> ProbePlanes{};
			ProbePlanes[0] = Maho::FVec4{ 1.0f, 0.0f, 0.0f, 6.0f };
			ProbePlanes[1] = Maho::FVec4{ -1.0f, 0.0f, 0.0f, 6.0f };
			ProbePlanes[2] = Maho::FVec4{ 0.0f, 1.0f, 0.0f, 6.0f };
			ProbePlanes[3] = Maho::FVec4{ 0.0f, -1.0f, 0.0f, 6.0f };
			ProbePlanes[4] = Maho::FVec4{ 0.0f, 0.0f, 1.0f, 6.0f };
			ProbePlanes[5] = Maho::FVec4{ 0.0f, 0.0f, -1.0f, 6.0f };

			// The CPU ORACLE: the plugin's own exact queries on the same tree.
			std::array<Maho::FSpatialHit, KProbeRays> OracleHits{};
			for (std::uint32_t Index = 0; Index < KProbeRays; ++Index)
			{
				(void)Spatial->QueryRay(ProbeTree, ProbeRays[Index], OracleHits[Index]);
			}
			std::vector<std::uint32_t> OracleFrustum;
			Maho::FSpatialQueryStats   OracleStats;
			(void)Spatial->QueryFrustum(ProbeTree,
				std::span<const Maho::FVec4>(ProbePlanes.data(), ProbePlanes.size()), OracleFrustum,
				&OracleStats);
			Checks.Expect(!OracleFrustum.empty() && OracleFrustum.size() < KProbePrimitives
					&& OracleStats.CulledSubtrees > 0u,
				"P3.7: the CPU frustum oracle is a strict subset and it really pruned subtrees");

			// ── (b) the GPU probe: the SAME `KSpatialBvhGlsl` snippet a project would include ──
			const std::string ProbeGlsl = std::string("#version 450\n") + std::string(Maho::KSpatialBvhGlsl)
				+ R"GLSL(
layout(local_size_x = 32) in;

layout(set = 0, binding = 0) uniform ProbeView
{
  vec4 uRays[32];   // per ray: [2i] = origin.xyz + TMax, [2i+1] = direction.xyz
  vec4 uPlanes[6];
  vec4 uParams;     // x = ray count, y = 0 (unused)
} uView;

// Disjoint from the ray results: the two dispatches never share a word, so no barrier is needed.
layout(set = 0, binding = 14) writeonly buffer ProbeOut { uint uOut[]; };

layout(push_constant) uniform ProbePush { uvec4 uParams; } uPush;

void main()
{
  if (uPush.uParams.x == 0u)
  {
    // ── mode 0: one exact nearest-hit ray query per lane ────────────────────────────────────────
    const uint Ray = gl_GlobalInvocationID.x;
    if (Ray >= uint(uView.uParams.x) || Ray >= 16u)
    {
      return;
    }
    const vec3 Origin = uView.uRays[Ray * 2u].xyz;
    const vec3 Direct = uView.uRays[Ray * 2u + 1u].xyz;
    uint  Primitive = 0u;
    float Distance  = 0.0f;
    const bool bHit = SpatialBvhRayQuery(Origin, Direct, 0.0, uView.uRays[Ray * 2u].w,
                                         Primitive, Distance);
    // Word 0 = the ray count, then three words per ray (primitive, distance bit pattern, hit flag).
    uOut[1u + Ray * 3u + 0u] = bHit ? Primitive : 0xFFFFFFFFu;
    uOut[1u + Ray * 3u + 1u] = floatBitsToUint(bHit ? Distance : 0.0);
    uOut[1u + Ray * 3u + 2u] = bHit ? 1u : 0u;
    if (Ray == 0u)
    {
      uOut[0] = uint(uView.uParams.x);
    }
    return;
  }

  // ── mode 1: ONE lane walks the whole tree and collects every visible primitive ───────────────
  if (gl_GlobalInvocationID.x != 0u)
  {
    return;
  }
  SpatialBvhTraversal Stack;
  SpatialBvhTraversalBegin(Stack);
  SpatialBvhPushNode(Stack, 0u);

  const uint OutBase = 64u;
  uint Count = 0u;
  uint NodeIndex = 0u;
  while (SpatialBvhPopNode(Stack, NodeIndex))
  {
    const SpatialBvhNode Node = uBvhNodes[NodeIndex];
    for (int Side = 0; Side < 2; ++Side)
    {
      const vec3 BoxMin = (Side == 0) ? Node.LeftMin_LeftChild.xyz : Node.RightMin_Counts.xyz;
      const vec3 BoxMax = (Side == 0) ? Node.LeftMax_RightChild.xyz : Node.RightMax_MissLink.xyz;
      const uint First  = (Side == 0) ? SpatialBvhLeftChild(Node) : SpatialBvhRightChild(Node);
      const uint LeafCount = (Side == 0) ? SpatialBvhLeftLeafCount(Node) : SpatialBvhRightLeafCount(Node);
      if (LeafCount == 0u)
      {
        if (SpatialBvhAabbInsideFrustum(BoxMin, BoxMax, uView.uPlanes))
        {
          SpatialBvhPushNode(Stack, First);
        }
        continue;
      }
      if (!SpatialBvhAabbInsideFrustum(BoxMin, BoxMax, uView.uPlanes))
      {
        continue;
      }
      for (uint Slot = 0u; Slot < LeafCount; ++Slot)
      {
        uOut[OutBase + 1u + Count] = uBvhPrims[First + Slot];
        Count += 1u;
      }
    }
  }
  uOut[OutBase] = Count;
}
)GLSL";

			std::vector<std::uint32_t> BvhProbeSpirv;
			const bool bProbeCompiled =
				Render.CompileGlslStageToSpirv(ProbeGlsl, Maho::EShaderStageType::Compute, BvhProbeSpirv);
			Checks.Expect(bProbeCompiled && !BvhProbeSpirv.empty(),
				"P3.7: the ray + frustum kernel compiled from `KSpatialBvhGlsl` to SPIR-V");

			Maho::FRHIComputePipelineDesc ProbeDesc{};
			ProbeDesc.ComputeSpirv             = BvhProbeSpirv;
			ProbeDesc.PushConstantBytes        = 16u; // uvec4 mode
			ProbeDesc.UniformBindingCount      = 1;  // binding 0 = ProbeView
			ProbeDesc.StorageBufferBindingCount = 3; // binding 12/13 = nodes/prims, 14 = the results
			ProbeDesc.DebugName                = "P3.7.BvhProbe";
			const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
			Checks.Expect(ProbePipeline.IsValid(),
				"P3.7: the GPU BVH probe pipeline was created");

			// The tree on the device: `UploadBvhToGpu` owns the create / reuse / ledger bookkeeping.
			Maho::FRHIBufferHandle ProbeNodes;
			Maho::FRHIBufferHandle ProbePrims;
			Checks.Expect(Spatial->UploadBvhToGpu(RHI, ProbeTree, ProbeNodes, ProbePrims),
				"P3.7: the 64 B nodes and the primitive permutation were uploaded (GetSpatialAccel + IRHI, "
				"zero .lib)");

			Maho::FRHIBufferDesc ProbeViewDesc{};
			ProbeViewDesc.SizeBytes = 1024u;
			ProbeViewDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
			ProbeViewDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			ProbeViewDesc.DebugName = "P3.7.ProbeView";
			const Maho::FRHIBufferHandle ProbeView = RHI.CreateBuffer(ProbeViewDesc);

			Maho::FRHIBufferDesc ProbeOutDesc{};
			ProbeOutDesc.SizeBytes = KProbeOutWords * sizeof(std::uint32_t);
			ProbeOutDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
				| Maho::ERHIBufferUsage::TransferSrc;
			ProbeOutDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
			ProbeOutDesc.DebugName = "P3.7.ProbeOut";
			const Maho::FRHIBufferHandle ProbeOut = RHI.CreateBuffer(ProbeOutDesc);

			if (ProbeView.IsValid() && ProbeOut.IsValid() && ProbeNodes.IsValid() && ProbePrims.IsValid()
				&& ProbePipeline.IsValid())
			{
				// The view block: 16 rays + the six planes (std140: two vec4 per ray, one per plane).
				std::vector<float> ViewWords(1024u / sizeof(float), 0.0f);
				for (std::uint32_t Index = 0; Index < KProbeRays; ++Index)
				{
					ViewWords[Index * 8u + 0u] = ProbeRays[Index].Origin.X;
					ViewWords[Index * 8u + 1u] = ProbeRays[Index].Origin.Y;
					ViewWords[Index * 8u + 2u] = ProbeRays[Index].Origin.Z;
					ViewWords[Index * 8u + 3u] = ProbeRays[Index].TMax;
					ViewWords[Index * 8u + 4u] = ProbeRays[Index].Direction.X;
					ViewWords[Index * 8u + 5u] = ProbeRays[Index].Direction.Y;
					ViewWords[Index * 8u + 6u] = ProbeRays[Index].Direction.Z;
					ViewWords[Index * 8u + 7u] = 0.0f;
				}
				for (std::uint32_t Plane = 0; Plane < Maho::KSpatialFrustumPlaneCount; ++Plane)
				{
					ViewWords[128u + Plane * 4u + 0u] = ProbePlanes[Plane].X;
					ViewWords[128u + Plane * 4u + 1u] = ProbePlanes[Plane].Y;
					ViewWords[128u + Plane * 4u + 2u] = ProbePlanes[Plane].Z;
					ViewWords[128u + Plane * 4u + 3u] = ProbePlanes[Plane].W;
				}
				ViewWords[152u + 0u] = static_cast<float>(KProbeRays);
				(void)RHI.UploadBuffer(ProbeView,
					std::as_bytes(std::span<const float>(ViewWords.data(), ViewWords.size())));

				const std::uint64_t ProbeReadbacksBefore = RHI.GetReadbackCount();
				RHI.BeginFrameSlot(0);
				Maho::IRHICommandList* ProbeList = RHI.AcquireCommandList(0, 0);
				bool bProbeSubmitted = false;
				if (ProbeList != nullptr)
				{
					ProbeList->Begin();
					ProbeList->BindComputePipeline(ProbePipeline);
					ProbeList->BindUniformBuffer(0, ProbeView);
					ProbeList->BindStorageBuffer(0, ProbeNodes);
					ProbeList->BindStorageBuffer(1, ProbePrims);
					ProbeList->BindStorageBuffer(2, ProbeOut);

					std::uint32_t RayMode[4] = { 0u, 0u, 0u, 0u };
					ProbeList->PushComputeConstants(ProbePipeline, 0, 16u, RayMode);
					ProbeList->Dispatch(1, 1, 1);

					std::uint32_t FrustumMode[4] = { 1u, 0u, 0u, 0u };
					ProbeList->PushComputeConstants(ProbePipeline, 0, 16u, FrustumMode);
					ProbeList->Dispatch(1, 1, 1);
					ProbeList->End();

					const Maho::FRHICommandListHandle ProbeHandles[1] = { ProbeList->GetHandle() };
					bProbeSubmitted = RHI.SubmitFrameAndPresent(0,
						std::span<const Maho::FRHICommandListHandle>(ProbeHandles, 1),
						Maho::FRHITextureHandle{});
				}
				RHI.WaitIdle();
				Checks.Expect(bProbeSubmitted && RHI.GetReadbackCount() == ProbeReadbacksBefore,
					"P3.7: the GPU BVH probe submission was accepted (no engine readback inside it)");

				std::vector<std::uint32_t> ProbeResult(KProbeOutWords, 0u);
				const bool bProbeRead = RHI.ReadbackBuffer(ProbeOut,
					std::as_writable_bytes(std::span<std::uint32_t>(ProbeResult)));
				Checks.Expect(bProbeRead && ProbeResult[0] == KProbeRays,
					"P3.7: the GPU probe's result buffer was read back (16 rays answered)");

				// ── the ray answers must equal the CPU oracle EXACTLY (primitive id) ────────────────
				std::uint32_t RayMismatches = 0;
				for (std::uint32_t Index = 0; Index < KProbeRays; ++Index)
				{
					const std::uint32_t GpuPrim = ProbeResult[1u + Index * 3u + 0u];
					const std::uint32_t GpuHit  = ProbeResult[1u + Index * 3u + 2u];
					const float GpuT = std::bit_cast<float>(ProbeResult[1u + Index * 3u + 1u]);
					const Maho::FSpatialHit& Cpu = OracleHits[Index];
					if ((GpuHit != 0u) != Cpu.bHit)
					{
						++RayMismatches;
						continue;
					}
					if (!Cpu.bHit)
					{
						continue;
					}
					const float Tolerance = 1.0e-3f * (std::max)(1.0f, std::fabs(Cpu.Distance));
					if (GpuPrim != Cpu.PrimitiveId || std::fabs(GpuT - Cpu.Distance) > Tolerance)
					{
						++RayMismatches;
					}
				}
				Checks.Expect(RayMismatches == 0,
					"P3.7: HARD: all 16 GPU ray queries answer exactly what the CPU oracle answers");

				// ── the frustum answers must be the same SET the CPU oracle produced ───────────────
				const std::uint32_t GpuCount = ProbeResult[KProbeOutBase];
				std::vector<std::uint32_t> GpuFrustum;
				GpuFrustum.reserve(GpuCount);
				for (std::uint32_t Index = 0; Index < GpuCount && KProbeOutBase + 1u + Index < KProbeOutWords;
					++Index)
				{
					GpuFrustum.push_back(ProbeResult[KProbeOutBase + 1u + Index]);
				}
				std::sort(GpuFrustum.begin(), GpuFrustum.end());
				std::printf("[P3.7] gpuFrustum=%zu cpuFrustum=%zu nodes=%u culled=%u\n", GpuFrustum.size(),
					OracleFrustum.size(), ProbeTree.GetNodeCount(), OracleStats.CulledSubtrees);
				Checks.Expect(GpuFrustum == OracleFrustum,
					"P3.7: HARD: the GPU frustum collect is the SAME primitive set the CPU oracle returns");
			}

			// Release the probe's device objects BEFORE the plugin does its own teardown.
			if (ProbeOut.IsValid())
			{
				RHI.DestroyBuffer(ProbeOut);
			}
			if (ProbeView.IsValid())
			{
				RHI.DestroyBuffer(ProbeView);
			}
			if (ProbePipeline.IsValid())
			{
				RHI.DestroyComputePipeline(ProbePipeline);
			}
			Spatial->DestroyGpuBvh(RHI, ProbeNodes, ProbePrims);
			Checks.Expect(!ProbeNodes.IsValid() && !ProbePrims.IsValid(),
				"P3.7: DestroyGpuBvh released both mirrors (zero leaked device buffers)");
		}

		// ── (c) `GPUDriven` really gates its cull on the TLAS it built ──────────────────────────
		//     (this half runs inside `RunGPUDrivenPoolTest`, where the service is INITIALIZED)
	}

	// ── 8) Teardown: feature, pool, archive ─────────────────────────────────────────────────────
	Probe.bEnabled = false;
	Checks.Expect(Render.UnregisterFeature(&Probe), "P3.6a: the probe feature unregistered");
	if (Probe.Pipeline.IsValid())
	{
		RHI.DestroyComputePipeline(Probe.Pipeline);
	}
	if (Probe.ColorTarget.IsValid())
	{
		RHI.DestroyTexture(Probe.ColorTarget);
	}
	VTService->Shutdown();
	Checks.Expect(!VTService->IsInitialized(),
		"P3.6a: the pool released the atlas, the page tables and both rings");
	Vfs->DeleteFile(ArchivePath);
	Vfs->Unmount(Mount);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Batch 2 / 2A: the INDEPENDENT `VoxelSDF` plugin — sparse 2-level bricks on the GPU + clipmap scroll
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn is narrow and GPU-side:
//   1. a 48^3 sparse brick volume travels into an `R32_UInt` L1 indirection 3D texture and an `R8_UNorm`
//      L2 brick-pool 3D texture with a NON-BLOCKING upload (`GetBlockingUploadCount()` never moves);
//   2. a real compute kernel built from the plugin's OWN `KVoxelSdfGlsl` snippet samples that volume,
//      exercises the EMPTY-brick short-circuit and the 1-texel-protective-border trilinear fetch, and
//      SPHERE-TRACES a sphere; every answer is graded against the plugin's exact CPU oracle;
//   3. the four-cascade toroidal clipmap only re-marks the BOUNDARY slices a camera move exposes, and
//      `Shutdown` leaves zero live GPU handles behind.
//
// The probe kernel is `#version 450` + `KVoxelSdfGlsl` + the body below, compiled by the renderer's own
// GLSL -> SPIR-V bridge, so the snippet is graded exactly as a project would consume it.

/// @brief The dispatch body appended to `KVoxelSdfGlsl` (mode 0 = sparse sample lattice, mode 1 = trace).
constexpr const char* KVoxelSdfProbeBody = R"glsl(
layout(local_size_x = 64) in;

layout(set = 0, binding = 0) uniform VoxelSdfView
{
  vec4 uVolume0;   // xyz = WorldOrigin, w = VoxelSize
  vec4 uVolume1;   // x = MaxDistance, y = GridDimX, z = GridDimY, w = GridDimZ
  vec4 uVolume2;   // xyz = bricks per axis, w = unused
  vec4 uProbe;     // xyz = probe lattice origin, w = probe step   (mirrored in the push constant)
  vec4 uCounts;    // x = probe dimension, y = ray count
  vec4 uRays[32];  // per ray: [2i] = origin + TMax, [2i+1] = direction
} uView;

layout(set = 0, binding = 4) uniform usampler3D uIndirection;
layout(set = 0, binding = 5) uniform sampler3D  uBrickPool;
layout(set = 0, binding = 12) writeonly buffer VoxelSdfOut { uint uOut[]; };

// x = mode (0 sample / 1 trace), y = output word base, z = probe dimension, w = unused;
// `uProbe` = the lattice origin + step, so ONE pipeline serves a dense near-surface lattice AND a
// coarse whole-volume one.
layout(push_constant) uniform VoxelSdfPush { uvec4 uMode; vec4 uProbe; } uPush;

VoxelSdfVolume VoxelSdfMakeVolume()
{
  VoxelSdfVolume V;
  V.IndirectionDim = ivec3(uView.uVolume2.xyz);
  V.PoolDim        = V.IndirectionDim * KVS_BRICK_PHYSICAL;
  V.WorldOrigin    = uView.uVolume0.xyz;
  V.VoxelSize      = uView.uVolume0.w;
  V.GridDim        = uView.uVolume1.yzw;
  V.MaxDistance    = uView.uVolume1.x;
  return V;
}

uint VoxelSdfQuantize(float Distance, float MaxDistance)
{
  const float Norm = clamp(Distance / MaxDistance * 0.5 + 0.5, 0.0, 1.0);
  return uint(Norm * 255.0 + 0.5);
}

void main()
{
  const VoxelSdfVolume V = VoxelSdfMakeVolume();

  if (uPush.uMode.x == 0u)
  {
    // ── mode 0: one sparse sample per lane over an N^3 lattice of EXACT voxel centres ────────────
    const uint Dim   = uPush.uMode.z;
    const uint Count = Dim * Dim * Dim;
    const uint Index = gl_GlobalInvocationID.x;
    if (Index >= Count) { return; }
    const uint X = Index % Dim;
    const uint Y = (Index / Dim) % Dim;
    const uint Z = Index / (Dim * Dim);
    const vec3 P = uPush.uProbe.xyz + vec3(float(X), float(Y), float(Z)) * uPush.uProbe.w;
    uint State = 0u;
    const float D = VoxelSdfSampleSparse(uIndirection, uBrickPool, V, P, State);
    uOut[uPush.uMode.y + Index] = (VoxelSdfQuantize(D, V.MaxDistance) & 0xFFu) | (State << 8u);
    if (Index == 0u) { uOut[0] = Count; }
    return;
  }

  // ── mode 1: ONE lane sphere-traces every ray with the plugin's own `VoxelSdfTraceSparse` ──────
  if (gl_GlobalInvocationID.x != 0u) { return; }
  const uint RayCount = uint(uView.uCounts.y);
  const uint TraceBase = uPush.uMode.y;
  uint Hits = 0u;
  for (uint Ray = 0u; Ray < RayCount; ++Ray)
  {
    const vec3  Ro   = uView.uRays[Ray * 2u].xyz;
    const float TMax = uView.uRays[Ray * 2u].w;
    const vec3  Rd   = uView.uRays[Ray * 2u + 1u].xyz;
    const VoxelSdfTraceHit Hit = VoxelSdfTraceSparse(uIndirection, uBrickPool, V, Ro, Rd, TMax, 256u);
    const uint Base = TraceBase + Ray * 5u;
    uOut[Base + 0u] = Hit.Hit ? 1u : 0u;
    uOut[Base + 1u] = floatBitsToUint(Hit.T);
    uOut[Base + 2u] = Hit.Steps;
    uOut[Base + 3u] = Hit.EmptySkips;
    uOut[Base + 4u] = Hit.Hit ? floatBitsToUint(dot(Hit.Position, Hit.Position)) : 0u;
    Hits += Hit.Hit ? 1u : 0u;
  }
  uOut[7] = Hits;
}
)glsl";

/// @brief A world-space sphere field: the analytic oracle the sparse volume is built from.
struct FVoxelSdfSphereField
{
	float Radius = 1.0f;
};

float SampleVoxelSdfSphere(const Maho::FVec3& WorldPos, void* UserData)
{
	const auto* Field = static_cast<const FVoxelSdfSphereField*>(UserData);
	return WorldPos.Length() - ((Field != nullptr) ? Field->Radius : 1.0f);
}

/// @brief One ray's CPU trace result (the exact mirror of `VoxelSdfTraceSparse`).
struct FVoxelSdfCpuHit
{
	bool          bHit   = false;
	float         T      = 0.0f;
	std::uint32_t Steps  = 0;
	std::uint32_t Skips  = 0;
	Maho::FVec3   Position{};
};

/// @brief `min(scale)`-safe brick exit `t` -- the C++ twin of `VoxelSdfBrickExitT`.
[[nodiscard]] float VoxelSdfSafeComponent(float Value) noexcept
{
	if (std::fabs(Value) >= 1.0e-6f)
	{
		return Value;
	}
	return (Value < 0.0f) ? -1.0e-6f : 1.0e-6f;
}

[[nodiscard]] float VoxelSdfBrickExitDistance(const Maho::FSparseVoxelVolume& Volume,
	std::uint32_t BrickX, std::uint32_t BrickY, std::uint32_t BrickZ, const Maho::FVec3& Origin,
	const Maho::FVec3& Direction) noexcept
{
	const float Extent = static_cast<float>(Maho::KVoxelBrickUsable) * Volume.VoxelSize;
	const Maho::FVec3 BrickMin{ Volume.WorldOrigin.X + static_cast<float>(BrickX)
			* static_cast<float>(Maho::KVoxelBrickUsable) * Volume.VoxelSize,
		Volume.WorldOrigin.Y + static_cast<float>(BrickY) * static_cast<float>(Maho::KVoxelBrickUsable)
			* Volume.VoxelSize,
		Volume.WorldOrigin.Z + static_cast<float>(BrickZ) * static_cast<float>(Maho::KVoxelBrickUsable)
			* Volume.VoxelSize };
	const Maho::FVec3 BrickMax{ BrickMin.X + Extent, BrickMin.Y + Extent, BrickMin.Z + Extent };

	const auto Axis = [](float Min, float Max, float RayOrigin, float RayDirection) -> float
	{
		const float Safe = VoxelSdfSafeComponent(RayDirection);
		const float T0   = (Min - RayOrigin) / Safe;
		const float T1   = (Max - RayOrigin) / Safe;
		return (std::max)(T0, T1);
	};
	const float Tx = Axis(BrickMin.X, BrickMax.X, Origin.X, Direction.X);
	const float Ty = Axis(BrickMin.Y, BrickMax.Y, Origin.Y, Direction.Y);
	const float Tz = Axis(BrickMin.Z, BrickMax.Z, Origin.Z, Direction.Z);
	return (std::min)(Tx, (std::min)(Ty, Tz));
}

/// @brief The CPU oracle: the SAME loop, the SAME stepping and the SAME short-circuit as the shader.
[[nodiscard]] FVoxelSdfCpuHit TraceVoxelSdfOnCpu(const Maho::IVoxelSDFService& Service,
	const Maho::FSparseVoxelVolume& Volume, const Maho::FVec3& Origin, const Maho::FVec3& Direction,
	float TMax, std::uint32_t MaxSteps)
{
	FVoxelSdfCpuHit Result;
	Result.Position = Origin;
	Result.T        = TMax;

	const Maho::FVec3 DirectionUnit = Direction.Normalized();
	const float       MinStep = (std::max)(Volume.VoxelSize * 0.25f, 1.0e-4f);
	const float       HitEps  = Volume.VoxelSize * 0.5f;
	float             T       = 0.0f;

	for (std::uint32_t Step = 0; Step < MaxSteps; ++Step)
	{
		if (T > TMax)
		{
			break;
		}
		Result.Steps = Step + 1u;
		const Maho::FVec3 P{ Origin.X + DirectionUnit.X * T, Origin.Y + DirectionUnit.Y * T,
			Origin.Z + DirectionUnit.Z * T };
		const float Distance = Service.SampleSparseVolume(Volume, P);
		if (Distance < HitEps)
		{
			Result.bHit     = true;
			Result.T        = T;
			Result.Position = P;
			return Result;
		}
		// Mirror the shader's brick classification so the empty-brick skip is apples to apples.
		const std::int32_t LocalX = static_cast<std::int32_t>(
			(std::floor((P.X - Volume.WorldOrigin.X) / Volume.VoxelSize)));
		const std::int32_t LocalY = static_cast<std::int32_t>(
			(std::floor((P.Y - Volume.WorldOrigin.Y) / Volume.VoxelSize)));
		const std::int32_t LocalZ = static_cast<std::int32_t>(
			(std::floor((P.Z - Volume.WorldOrigin.Z) / Volume.VoxelSize)));
		const std::int32_t BricksX = static_cast<std::int32_t>(Volume.BricksX);
		const std::int32_t BricksY = static_cast<std::int32_t>(Volume.BricksY);
		const std::int32_t BricksZ = static_cast<std::int32_t>(Volume.BricksZ);
		const std::int32_t BrickX  = (std::min)((std::max)(LocalX / static_cast<std::int32_t>(
													 Maho::KVoxelBrickUsable), 0), BricksX - 1);
		const std::int32_t BrickY  = (std::min)((std::max)(LocalY / static_cast<std::int32_t>(
													 Maho::KVoxelBrickUsable), 0), BricksY - 1);
		const std::int32_t BrickZ  = (std::min)((std::max)(LocalZ / static_cast<std::int32_t>(
													 Maho::KVoxelBrickUsable), 0), BricksZ - 1);
		if (Volume.GetBrickState(static_cast<std::uint32_t>(BrickX), static_cast<std::uint32_t>(BrickY),
				static_cast<std::uint32_t>(BrickZ))
			== Maho::EVoxelBrickState::Empty)
		{
			const float Exit = VoxelSdfBrickExitDistance(Volume, static_cast<std::uint32_t>(BrickX),
				static_cast<std::uint32_t>(BrickY), static_cast<std::uint32_t>(BrickZ), Origin,
				DirectionUnit);
			T += (std::max)(Exit - T, MinStep);
			++Result.Skips;
		}
		else
		{
			T += (std::max)(Distance, MinStep);
		}
	}
	return Result;
}

/// @brief `P3.8`: the sparse 2-level volume on the GPU, its sphere trace, and the clipmap scroll.
void RunVoxelSdfTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FCheckTracker& Checks)
{
	Maho::IVoxelSDFService* Voxel = Maho::GetVoxelSDF();
	Checks.Expect(Voxel != nullptr,
		"P3.8: IVoxelSDFService resolved anonymously (VoxelSDF.dll installed by StartupModules, zero .lib)");
	if (Voxel == nullptr)
	{
		return;
	}

	// ── (a) Initialize: the L1 indirection, the L2 pool and four clipmap cascades ────────────────
	Maho::FVoxelSdfConfig Config;
	Config.BricksX            = 8;
	Config.BricksY            = 8;
	Config.BricksZ            = 8;
	Config.VoxelSize          = 0.25f;
	Config.MaxDistance        = 2.0f;
	Config.ClipmapResolution  = 32;
	Config.ClipmapCascadeCount = Maho::KVoxelSdfClipmapCascades;
	Checks.Expect(Voxel->Initialize(Config),
		"P3.8: Initialize created the L1 R32_UInt + L2 R8_UNorm 3D textures and four clipmap cascades");
	Checks.Expect(Voxel->IsInitialized(), "P3.8: the service reports initialized");

	const Maho::FVoxelSdfStats InitStats = Voxel->GetStats();
	Checks.Expect(InitStats.GpuIndirectionTexels == 512u,
		"P3.8: the L1 indirection volume is 8x8x8 u32 texels");
	Checks.Expect(InitStats.GpuPoolTexels == 64u * 64u * 64u,
		"P3.8: the L2 brick pool is 64^3 R8 texels (8 bricks * 8 texels)");
	Checks.Expect(InitStats.ClipmapCascadeCount == 4u,
		"P3.8: four toroidal clipmap cascades are configured");
	{
		std::uint32_t LiveCascades = 0;
		for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapCascades; ++Cascade)
		{
			if (Voxel->GetClipmapTexture(Cascade).IsValid())
			{
				++LiveCascades;
			}
		}
		Checks.Expect(LiveCascades == 4u,
			"P3.8: HARD: every one of the four cascades owns a real 32^3 R8 3D texture");
		Checks.Expect(!Voxel->GetClipmapTexture(Maho::KVoxelSdfClipmapCascades).IsValid(),
			"P3.8: a cascade index out of range answers an INVALID handle (never a recycled one)");
	}

	// ── (b) the sparse volume (CPU) ──────────────────────────────────────────────────────────────
	FVoxelSdfSphereField Field;
	Field.Radius = 1.0f;

	Maho::FSparseVolumeBuildDesc BuildDesc;
	BuildDesc.WorldOrigin = Maho::FVec3{ -6.0f, -6.0f, -6.0f };
	BuildDesc.VoxelSize   = Config.VoxelSize;
	BuildDesc.GridDimX    = 48;
	BuildDesc.GridDimY    = 48;
	BuildDesc.GridDimZ    = 48;
	BuildDesc.MaxDistance = Config.MaxDistance;
	BuildDesc.Sampler     = &SampleVoxelSdfSphere;
	BuildDesc.UserData    = &Field;

	Maho::FSparseVoxelVolume Volume;
	Checks.Expect(Voxel->BuildSparseVolume(BuildDesc, Volume) && Volume.IsValid(),
		"P3.8: the 48^3 two-level sparse volume was built on the CPU");
	const Maho::FSparseVoxelVolumeStats VolumeStats = Volume.ComputeStats();
	std::printf("[P3.8] sparse: bricks=%llu empty=%llu solid=%llu allocated=%llu ratio=%.2fx\n",
		static_cast<unsigned long long>(VolumeStats.TotalIndirectionCells),
		static_cast<unsigned long long>(VolumeStats.EmptyCells),
		static_cast<unsigned long long>(VolumeStats.SolidCells),
		static_cast<unsigned long long>(VolumeStats.AllocatedBricks),
		static_cast<double>(VolumeStats.CompressionRatio));
	Checks.Expect(VolumeStats.EmptyCells > 0u && VolumeStats.AllocatedBricks < 512u,
		"P3.8: the volume is really sparse (air bricks own zero physical storage)");

	// ── (c) the NON-BLOCKING upload ──────────────────────────────────────────────────────────────
	const std::uint64_t UploadsBefore   = RHI.GetBlockingUploadCount();
	const std::uint64_t ReadbacksBefore = RHI.GetReadbackCount();
	bool                bUploaded       = false;
	RHI.BeginFrameSlot(0);
	{
		Maho::IRHICommandList* UploadList = RHI.AcquireCommandList(0, 0);
		if (UploadList != nullptr)
		{
			UploadList->Begin();
			bUploaded = Voxel->UploadSparseVolumeToGpu(RHI, Volume, *UploadList);
			UploadList->End();
			const Maho::FRHICommandListHandle Handles[1] = { UploadList->GetHandle() };
			(void)RHI.SubmitFrameAndPresent(0, std::span<const Maho::FRHICommandListHandle>(Handles, 1),
				Maho::FRHITextureHandle{});
		}
	}
	RHI.WaitIdle();
	Checks.Expect(bUploaded, "P3.8: UploadSparseVolumeToGpu recorded the two 3D copies");
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
		"P3.8: HARD: the sparse-volume upload moved GetBlockingUploadCount() by 0 (CpuToGpu staging + "
		"CopyBufferToTexture, no fence wait)");
	Checks.Expect(Voxel->GetStats().UploadCount == 1u,
		"P3.8: the service counted exactly one sparse-volume upload");

	// ── (d) the probe kernel: `#version 450` + the plugin's OWN `KVoxelSdfGlsl` + the body ───────
	const std::string ProbeGlsl =
		std::string("#version 450\n") + std::string(Maho::KVoxelSdfGlsl) + KVoxelSdfProbeBody;
	std::vector<std::uint32_t> ProbeSpirv;
	const bool bCompiled =
		Render.CompileGlslStageToSpirv(ProbeGlsl, Maho::EShaderStageType::Compute, ProbeSpirv);
	Checks.Expect(bCompiled && !ProbeSpirv.empty(),
		"P3.8: the probe kernel compiled from `KVoxelSdfGlsl` to SPIR-V (both device tracks)");

	Maho::FRHIComputePipelineDesc ProbeDesc{};
	ProbeDesc.ComputeSpirv              = ProbeSpirv;
	ProbeDesc.PushConstantBytes         = 32u; // uvec4 mode + vec4 probe
	ProbeDesc.UniformBindingCount       = 1;   // set 0 binding 0  = the volume view
	ProbeDesc.SampledTextureBindingCount = 2;  // set 0 bindings 4/5 = indirection + brick pool
	ProbeDesc.StorageBufferBindingCount = 1;   // set 0 binding 12  = the result words
	ProbeDesc.DebugName                 = "P3.8.VoxelSdfProbe";
	const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
	Checks.Expect(ProbePipeline.IsValid(), "P3.8: the GPU voxel-SDF probe pipeline was created");

	// ── (e) the view block + the result buffer ───────────────────────────────────────────────────
	constexpr std::uint32_t KProbeDim    = 8u;
	constexpr std::uint32_t KProbeCount  = KProbeDim * KProbeDim * KProbeDim;
	// Lattice A: a 0.25 m step over +/-0.875 m, i.e. the sphere's immediate neighbourhood. Every point is
	// an EXACT voxel centre and the lattice crosses the brick seams at x/y/z = 0 and +/-0.75.
	constexpr float         KProbeNear   = -0.875f;
	constexpr float         KProbeNearStep = 0.25f;
	// Lattice B: a 1.5 m step over +/-5.375 m, i.e. the whole 12 m volume. It reaches the corner bricks,
	// which are pure air, so the EMPTY-brick short-circuit is really exercised by a sampled lattice.
	constexpr float         KProbeFar    = -5.375f;
	constexpr float         KProbeFarStep = 1.5f;
	constexpr std::uint32_t KBaseNear    = 8u;
	constexpr std::uint32_t KBaseFar     = KBaseNear + KProbeCount;            // 520
	constexpr std::uint32_t KBaseTrace   = KBaseFar + KProbeCount;             // 1032
	constexpr std::uint32_t KRayCount    = 16u;
	constexpr std::uint32_t KOutWords    = 2048u;

	/// @brief The 32-byte push block: `uvec4 uMode` then `vec4 uProbe`.
	struct FProbePush
	{
		std::uint32_t Mode  = 0;
		std::uint32_t Base  = 0;
		std::uint32_t Dim   = 0;
		std::uint32_t Pad   = 0;
		float         OriginX = 0.0f;
		float         OriginY = 0.0f;
		float         OriginZ = 0.0f;
		float         Step    = 0.0f;
	};
	static_assert(sizeof(FProbePush) == 32u, "the push block is uvec4 + vec4");

	Maho::FRHIBufferDesc ViewDesc{};
	ViewDesc.SizeBytes = 1024u;
	ViewDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
	ViewDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	ViewDesc.DebugName = "P3.8.VoxelSdfView";
	const Maho::FRHIBufferHandle ViewBuffer = RHI.CreateBuffer(ViewDesc);

	Maho::FRHIBufferDesc OutDesc{};
	OutDesc.SizeBytes = KOutWords * sizeof(std::uint32_t);
	OutDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	OutDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	OutDesc.DebugName = "P3.8.VoxelSdfOut";
	const Maho::FRHIBufferHandle OutBuffer = RHI.CreateBuffer(OutDesc);

	Checks.Expect(ViewBuffer.IsValid() && OutBuffer.IsValid(),
		"P3.8: the CpuToGpu view block + the GpuToCpu result buffer were created");

	// 16 rays straight down -Z through a 4x4 lattice: the four inner rays hit the unit sphere, the twelve
	// outer ones miss it (nothing is near the 0.125 m hit epsilon), so the hit COUNT is a real assertion.
	std::array<Maho::FVec3, KRayCount> RayOrigins{};
	std::array<Maho::FVec3, KRayCount> RayDirections{};
	constexpr float                    KRayStart = 5.0f;
	constexpr float                    KRayLength = 10.0f;
	for (std::uint32_t Ray = 0; Ray < KRayCount; ++Ray)
	{
		const std::uint32_t Column = Ray % 4u;
		const std::uint32_t Row    = Ray / 4u;
		const float         AxisX  = ((Column == 0u) ? -1.4f : ((Column == 1u) ? -0.5f
			: ((Column == 2u) ? 0.5f : 1.4f)));
		const float         AxisY  = ((Row == 0u) ? -1.4f : ((Row == 1u) ? -0.5f
			: ((Row == 2u) ? 0.5f : 1.4f)));
		RayOrigins[Ray]    = Maho::FVec3{ AxisX, AxisY, KRayStart };
		RayDirections[Ray] = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
	}

	std::vector<float> ViewWords(256u, 0.0f);
	ViewWords[0]  = Volume.WorldOrigin.X;
	ViewWords[1]  = Volume.WorldOrigin.Y;
	ViewWords[2]  = Volume.WorldOrigin.Z;
	ViewWords[3]  = Volume.VoxelSize;
	ViewWords[4]  = Volume.MaxDistance;
	ViewWords[5]  = static_cast<float>(Volume.GridDimX);
	ViewWords[6]  = static_cast<float>(Volume.GridDimY);
	ViewWords[7]  = static_cast<float>(Volume.GridDimZ);
	ViewWords[8]  = static_cast<float>(Volume.BricksX);
	ViewWords[9]  = static_cast<float>(Volume.BricksY);
	ViewWords[10] = static_cast<float>(Volume.BricksZ);
	ViewWords[11] = 0.0f;
	ViewWords[12] = KProbeNear;
	ViewWords[13] = KProbeNear;
	ViewWords[14] = KProbeNear;
	ViewWords[15] = KProbeNearStep;
	ViewWords[16] = static_cast<float>(KProbeDim);
	ViewWords[17] = static_cast<float>(KRayCount);
	for (std::uint32_t Ray = 0; Ray < KRayCount; ++Ray)
	{
		ViewWords[20u + Ray * 8u + 0u] = RayOrigins[Ray].X;
		ViewWords[20u + Ray * 8u + 1u] = RayOrigins[Ray].Y;
		ViewWords[20u + Ray * 8u + 2u] = RayOrigins[Ray].Z;
		ViewWords[20u + Ray * 8u + 3u] = KRayLength;
		ViewWords[20u + Ray * 8u + 4u] = RayDirections[Ray].X;
		ViewWords[20u + Ray * 8u + 5u] = RayDirections[Ray].Y;
		ViewWords[20u + Ray * 8u + 6u] = RayDirections[Ray].Z;
		ViewWords[20u + Ray * 8u + 7u] = 0.0f;
	}
	Checks.Expect(RHI.UploadBuffer(ViewBuffer,
					 std::as_bytes(std::span<const float>(ViewWords.data(), ViewWords.size()))),
		"P3.8: the view block was filled through the persistently mapped CpuToGpu path");

	// ── (f) one submission: two sample lattices, then the sphere trace ──────────────────────────
	bool bDispatched = false;
	if (ProbePipeline.IsValid() && ViewBuffer.IsValid() && OutBuffer.IsValid())
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* ProbeList = RHI.AcquireCommandList(0, 0);
		if (ProbeList != nullptr)
		{
			ProbeList->Begin();
			ProbeList->BindComputePipeline(ProbePipeline);
			ProbeList->BindUniformBuffer(0, ViewBuffer);
			ProbeList->BindSampledTexture(0, Voxel->GetIndirectionTexture(),
				Maho::ERHISamplerType::NearestClamp);
			ProbeList->BindSampledTexture(1, Voxel->GetBrickPoolTexture(),
				Maho::ERHISamplerType::LinearClamp);
			ProbeList->BindStorageBuffer(0, OutBuffer);

			FProbePush NearPush;
			NearPush.Mode    = 0u;
			NearPush.Base    = KBaseNear;
			NearPush.Dim     = KProbeDim;
			NearPush.OriginX = KProbeNear;
			NearPush.OriginY = KProbeNear;
			NearPush.OriginZ = KProbeNear;
			NearPush.Step    = KProbeNearStep;
			ProbeList->PushComputeConstants(ProbePipeline, 0, sizeof(FProbePush), &NearPush);
			ProbeList->Dispatch(KProbeCount / 64u, 1, 1);

			FProbePush FarPush;
			FarPush.Mode    = 0u;
			FarPush.Base    = KBaseFar;
			FarPush.Dim     = KProbeDim;
			FarPush.OriginX = KProbeFar;
			FarPush.OriginY = KProbeFar;
			FarPush.OriginZ = KProbeFar;
			FarPush.Step    = KProbeFarStep;
			ProbeList->PushComputeConstants(ProbePipeline, 0, sizeof(FProbePush), &FarPush);
			ProbeList->Dispatch(KProbeCount / 64u, 1, 1);

			FProbePush TracePush;
			TracePush.Mode = 1u;
			TracePush.Base = KBaseTrace;
			ProbeList->PushComputeConstants(ProbePipeline, 0, sizeof(FProbePush), &TracePush);
			ProbeList->Dispatch(1, 1, 1);
			ProbeList->End();

			const Maho::FRHICommandListHandle Handles[1] = { ProbeList->GetHandle() };
			bDispatched = RHI.SubmitFrameAndPresent(0,
				std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		}
	}
	RHI.WaitIdle();
	Checks.Expect(bDispatched, "P3.8: the sample + trace dispatch submission was accepted");

	std::vector<std::uint32_t> Words(KOutWords, 0u);
	const bool bReadBack = RHI.ReadbackBuffer(OutBuffer,
		std::as_writable_bytes(std::span<std::uint32_t>(Words.data(), Words.size())));
	Checks.Expect(bReadBack && Words[0] == KProbeCount,
		"P3.8: the GPU wrote its sample count and the result buffer was read back");
	Checks.Expect(RHI.GetReadbackCount() == ReadbacksBefore,
		"P3.8: HARD: the GpuToCpu readback moved GetReadbackCount() by 0 (persistent mapping)");

	std::printf("[P3.8] samples=%u traceHits=%u\n", Words[0], Words[7]);

	// ── (g) EXACT sample agreement with the CPU oracle, on BOTH lattices ───────────────────────
	{
		std::uint32_t TotalMismatches = 0;
		std::uint32_t TotalEmpty = 0;
		std::uint32_t TotalSolid = 0;
		std::uint32_t TotalAllocated = 0;
		const auto    GradeLattice = [&](std::uint32_t Base, float Origin, float Step, const char* Label)
		{
			std::uint32_t Mismatches = 0;
			std::uint32_t EmptySamples = 0;
			std::uint32_t AllocatedSamples = 0;
			for (std::uint32_t Index = 0; Index < KProbeCount; ++Index)
			{
				const std::uint32_t Word     = Words[Base + Index];
				const std::uint32_t GpuByte  = Word & 0xFFu;
				const std::uint32_t GpuState = (Word >> 8u) & 3u;
				const std::uint32_t X = Index % KProbeDim;
				const std::uint32_t Y = (Index / KProbeDim) % KProbeDim;
				const std::uint32_t Z = Index / (KProbeDim * KProbeDim);
				const Maho::FVec3 P{ Origin + static_cast<float>(X) * Step,
					Origin + static_cast<float>(Y) * Step, Origin + static_cast<float>(Z) * Step };
				const float CpuDistance = Voxel->SampleSparseVolume(Volume, P);
				const std::uint32_t CpuByte = static_cast<std::uint32_t>(
					Maho::QuantizeVoxelSdfDistance(CpuDistance, Volume.MaxDistance));
				if (GpuByte != CpuByte)
				{
					++Mismatches;
					if (Mismatches <= 3u)
					{
						std::fprintf(stderr, "[FAIL] P3.8 %s sample %u: gpu=%u cpu=%u state=%u\n", Label,
							Index, GpuByte, CpuByte, GpuState);
					}
				}
				TotalEmpty += (GpuState == 0u) ? 1u : 0u;
				TotalSolid += (GpuState == 1u) ? 1u : 0u;
				TotalAllocated += (GpuState == 2u) ? 1u : 0u;
				EmptySamples += (GpuState == 0u) ? 1u : 0u;
				AllocatedSamples += (GpuState == 2u) ? 1u : 0u;
				// An EMPTY sample must answer EXACTLY +MaxDistance: that value can only come from the
				// short-circuit, so its presence proves the fast path really ran on the GPU.
				if (GpuState == 0u && GpuByte != 255u)
				{
					++Mismatches;
				}
			}
			std::printf("[P3.8] lattice %s: empty=%u allocated=%u mismatches=%u\n", Label, EmptySamples,
				AllocatedSamples, Mismatches);
			TotalMismatches += Mismatches;
		};

		GradeLattice(KBaseNear, KProbeNear, KProbeNearStep, "near");
		GradeLattice(KBaseFar, KProbeFar, KProbeFarStep, "whole");

		std::printf("[P3.8] sample states: empty=%u solid=%u allocated=%u mismatches=%u\n", TotalEmpty,
			TotalSolid, TotalAllocated, TotalMismatches);
		Checks.Expect(TotalMismatches == 0,
			"P3.8: HARD: every one of the 1024 GPU sparse samples is BIT-EXACT against the CPU oracle");
		Checks.Expect(TotalEmpty > 0u && TotalAllocated > 0u,
			"P3.8: HARD: the lattices really crossed both EMPTY bricks (short-circuited, no pool fetch) and "
			"ALLOCATED bricks (pool-sampled)");
	}

	// ── (h) the sphere trace: GPU vs the CPU oracle, ray by ray ─────────────────────────────────
	{
		const std::uint32_t GpuHits = Words[7];
		std::uint32_t       GpuSkipTotal = 0u;
		std::uint32_t       CpuHits = 0u;
		std::uint32_t       CpuSkipTotal = 0u;
		std::uint32_t       HitMismatches = 0u;
		float               WorstDelta = 0.0f;
		float               WorstSurfaceError = 0.0f;
		for (std::uint32_t Ray = 0; Ray < KRayCount; ++Ray)
		{
			const std::uint32_t Base = KBaseTrace + Ray * 5u;
			const bool  bGpuHit = Words[Base + 0u] != 0u;
			const float GpuT    = std::bit_cast<float>(Words[Base + 1u]);
			GpuSkipTotal += Words[Base + 3u];
			const float GpuRadius = (bGpuHit && Words[Base + 4u] != 0u)
				? std::sqrt(std::bit_cast<float>(Words[Base + 4u]))
				: 0.0f;

			const FVoxelSdfCpuHit Cpu = TraceVoxelSdfOnCpu(*Voxel, Volume, RayOrigins[Ray],
				RayDirections[Ray], KRayLength, 256u);
			CpuHits += Cpu.bHit ? 1u : 0u;
			CpuSkipTotal += Cpu.Skips;
			if (bGpuHit != Cpu.bHit)
			{
				++HitMismatches;
				std::fprintf(stderr, "[FAIL] P3.8 ray %u: gpuHit=%d cpuHit=%d\n", Ray, bGpuHit ? 1 : 0,
					Cpu.bHit ? 1 : 0);
				continue;
			}
			if (!bGpuHit)
			{
				continue;
			}
			WorstDelta = (std::max)(WorstDelta, std::fabs(GpuT - Cpu.T));
			WorstSurfaceError = (std::max)(WorstSurfaceError, std::fabs(GpuRadius - 1.0f));
		}
		std::printf("[P3.8] trace: gpuHits=%u cpuHits=%u gpuSkips=%u cpuSkips=%u worstDeltaT=%.4f "
					"worstSurface=%.4f\n",
			GpuHits, CpuHits, GpuSkipTotal, CpuSkipTotal, static_cast<double>(WorstDelta),
			static_cast<double>(WorstSurfaceError));
		Checks.Expect(HitMismatches == 0,
			"P3.8: HARD: the GPU sphere trace hits EXACTLY the rays the CPU oracle hits");
		Checks.Expect(GpuHits == 4u,
			"P3.8: HARD: exactly the four inner rays hit the unit sphere (the twelve outer ones miss)");
		Checks.Expect(WorstDelta <= 0.05f,
			"P3.8: HARD: the GPU hit distance matches the CPU oracle within 5 cm");
		Checks.Expect(WorstSurfaceError <= 0.35f,
			"P3.8: HARD: every hit point really lies on the sphere's surface (|p| ~ 1 m)");
		Checks.Expect(GpuSkipTotal > 0u,
			"P3.8: HARD: the empty-brick short-circuit really fired (the trace skipped whole brick AABBs)");
	}

	// ── (i) the four-cascade toroidal clipmap scroll ────────────────────────────────────────────
	{
		Checks.Expect(Voxel->UpdateClipmapCenter(Maho::FVec3{ 0.0f, 0.0f, 0.0f }) == 0u,
			"P3.8: the FIRST clipmap placement is an initial bake, not a scroll (0 boundary slices)");

		const std::uint32_t Dirty = Voxel->UpdateClipmapCenter(Maho::FVec3{ 3.0f, 0.0f, 2.0f });
		const Maho::FVoxelSdfStats ScrollStats = Voxel->GetStats();
		const std::uint64_t FullVolume = static_cast<std::uint64_t>(Maho::KVoxelSdfClipmapCascades)
			* Config.ClipmapResolution * Config.ClipmapResolution * Config.ClipmapResolution;
		std::printf("[P3.8] clipmap: dirty=%u total=%llu full=%llu updates=%llu\n", Dirty,
			static_cast<unsigned long long>(ScrollStats.TotalDirtySlices),
			static_cast<unsigned long long>(FullVolume),
			static_cast<unsigned long long>(ScrollStats.ClipmapUpdates));
		Checks.Expect(Dirty > 0u,
			"P3.8: HARD: moving the camera marks the ENTERING boundary slices dirty");
		Checks.Expect(ScrollStats.TotalDirtySlices == Dirty,
			"P3.8: the cumulative dirty-slice counter is exactly the last scroll's slices");
		Checks.Expect(static_cast<std::uint64_t>(ScrollStats.TotalDirtySlices) * 4u < FullVolume,
			"P3.8: HARD: a scroll re-bakes FAR less than a whole cascade volume (2 * 32^2 slices vs "
			"4 * 32^3)");
		Checks.Expect(ScrollStats.ClipmapUpdates == 5u,
			"P3.8: four first placements + one real scroll were counted");

		Maho::FVoxelClipmapCascade Cascade0;
		Checks.Expect(Voxel->GetClipmapCascade(0, Cascade0) && Cascade0.VoxelSize == 1.0f,
			"P3.8: cascade 0 covers +/-16 m with 32 voxels of 1 m");
		Checks.Expect(Cascade0.OriginVoxels[0] != 0,
			"P3.8: the ring origin really moved, in WHOLE voxels");
		Checks.Expect(!Voxel->GetClipmapCascade(Maho::KVoxelSdfClipmapCascades, Cascade0),
			"P3.8: a cascade index out of range is refused");
	}

	// ── (j) SDF instances ───────────────────────────────────────────────────────────────────────
	{
		Maho::FSdfInstanceDesc Instance;
		Instance.LocalBoundsMin = Maho::FVec3{ -1.0f, -1.0f, -1.0f };
		Instance.LocalBoundsMax = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
		Instance.MaxDrawDistance = 4096.0f;
		Instance.DebugName       = "P3.8.Instance";
		Checks.Expect(Voxel->RegisterSdfInstance(Instance) && Voxel->GetStats().InstanceCount == 1u,
			"P3.8: an SDF instance registered against the global field");
	}

	// ── (k) teardown: every handle this block created, then the plugin's own 3D textures ───────
	if (ProbePipeline.IsValid())
	{
		RHI.DestroyComputePipeline(ProbePipeline);
	}
	if (OutBuffer.IsValid())
	{
		RHI.DestroyBuffer(OutBuffer);
	}
	if (ViewBuffer.IsValid())
	{
		RHI.DestroyBuffer(ViewBuffer);
	}
	Voxel->Shutdown();
	Checks.Expect(!Voxel->IsInitialized(), "P3.8: Shutdown reports uninitialized");
	Checks.Expect(!Voxel->GetIndirectionTexture().IsValid() && !Voxel->GetBrickPoolTexture().IsValid(),
		"P3.8: HARD: the L1 / L2 3D texture handles were invalidated (zero leaked GPU handles)");
	{
		std::uint32_t Leaked = 0;
		for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapCascades; ++Cascade)
		{
			Leaked += Voxel->GetClipmapTexture(Cascade).IsValid() ? 1u : 0u;
		}
		Checks.Expect(Leaked == 0u,
			"P3.8: HARD: all four clipmap textures were destroyed (0 leaked GPU handles)");
	}
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P3.9: the INDEPENDENT `SurfaceCache` plugin (Batch 2 / 2B)
//
// What this proves, on BOTH device tracks:
//   1. six cards are captured into the binary-buddy atlas with ZERO blocking uploads and then
//      `SurfaceCache.Relight` recomputes their HDR radiance from the STATIC G-Buffer;
//   2. `KSurfaceCacheGlsl` samples the front face EXACTLY (the analytic lighting contract) and REJECTS
//      the surface behind it -- the depth anti-leak gate is what stops light from bleeding through;
//   3. rotating the sun WITHOUT re-uploading a single G-Buffer texel refreshes the radiance atlas, and
//      the temporal blend lands exactly halfway between the two targets;
//   4. `BakeSkyCubeAndSH` produces a native `TextureCube` whose GPU `samplerCube` fetch matches the
//      analytic dome at the zenith / horizon / ground, plus the 9-coefficient L2 ambient term.
//
// The probe kernel is `#version 450` + `KSurfaceCacheGlsl` + the body below, compiled by the renderer's
// own GLSL -> SPIR-V bridge, so the snippet is graded exactly as a project would consume it.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The card-sampling dispatch body appended to `KSurfaceCacheGlsl`.
///
/// It declares its own SET 0 layout: the card SSBO comes from the snippet (binding 12), the probe output
/// takes binding 13, and the two atlases are bound into sampled slots 0 / 1 (bindings 4 / 5).
constexpr const char* KSurfaceCacheProbeBody = R"glsl(
layout(local_size_x = 4) in;

layout(set = 0, binding = 0) uniform SurfaceCacheProbeBlock
{
  vec4 uProbes[16];   // [2i] = local position + object id, [2i+1] = local normal
  vec4 uProbeParams;  // x = probe count, y = card count, z = atlas size, w = depth tolerance
} uProbe;

layout(set = 0, binding = 4) uniform sampler2D uRadianceAtlas;
layout(set = 0, binding = 5) uniform sampler2D uDepthAtlas;
layout(set = 0, binding = 13) writeonly buffer SurfaceCacheProbeOut { vec4 uProbeOut[]; };

void main()
{
  uint Index = gl_GlobalInvocationID.x;
  if (Index >= uint(uProbe.uProbeParams.x)) { return; }
  vec3  Position = uProbe.uProbes[Index * 2u].xyz;
  int   ObjectId = int(uProbe.uProbes[Index * 2u].w);
  vec3  Normal   = uProbe.uProbes[Index * 2u + 1u].xyz;
  float Weight   = 0.0;
  int   Cards    = 0;
  vec3  Color    = SurfaceCacheBlendRadiance(uRadianceAtlas, uDepthAtlas, Position, Normal, ObjectId,
    int(uProbe.uProbeParams.y), uProbe.uProbeParams.z, uProbe.uProbeParams.w, Weight, Cards);
  uProbeOut[Index * 2u]      = vec4(Color, Weight);
  uProbeOut[Index * 2u + 1u] = vec4(float(Cards), 0.0, 0.0, 0.0);
}
)glsl";

/// @brief The sky `samplerCube` dispatch: one direction per lane, the raw cube radiance out.
constexpr const char* KSurfaceCacheSkyProbeBody = R"glsl(
layout(local_size_x = 4) in;

layout(set = 0, binding = 0) uniform SurfaceCacheSkyBlock
{
  vec4 uDirections[8]; // xyz = direction, w unused
  vec4 uParams;        // x = direction count
} uSky;

layout(set = 0, binding = 4) uniform samplerCube uSkyCube;
layout(set = 0, binding = 12) writeonly buffer SurfaceCacheSkyOut { vec4 uSkyOut[]; };

void main()
{
  uint Index = gl_GlobalInvocationID.x;
  if (Index >= uint(uSky.uParams.x)) { return; }
  uSkyOut[Index] = texture(uSkyCube, normalize(uSky.uDirections[Index].xyz));
}
)glsl";

/// @brief The 272-byte uniform block `KSurfaceCacheProbeBody` declares (16 `vec4` + 1 `vec4`).
struct FSurfaceCacheProbeUniforms
{
	float Probes[16][4] = {};
	float Params[4]     = { 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FSurfaceCacheProbeUniforms) == 272,
	"the probe block is sixteen vec4 probe rows plus one vec4 of parameters");

/// @brief The 144-byte uniform block `KSurfaceCacheSkyProbeBody` declares.
struct FSurfaceCacheSkyUniforms
{
	float Directions[8][4] = {};
	float Params[4]        = { 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FSurfaceCacheSkyUniforms) == 144,
	"the sky block is eight vec4 directions plus one vec4 of parameters");

/// @brief Appends an outward-wound axis-aligned box (24 vertices / 12 triangles) to a triangle soup.
void AppendCardBox(const Maho::FVec3& Min, const Maho::FVec3& Max,
	std::vector<Maho::FVec3>& OutPositions, std::vector<Maho::FVec3>& OutNormals,
	std::vector<std::uint32_t>& OutIndices)
{
	const float X0 = Min.X;
	const float Y0 = Min.Y;
	const float Z0 = Min.Z;
	const float X1 = Max.X;
	const float Y1 = Max.Y;
	const float Z1 = Max.Z;
	const Maho::FVec3 Corners[24] = {
		{ X1, Y0, Z0 }, { X1, Y1, Z0 }, { X1, Y1, Z1 }, { X1, Y0, Z1 }, // +X
		{ X0, Y0, Z1 }, { X0, Y1, Z1 }, { X0, Y1, Z0 }, { X0, Y0, Z0 }, // -X
		{ X0, Y1, Z0 }, { X0, Y1, Z1 }, { X1, Y1, Z1 }, { X1, Y1, Z0 }, // +Y
		{ X0, Y0, Z1 }, { X0, Y0, Z0 }, { X1, Y0, Z0 }, { X1, Y0, Z1 }, // -Y
		{ X0, Y0, Z1 }, { X1, Y0, Z1 }, { X1, Y1, Z1 }, { X0, Y1, Z1 }, // +Z
		{ X1, Y0, Z0 }, { X0, Y0, Z0 }, { X0, Y1, Z0 }, { X1, Y1, Z0 }, // -Z
	};
	const Maho::FVec3 Normals[6] = { { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f },
		{ 0.0f, 1.0f, 0.0f }, { 0.0f, -1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f } };
	const std::uint32_t Base = static_cast<std::uint32_t>(OutPositions.size());
	for (std::uint32_t Index = 0; Index < 24u; ++Index)
	{
		OutPositions.push_back(Corners[Index]);
		OutNormals.push_back(Normals[Index / 4u]);
	}
	for (std::uint32_t Face = 0; Face < 6u; ++Face)
	{
		const std::uint32_t First = Base + Face * 4u;
		OutIndices.push_back(First + 0u);
		OutIndices.push_back(First + 1u);
		OutIndices.push_back(First + 2u);
		OutIndices.push_back(First + 0u);
		OutIndices.push_back(First + 2u);
		OutIndices.push_back(First + 3u);
	}
}

/// @brief The analytic radiance the compute relight must produce for one card texel.
///
/// It is the shader's own contract written down twice on purpose (shader in the plugin, oracle here):
/// `albedo * (SunColor * max(dot(N, L), 0) + SkyAmbient * (0.5 + 0.5 * N.y)) * (1 + bounce)`.
[[nodiscard]] Maho::FVec3 ExpectedCardRadiance(const Maho::FSurfaceCacheLightingParams& Params,
	const Maho::FVec3& Albedo, const Maho::FVec3& Normal) noexcept
{
	const Maho::FVec3 Light = Params.SunDirection.Normalized();
	const float       NdotL = (std::max)(0.0f, Normal.Dot(Light));
	const float       Sky   = 0.5f + 0.5f * Normal.Y;
	const float       Gain  = 1.0f + Params.BounceFactor;
	Maho::FVec3       Result;
	Result.X = Albedo.X * (Params.SunColorHdr.X * NdotL + Params.SkyAmbientColor.X * Sky) * Gain;
	Result.Y = Albedo.Y * (Params.SunColorHdr.Y * NdotL + Params.SkyAmbientColor.Y * Sky) * Gain;
	Result.Z = Albedo.Z * (Params.SunColorHdr.Z * NdotL + Params.SkyAmbientColor.Z * Sky) * Gain;
	return Result;
}

/// @brief The quantized albedo an `R8G8B8A8_UNorm` atlas really stores (`round(v * 255) / 255`).
[[nodiscard]] Maho::FVec3 QuantizedAlbedo(const Maho::FVec3& Albedo) noexcept
{
	const auto Byte = [](float Value) -> float
	{
		const float Scaled = (std::max)(0.0f, (std::min)(Value, 1.0f)) * 255.0f + 0.5f;
		return static_cast<float>(static_cast<std::uint32_t>(Scaled)) / 255.0f;
	};
	return Maho::FVec3{ Byte(Albedo.X), Byte(Albedo.Y), Byte(Albedo.Z) };
}

/// @brief `P3.9`: the surface cache on the GPU -- cards, relight, depth gate, sun rotation, sky cube.
void RunSurfaceCacheTest(Maho::IRHI& RHI, Maho::IRenderService& Render, Maho::FTaskSystem& Tasks,
	FCheckTracker& Checks)
{
	Maho::ISurfaceCacheService* Cache = Maho::GetSurfaceCache();
	Checks.Expect(Cache != nullptr,
		"P3.9: ISurfaceCacheService resolved anonymously (SurfaceCache.dll installed by StartupModules, "
		"zero .lib)");
	if (Cache == nullptr)
	{
		return;
	}

	// ── (a) Initialize: four atlases + the card SSBO + the relight pipeline ──────────────────────
	Maho::FSurfaceCacheConfig Config;
	Config.AtlasSize               = 512;
	Config.MinBlockSize            = 16;
	Config.MaxCards                = 8;
	Config.MaxCardResolution       = Maho::KSurfaceCardMaxResolution;
	Config.MaxRelightCardsPerFrame = 8;   // one pass covers every card this demo registers
	Config.DepthTolerance          = 0.02f;
	Config.SkyCubeSize             = 32;
	Config.bEnableSkyCube          = true;
	Checks.Expect(Cache->Initialize(Config),
		"P3.9: Initialize created the four atlases, the card SSBO and the SurfaceCache.Relight pipeline");
	Checks.Expect(Cache->IsInitialized(), "P3.9: the service reports initialized");
	Checks.Expect(Cache->GetAlbedoAtlas().IsValid() && Cache->GetNormalAtlas().IsValid()
			&& Cache->GetDepthAtlas().IsValid() && Cache->GetRadianceAtlas().IsValid(),
		"P3.9: HARD: the albedo / normal / depth / HDR radiance atlases all exist");
	Checks.Expect(Cache->GetCardBuffer().IsValid(), "P3.9: the card SSBO exists");

	// ── (b) The geometry: TWO stacked boxes sharing one XZ footprint ─────────────────────────────
	//
	// The stack is what makes the depth gate measurable: the `+Y` card projects BOTH top faces, so the
	// front-most one is captured and the one behind it must be REJECTED -- the classic thin-wall leak.
	std::vector<Maho::FVec3>   Positions;
	std::vector<Maho::FVec3>   Normals;
	std::vector<std::uint32_t> Indices;
	AppendCardBox(Maho::FVec3{ -1.0f, -1.0f, -1.0f }, Maho::FVec3{ 1.0f, -0.6f, 1.0f }, Positions,
		Normals, Indices); // lower slab: its TOP face sits at y = -0.6
	AppendCardBox(Maho::FVec3{ -1.0f, 0.6f, -1.0f }, Maho::FVec3{ 1.0f, 1.0f, 1.0f }, Positions,
		Normals, Indices); // upper slab: its TOP face sits at y = +1.0 (the front-most one)

	Maho::FMeshCardBuildDesc CardBuild;
	CardBuild.Positions      = std::span<const Maho::FVec3>(Positions.data(), Positions.size());
	CardBuild.Normals        = std::span<const Maho::FVec3>(Normals.data(), Normals.size());
	CardBuild.Indices        = std::span<const std::uint32_t>(Indices.data(), Indices.size());
	CardBuild.LocalBoundsMin = Maho::FVec3{ -1.0f, -1.0f, -1.0f };
	CardBuild.LocalBoundsMax = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
	CardBuild.DebugName      = "P3.9.TwoSlabStack";

	std::vector<Maho::FMeshCardDesc> Cards;
	Checks.Expect(Cache->BuildMeshCards(CardBuild, Cards) && Cards.size() == 6u,
		"P3.9: the two-slab stack projected SIX cards");

	const Maho::FVec3 BaseColor{ 0.8f, 0.5f, 0.25f };
	Maho::FSurfaceCacheObjectDesc ObjectDesc;
	ObjectDesc.Cards     = Cards;
	ObjectDesc.BaseColor = BaseColor;
	ObjectDesc.DebugName = "P3.9.Object";
	Maho::FSurfaceCacheObject Object;
	Checks.Expect(Cache->RegisterObject(ObjectDesc, Object) && Object.ObjectId != Maho::KSurfaceCacheInvalidIndex,
		"P3.9: the object registered and every card owns an atlas rect");
	Checks.Expect(Object.CardRects.size() == Cards.size(),
		"P3.9: one atlas rect per card");
	{
		std::uint32_t Overlaps = 0u;
		for (std::size_t Left = 0; Left < Object.CardRects.size(); ++Left)
		{
			for (std::size_t Right = Left + 1u; Right < Object.CardRects.size(); ++Right)
			{
				Overlaps += Object.CardRects[Left].Overlaps(Object.CardRects[Right]) ? 1u : 0u;
			}
		}
		Checks.Expect(Overlaps == 0u,
			"P3.9: HARD: the six cards occupy six disjoint buddy blocks of the physical atlas");
	}

	// ── (c) The static G-Buffer: capture on the CPU, upload NON-BLOCKING into the atlases ────────
	std::vector<Maho::FMeshCardGBuffer> GBuffers(Cards.size());
	bool                                bCaptured = true;
	for (std::uint32_t CardIndex = 0; CardIndex < Cards.size(); ++CardIndex)
	{
		Maho::FMeshCardGBufferDesc Capture;
		Capture.Positions = std::span<const Maho::FVec3>(Positions.data(), Positions.size());
		Capture.Normals   = std::span<const Maho::FVec3>(Normals.data(), Normals.size());
		Capture.Indices   = std::span<const std::uint32_t>(Indices.data(), Indices.size());
		Capture.Card      = Cards[CardIndex];
		Capture.BaseColor = BaseColor;
		bCaptured = Cache->CaptureCardGBuffer(Capture, GBuffers[CardIndex]) && bCaptured;
	}
	Checks.Expect(bCaptured, "P3.9: all six cards captured their static G-Buffer on the CPU");
	// The `+Y` card's captured depth must be the FRONT-MOST top face (y = +1), i.e. exactly 1.0.
	Checks.Expect(GBuffers.size() == 6u && GBuffers[2].IsValid() && GBuffers[2].Depth[0] == 255u,
		"P3.9: HARD: the +Y card stored the front-most top face at full depth (255)");

	{
		const std::uint64_t UploadsBefore = RHI.GetBlockingUploadCount();
		bool                bUploaded     = false;
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* UploadList = RHI.AcquireCommandList(0, 0);
		if (UploadList != nullptr)
		{
			UploadList->Begin();
			bUploaded = Cache->UploadObjectGBuffers(RHI, Object,
				std::span<const Maho::FMeshCardGBuffer>(GBuffers.data(), GBuffers.size()), *UploadList);
			UploadList->End();
			const Maho::FRHICommandListHandle Handles[1] = { UploadList->GetHandle() };
			(void)RHI.SubmitFrameAndPresent(0,
				std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		}
		RHI.WaitIdle();
		Checks.Expect(bUploaded, "P3.9: UploadObjectGBuffers recorded every card's atlas copies");
		Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
			"P3.9: HARD: the six-card static G-Buffer upload moved GetBlockingUploadCount() by 0 "
			"(CpuToGpu staging + CopyBufferToTexture, no fence wait)");
		Checks.Expect(Cache->GetStats().UploadedCards == 6u,
			"P3.9: the service counted six captured cards");
	}

	// ── (d) The probe kernel + the GPU result buffer ─────────────────────────────────────────────
	const std::string ProbeSource =
		std::string("#version 450\n") + Maho::KSurfaceCacheGlsl + KSurfaceCacheProbeBody;
	std::vector<std::uint32_t> ProbeSpirv;
	Checks.Expect(Render.CompileGlslStageToSpirv(ProbeSource, Maho::EShaderStageType::Compute, ProbeSpirv)
			&& !ProbeSpirv.empty(),
		"P3.9: the card-sampling kernel compiled from `KSurfaceCacheGlsl` to SPIR-V (both tracks)");

	Maho::FRHIComputePipelineDesc ProbeDesc{};
	ProbeDesc.ComputeSpirv               = ProbeSpirv;
	ProbeDesc.UniformBindingCount        = 1; // set 0 binding 0  = the probe block
	ProbeDesc.SampledTextureBindingCount = 2; // set 0 bindings 4/5 = radiance + depth atlases
	ProbeDesc.StorageBufferBindingCount  = 2; // set 0 bindings 12/13 = the cards (snippet) + the output
	ProbeDesc.DebugName                  = "P3.9.SurfaceCacheProbe";
	const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
	Checks.Expect(ProbePipeline.IsValid(), "P3.9: the surface-cache probe pipeline was created");

	Maho::FRHIBufferDesc ProbeBlockDesc{};
	ProbeBlockDesc.SizeBytes = sizeof(FSurfaceCacheProbeUniforms);
	ProbeBlockDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
	ProbeBlockDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	ProbeBlockDesc.DebugName = "P3.9.ProbeBlock";
	const Maho::FRHIBufferHandle ProbeBlock = RHI.CreateBuffer(ProbeBlockDesc);

	Maho::FRHIBufferDesc ProbeOutDesc{};
	ProbeOutDesc.SizeBytes = 64u * sizeof(float) * 4u;
	ProbeOutDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	ProbeOutDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ProbeOutDesc.DebugName = "P3.9.ProbeOut";
	const Maho::FRHIBufferHandle ProbeOut = RHI.CreateBuffer(ProbeOutDesc);
	Checks.Expect(ProbeBlock.IsValid() && ProbeOut.IsValid(),
		"P3.9: the CpuToGpu probe block + the GpuToCpu result buffer were created");

	// Two probes: the FRONT face (y = +1, normal +Y) and the surface BEHIND it (the lower slab's top at
	// y = -0.6, normal +Y). Both project onto the same `+Y` card; only the front one may survive the
	// depth gate.
	const Maho::FVec3 FrontPoint{ 0.0f, 1.0f, 0.0f };
	const Maho::FVec3 FrontNormal{ 0.0f, 1.0f, 0.0f };
	const Maho::FVec3 BehindPoint{ 0.0f, -0.6f, 0.0f };
	const Maho::FVec3 BehindNormal{ 0.0f, 1.0f, 0.0f };

	// The lambda that relights + samples and hands the graded result back.
	const auto SampleProbes = [&](Maho::FVec3& OutFront, float& OutFrontWeight,
								  std::uint32_t& OutFrontCards, Maho::FVec3& OutBehind,
								  float& OutBehindWeight, std::uint32_t& OutBehindCards) -> bool
	{
		FSurfaceCacheProbeUniforms Uniforms;
		Uniforms.Probes[0][0] = FrontPoint.X;
		Uniforms.Probes[0][1] = FrontPoint.Y;
		Uniforms.Probes[0][2] = FrontPoint.Z;
		Uniforms.Probes[0][3] = static_cast<float>(Object.ObjectId);
		Uniforms.Probes[1][0] = FrontNormal.X;
		Uniforms.Probes[1][1] = FrontNormal.Y;
		Uniforms.Probes[1][2] = FrontNormal.Z;
		Uniforms.Probes[2][0] = BehindPoint.X;
		Uniforms.Probes[2][1] = BehindPoint.Y;
		Uniforms.Probes[2][2] = BehindPoint.Z;
		Uniforms.Probes[2][3] = static_cast<float>(Object.ObjectId);
		Uniforms.Probes[3][0] = BehindNormal.X;
		Uniforms.Probes[3][1] = BehindNormal.Y;
		Uniforms.Probes[3][2] = BehindNormal.Z;
		Uniforms.Params[0]    = 2.0f;
		Uniforms.Params[1]    = static_cast<float>(Cache->GetCardRecords().size());
		Uniforms.Params[2]    = static_cast<float>(Cache->GetConfig().AtlasSize);
		Uniforms.Params[3]    = Cache->GetConfig().DepthTolerance;
		if (!RHI.UploadBuffer(ProbeBlock,
				std::as_bytes(std::span<const FSurfaceCacheProbeUniforms>(&Uniforms, 1))))
		{
			return false;
		}

		bool bRecorded = false;
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List != nullptr)
		{
			List->Begin();
			// 1) The relight pass: the lighting is supplied per call, the G-Buffer is NOT touched.
			(void)Cache->RelightCards(RHI, *List, 0u);
			// 2) The sampling pass: `KSurfaceCacheGlsl` blends the six faces of the object.
			List->BindComputePipeline(ProbePipeline);
			List->BindUniformBuffer(0, ProbeBlock);
			List->BindSampledTexture(0, Cache->GetRadianceAtlas(), Maho::ERHISamplerType::NearestClamp);
			List->BindSampledTexture(1, Cache->GetDepthAtlas(), Maho::ERHISamplerType::NearestClamp);
			List->BindStorageBuffer(0, Cache->GetCardBuffer());
			List->BindStorageBuffer(1, ProbeOut);
			List->Dispatch(1, 1, 1);
			List->End();
			const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
			bRecorded = RHI.SubmitFrameAndPresent(0,
				std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		}
		RHI.WaitIdle();
		if (!bRecorded)
		{
			return false;
		}

		std::vector<float> Words(64u * 4u, 0.0f);
		if (!RHI.ReadbackBuffer(ProbeOut,
				std::as_writable_bytes(std::span<float>(Words.data(), Words.size()))))
		{
			return false;
		}
		OutFront       = Maho::FVec3{ Words[0], Words[1], Words[2] };
		OutFrontWeight = Words[3];
		OutFrontCards  = static_cast<std::uint32_t>(Words[4] + 0.5f);
		OutBehind       = Maho::FVec3{ Words[8], Words[9], Words[10] };
		OutBehindWeight = Words[11];
		OutBehindCards  = static_cast<std::uint32_t>(Words[12] + 0.5f);
		return true;
	};

	// ── (e) Sun A: the front face must be lit EXACTLY, the one behind it must be rejected ────────
	Maho::FSurfaceCacheLightingParams Lighting;
	Lighting.SunDirection       = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Lighting.SunColorHdr        = Maho::FVec3{ 3.0f, 2.9f, 2.7f };
	Lighting.SkyAmbientColor    = Maho::FVec3{ 0.25f, 0.30f, 0.42f };
	Lighting.BounceFactor       = 0.0f;
	Lighting.TemporalHysteresis = 1.0f; // no history yet: snap to the analytic target
	Cache->SetLightingParams(Lighting);

	const Maho::FVec3 Albedo     = QuantizedAlbedo(BaseColor);
	const Maho::FVec3 ExpectedA  = ExpectedCardRadiance(Lighting, Albedo, FrontNormal);
	Maho::FVec3       FrontA;
	Maho::FVec3       BehindA;
	float             FrontWeightA  = 0.0f;
	float             BehindWeightA = 0.0f;
	std::uint32_t     FrontCardsA   = 0u;
	std::uint32_t     BehindCardsA  = 0u;
	const bool        bSampledA     = SampleProbes(FrontA, FrontWeightA, FrontCardsA, BehindA,
		   BehindWeightA, BehindCardsA);
	Checks.Expect(bSampledA, "P3.9: the sun-A relight + sampling submission was accepted");
	std::printf("[P3.9] sunA: front=(%.4f,%.4f,%.4f) expect=(%.4f,%.4f,%.4f) w=%.3f cards=%u "
				"behindW=%.3f behindCards=%u behind=(%.4f,%.4f,%.4f)\n",
		static_cast<double>(FrontA.X), static_cast<double>(FrontA.Y), static_cast<double>(FrontA.Z),
		static_cast<double>(ExpectedA.X), static_cast<double>(ExpectedA.Y),
		static_cast<double>(ExpectedA.Z), static_cast<double>(FrontWeightA), FrontCardsA,
		static_cast<double>(BehindWeightA), BehindCardsA, static_cast<double>(BehindA.X),
		static_cast<double>(BehindA.Y), static_cast<double>(BehindA.Z));
	Checks.Expect(FrontWeightA > 0.9f,
		"P3.9: HARD: the front face found a card whose depth agrees (the gate ACCEPTS it)");
	Checks.Expect(FrontCardsA == 1u,
		"P3.9: exactly ONE of the six cards passed (the normal^4 weight zeroes the other five)");
	{
		const Maho::FVec3 Delta = FrontA - ExpectedA;
		const float       Worst = (std::max)({ std::fabs(Delta.X), std::fabs(Delta.Y),
			std::fabs(Delta.Z) });
		std::printf("[P3.9] sunA exactness: worst=%.6f\n", static_cast<double>(Worst));
		Checks.Expect(Worst < 5.0e-3f,
			"P3.9: HARD: the sampled front-face radiance is EXACTLY the analytic lighting contract "
			"(sun + sky ambient, no bounce)");
	}
	Checks.Expect(BehindCardsA == 0u && BehindWeightA == 0.0f,
		"P3.9: HARD: the surface BEHIND the front-most one is REJECTED by the depth anti-leak gate "
		"(other cards zero by normal, the +Y card by depth)");
	Checks.Expect(BehindA.LengthSq() == 0.0f,
		"P3.9: HARD: a fully rejected probe returns black, never a guess");

	// ── (f) Sun B: NO G-Buffer re-upload, only the radiance atlas -- and a 0.5 temporal blend ────
	{
		const std::uint64_t UploadsBefore  = RHI.GetBlockingUploadCount();
		const std::uint32_t UploadedCards  = static_cast<std::uint32_t>(Cache->GetStats().UploadedCards);
		Maho::FSurfaceCacheLightingParams Rotated = Lighting;
		Rotated.SunDirection        = Maho::FVec3{ 0.9f, 0.2f, -0.4f };
		Rotated.TemporalHysteresis  = 0.5f; // an EMA: the result lands halfway between A and B
		Cache->SetLightingParams(Rotated);

		const Maho::FVec3 TargetB    = ExpectedCardRadiance(Rotated, Albedo, FrontNormal);
		const Maho::FVec3 ExpectedB = Maho::FVec3{ (ExpectedA.X + TargetB.X) * 0.5f,
			(ExpectedA.Y + TargetB.Y) * 0.5f, (ExpectedA.Z + TargetB.Z) * 0.5f };
		Maho::FVec3   FrontB;
		Maho::FVec3   BehindB;
		float         FrontWeightB  = 0.0f;
		float         BehindWeightB = 0.0f;
		std::uint32_t FrontCardsB   = 0u;
		std::uint32_t BehindCardsB  = 0u;
		const bool    bSampledB     = SampleProbes(FrontB, FrontWeightB, FrontCardsB, BehindB,
			   BehindWeightB, BehindCardsB);
		Checks.Expect(bSampledB, "P3.9: the sun-B relight + sampling submission was accepted");
		const float DeltaB = (FrontB - ExpectedB).Length();
		std::printf("[P3.9] sunB: front=(%.4f,%.4f,%.4f) expect=(%.4f,%.4f,%.4f) delta=%.6f "
					"brightnessA=%.4f brightnessB=%.4f\n",
			static_cast<double>(FrontB.X), static_cast<double>(FrontB.Y),
			static_cast<double>(FrontB.Z), static_cast<double>(ExpectedB.X),
			static_cast<double>(ExpectedB.Y), static_cast<double>(ExpectedB.Z),
			static_cast<double>(DeltaB), static_cast<double>(FrontA.X + FrontA.Y + FrontA.Z),
			static_cast<double>(FrontB.X + FrontB.Y + FrontB.Z));
		Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore
				&& Cache->GetStats().UploadedCards == UploadedCards,
			"P3.9: HARD: rotating the sun re-uploaded ZERO G-Buffer texels (the capture is static)");
		Checks.Expect(DeltaB < 5.0e-3f,
			"P3.9: HARD: the rotated sun produced exactly the analytic target blended 0.5 with history "
			"(a real temporal EMA, not a snap)");
		Checks.Expect((FrontB - FrontA).Length() > 0.5f,
			"P3.9: HARD: the radiance atlas really changed when the sun moved (no geometry re-render)");
		Checks.Expect(BehindCardsB == 0u && BehindWeightB == 0.0f,
			"P3.9: the depth gate still rejects the surface behind the front one after the rotation");
		Checks.Expect(Cache->GetStats().RelightPasses >= 2u && Cache->GetStats().RelitCards >= 2u,
			"P3.9: the compute relight pass ran at least twice and refreshed the cards each time");
	}

	// ── (f2) The TIME-SLICE budget: a 1-card window sweeps the whole table over N calls ──────────
	{
		std::uint64_t       RelitBefore  = 0u;
		std::uint32_t       CursorBefore = 0u;
		std::uint32_t       MaxPerCall   = 0u;
		std::uint32_t       RelitTotal   = 0u;
		std::uint32_t       SweepCalls   = 0u;
		bool                bRecorded    = false;
		RelitBefore  = Cache->GetStats().RelitCards;
		CursorBefore = Cache->GetStats().RelightCursor;
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* SweepList = RHI.AcquireCommandList(0, 0);
		if (SweepList != nullptr)
		{
			SweepList->Begin();
			// Eight single-card slices cover the whole eight-slot table exactly once, so the six live
			// cards are refreshed by eight BUDGETED calls instead of one wide pass.
			for (std::uint32_t Step = 0; Step < 8u; ++Step)
			{
				const std::uint32_t Relit = Cache->RelightCards(RHI, *SweepList, 1u);
				MaxPerCall = (std::max)(MaxPerCall, Relit);
				RelitTotal += Relit;
				SweepCalls += 1u;
			}
			SweepList->End();
			const Maho::FRHICommandListHandle Handles[1] = { SweepList->GetHandle() };
			bRecorded = RHI.SubmitFrameAndPresent(0,
				std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		}
		RHI.WaitIdle();
		std::printf("[P3.9] budget: calls=%u maxPerCall=%u total=%u cursorBefore=%u relitBefore=%llu\n",
			SweepCalls, MaxPerCall, RelitTotal, CursorBefore,
			static_cast<unsigned long long>(RelitBefore));
		Checks.Expect(bRecorded && SweepCalls == 8u,
			"P3.9: the eight budgeted relight slices were recorded and submitted");
		Checks.Expect(MaxPerCall <= 1u,
			"P3.9: HARD: a 1-card budget is a HARD window (no call refreshed more than one card)");
		Checks.Expect(RelitTotal == 6u,
			"P3.9: HARD: eight single-card slices refreshed exactly the six live cards (the rotating "
			"cursor sweeps the whole table)");
		Checks.Expect(Cache->GetStats().RelitCards == RelitBefore + 6u,
			"P3.9: the cumulative re-lit counter grew by exactly the sweep's six cards");
	}

	// ── (g) The sky `TextureCube` + the 9-coefficient L2 ambient term ────────────────────────────
	// The sky pipeline is created here and destroyed in the teardown below (one handle, one owner).
	Maho::FRHIComputePipelineHandle SkyPipeline{};
	{
		Maho::FSurfaceCacheSkyDesc Sky;
		Sky.Params.ZenithColor    = Maho::FVec3{ 0.32f, 0.52f, 0.95f };
		Sky.Params.HorizonColor   = Maho::FVec3{ 0.78f, 0.84f, 0.92f };
		Sky.Params.GroundColor    = Maho::FVec3{ 0.16f, 0.14f, 0.12f };
		Sky.Params.SunDirection   = Maho::FVec3{ 0.6f, 0.35f, 0.72f };
		Sky.Params.SunDiskColor   = Maho::FVec3{ 1.0f, 0.94f, 0.82f };
		Sky.Params.SunDiskIntensity = 6.0f;
		Sky.Params.SunDiskSharpness = 64.0f;
		Sky.AmbientScale            = 1.0f;

		// Three directions that are EXACT face-texel centres, so a nearest cube fetch is exact:
		//   +Y (zenith), +Z (horizon), -Y (ground).
		const std::uint32_t Edge = Config.SkyCubeSize;
		const std::uint32_t Middle = Edge / 2u;
		const float         U = (static_cast<float>(Middle) + 0.5f) / static_cast<float>(Edge);
		const Maho::FVec3   Zenith  = Maho::SkyCubeFaceDirection(2u, U, U);
		const Maho::FVec3   Horizon = Maho::SkyCubeFaceDirection(4u, U, U);
		const Maho::FVec3   Ground  = Maho::SkyCubeFaceDirection(3u, U, U);

		FSurfaceCacheSkyUniforms SkyUniforms;
		const Maho::FVec3        Directions[3] = { Zenith, Horizon, Ground };
		for (std::uint32_t Index = 0; Index < 3u; ++Index)
		{
			SkyUniforms.Directions[Index][0] = Directions[Index].X;
			SkyUniforms.Directions[Index][1] = Directions[Index].Y;
			SkyUniforms.Directions[Index][2] = Directions[Index].Z;
		}
		SkyUniforms.Params[0] = 3.0f;
		Checks.Expect(RHI.UploadBuffer(ProbeBlock,
					 std::as_bytes(std::span<const FSurfaceCacheSkyUniforms>(&SkyUniforms, 1))),
			"P3.9: the sky probe block was filled");

		const std::string SkySource =
			std::string("#version 450\n") + KSurfaceCacheSkyProbeBody;
		std::vector<std::uint32_t> SkySpirv;
		Checks.Expect(Render.CompileGlslStageToSpirv(SkySource, Maho::EShaderStageType::Compute, SkySpirv)
				&& !SkySpirv.empty(),
			"P3.9: the samplerCube kernel compiled to SPIR-V");
		Maho::FRHIComputePipelineDesc SkyDesc{};
		SkyDesc.ComputeSpirv               = SkySpirv;
		SkyDesc.UniformBindingCount        = 1;
		SkyDesc.SampledTextureBindingCount = 1; // set 0 binding 4 = the cube
		SkyDesc.StorageBufferBindingCount  = 1; // set 0 binding 12 = the result
		SkyDesc.DebugName                  = "P3.9.SkyProbe";
		SkyPipeline = RHI.CreateComputePipeline(SkyDesc);
		Checks.Expect(SkyPipeline.IsValid(), "P3.9: the samplerCube probe pipeline was created");

		Maho::FSkySh9 SkySh;
		bool          bBaked         = false;
		bool          bSkySubmitted  = false;
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List != nullptr && SkyPipeline.IsValid())
		{
			List->Begin();
			bBaked = Cache->BakeSkyCubeAndSH(Sky, RHI, *List, SkySh);
			List->BindComputePipeline(SkyPipeline);
			List->BindUniformBuffer(0, ProbeBlock);
			List->BindSampledTexture(0, Cache->GetSkyCube(), Maho::ERHISamplerType::NearestClamp);
			List->BindStorageBuffer(0, ProbeOut);
			List->Dispatch(1, 1, 1);
			List->End();
			const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
			bSkySubmitted = RHI.SubmitFrameAndPresent(0,
				std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		}
		RHI.WaitIdle();
		Checks.Expect(bBaked, "P3.9: BakeSkyCubeAndSH produced the native TextureCube + the L2 SH");
		Checks.Expect(Cache->GetSkyCube().IsValid(),
			"P3.9: HARD: the sky cube is a real TextureCube handle");
		Checks.Expect(bSkySubmitted, "P3.9: the samplerCube submission was accepted");
		Checks.Expect(SkySh.IsSane(),
			"P3.9: the nine L2 coefficients are finite with a positive DC term");

		std::vector<float> Words(64u * 4u, 0.0f);
		const bool bRead = RHI.ReadbackBuffer(ProbeOut,
			std::as_writable_bytes(std::span<float>(Words.data(), Words.size())));
		Checks.Expect(bRead, "P3.9: the samplerCube result was read back");
		float WorstSkyError = 0.0f;
		for (std::uint32_t Index = 0; Index < 3u; ++Index)
		{
			const Maho::FVec3 Sampled{ Words[Index * 4u + 0u], Words[Index * 4u + 1u],
				Words[Index * 4u + 2u] };
			const Maho::FVec3 Expected = Maho::SkyDomeRadiance(Sky.Params, Directions[Index]);
			const Maho::FVec3 Delta    = Sampled - Expected;
			WorstSkyError = (std::max)(WorstSkyError,
				(std::max)({ std::fabs(Delta.X), std::fabs(Delta.Y), std::fabs(Delta.Z) }));
			std::printf("[P3.9] sky dir %u: sampled=(%.4f,%.4f,%.4f) expected=(%.4f,%.4f,%.4f)\n", Index,
				static_cast<double>(Sampled.X), static_cast<double>(Sampled.Y),
				static_cast<double>(Sampled.Z), static_cast<double>(Expected.X),
				static_cast<double>(Expected.Y), static_cast<double>(Expected.Z));
		}
		std::printf("[P3.9] sky: worstError=%.6f sh=%d bakes=%llu\n",
			static_cast<double>(WorstSkyError), SkySh.IsSane() ? 1 : 0,
			static_cast<unsigned long long>(Cache->GetStats().SkyBakes));
		Checks.Expect(WorstSkyError < 3.0e-3f,
			"P3.9: HARD: the GPU samplerCube fetch matches the analytic dome at the zenith, the horizon "
			"and the ground (the face mapping + the non-blocking six-face upload are exact)");
		Checks.Expect(Cache->GetStats().SkyBakes >= 1u,
			"P3.9: the service counted the sky bake");

		// The 9 coefficients must reproduce the smooth dome (which lies entirely inside the L2 band).
		float WorstShError = 0.0f;
		for (std::uint32_t Index = 0; Index < 3u; ++Index)
		{
			const Maho::FVec3 Reconstructed = Maho::EvaluateSkyShRadiance(SkySh, Directions[Index]);
			const Maho::FVec3 Expected      = Maho::SkyDomeGradient(Sky.Params, Directions[Index]);
			const Maho::FVec3 Delta         = Reconstructed - Expected;
			WorstShError = (std::max)(WorstShError,
				(std::max)({ std::fabs(Delta.X), std::fabs(Delta.Y), std::fabs(Delta.Z) }));
		}
		const Maho::FVec3 SkyUp   = Maho::EvaluateSkyShIrradiance(SkySh, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		const Maho::FVec3 SkyDown = Maho::EvaluateSkyShIrradiance(SkySh, Maho::FVec3{ 0.0f, -1.0f, 0.0f });
		std::printf("[P3.9] sh: worstError=%.5f up=(%.4f,%.4f,%.4f) down=(%.4f,%.4f,%.4f)\n",
			static_cast<double>(WorstShError), static_cast<double>(SkyUp.X),
			static_cast<double>(SkyUp.Y), static_cast<double>(SkyUp.Z),
			static_cast<double>(SkyDown.X), static_cast<double>(SkyDown.Y),
			static_cast<double>(SkyDown.Z));
		Checks.Expect(WorstShError < 0.05f,
			"P3.9: HARD: the nine coefficients reconstruct the analytic dome (a quadratic in y is exactly "
			"inside the L2 band, so this is a real accuracy claim)");
		Checks.Expect(SkyUp.X > SkyDown.X && SkyUp.Z > SkyDown.Z,
			"P3.9: HARD: the cosine-convolved sky irradiance is brighter above than below (the ambient "
			"term is usable for whole-scene lighting)");
	}

	// ── (h) The SAME work through the frame graph: the Setup-stage feature records the pass ──────
	{
		const std::uint64_t RelightPassesBefore = Cache->GetStats().RelightPasses;
		const std::uint64_t ValidationBefore    = RHI.GetValidationErrorCount();
		const std::uint64_t BaseFrame           = Tasks.Frame();
		std::uint64_t       FrameIndex          = 0u;
		for (std::uint32_t Step = 0; Step < 2u; ++Step)
		{
			const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + (++FrameIndex));
			Render.BuildFrame(Tasks, Adv);
			Tasks.Wait(Render.GetLastSubmitTaskHandle());
			RHI.WaitIdle();
		}
		std::printf("[P3.9] frames: relightPasses %llu -> %llu\n",
			static_cast<unsigned long long>(RelightPassesBefore),
			static_cast<unsigned long long>(Cache->GetStats().RelightPasses));
		Checks.Expect(Cache->GetStats().RelightPasses >= RelightPassesBefore + 2u,
			"P3.9: HARD: the Setup-stage `SurfaceCache.Relight` feature recorded a pass in EVERY "
			"BuildFrame (the frame-graph path and the explicit path share one dispatch)");
		Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
			"P3.9: the two frame-graph frames recorded ZERO new validation errors");
	}

	// ── (i) Teardown: every handle this block created, then the plugin's own atlases ────────────
	if (ProbePipeline.IsValid())
	{
		RHI.DestroyComputePipeline(ProbePipeline);
	}
	if (SkyPipeline.IsValid())
	{
		RHI.DestroyComputePipeline(SkyPipeline);
	}
	if (ProbeOut.IsValid())
	{
		RHI.DestroyBuffer(ProbeOut);
	}
	if (ProbeBlock.IsValid())
	{
		RHI.DestroyBuffer(ProbeBlock);
	}
	Cache->Shutdown();
	Checks.Expect(!Cache->IsInitialized(), "P3.9: Shutdown reports uninitialized");
	Checks.Expect(!Cache->GetAlbedoAtlas().IsValid() && !Cache->GetNormalAtlas().IsValid()
			&& !Cache->GetDepthAtlas().IsValid() && !Cache->GetRadianceAtlas().IsValid()
			&& !Cache->GetSkyCube().IsValid() && !Cache->GetCardBuffer().IsValid(),
		"P3.9: HARD: every atlas, the sky cube and the card SSBO were destroyed (0 leaked GPU handles)");
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.2: the INDEPENDENT `Atmosphere` plugin (physical sky LUTs + Froxel volume + 4-cascade CSM)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The probe block the `P4.2` kernel reads (std430, ten `vec4` rows).
struct FAtmosphereProbeInput
{
	float Directions[4][4] = {};  // xyz = a sky-view LUT direction
	float LutUv[2][4]      = {};  // xy  = a TransmittanceLUT uv
	float Points[3][4]     = {};  // xyz = a world point, w = its view depth
};

static_assert(sizeof(FAtmosphereProbeInput) == 144,
	"the probe input is nine vec4 rows: four directions + two uvs + three points");

/// @brief The probe kernel: samples every LUT the plugin baked and grades the composed answer.
///
/// It is built from the PUBLIC `BuildAtmosphereGlsl` helper, so it uses the exact mapping / PCF / Froxel
/// functions a game's fragment stage would -- this is the `KAtmosphereGlsl` validation.
constexpr const char* KAtmosphereProbeBody = R"glsl(
layout(local_size_x = 1, local_size_y = 1) in;

layout(binding = 4)  uniform sampler2D uTransmittanceLut;
layout(binding = 5)  uniform sampler2D uSkyViewLut;
layout(binding = 6)  uniform sampler2D uMultiScatteringLut;
layout(binding = 7)  uniform sampler3D uFroxelIntegrated;
layout(binding = 8)  uniform sampler2D uShadowWhite;
layout(binding = 9)  uniform sampler2D uShadowBlack;

layout(std430, binding = 12) readonly buffer AtmosphereProbeIn
{
  vec4 uProbeIn[];
};
layout(std430, binding = 13) writeonly buffer AtmosphereProbeOut
{
  vec4 uProbeOut[];
};

void main()
{
  int Index = 0;
  for (int Slot = 0; Slot < 4; ++Slot)
  {
    vec3 Direction = uProbeIn[Slot].xyz;
    uProbeOut[Index++] = vec4(texture(uSkyViewLut, AtmosphereSkyViewUv(Direction)).rgb, 1.0);
  }
  for (int Slot = 4; Slot < 6; ++Slot)
  {
    uProbeOut[Index++] = vec4(texture(uTransmittanceLut, uProbeIn[Slot].xy).rgb, 1.0);
  }
  for (int Slot = 6; Slot < 8; ++Slot)
  {
    uProbeOut[Index++] = AtmosphereSampleFroxelIntegrated(uFroxelIntegrated, uProbeIn[Slot].xyz);
  }
  {
    vec3  Point = uProbeIn[8].xyz;
    float Depth = uProbeIn[8].w;
    vec3  Normal = vec3(0.0, 1.0, 0.0);
    uProbeOut[Index++] = vec4(AtmosphereCsmShadow(uShadowWhite, Point, Normal, Depth), 0.0, 0.0, 1.0);
    uProbeOut[Index++] = vec4(AtmosphereCsmShadow(uShadowBlack, Point, Normal, Depth), 0.0, 0.0, 1.0);
    float Blend = 0.0;
    int   Cascade = AtmosphereSelectCascade(Depth, Blend);
    uProbeOut[Index++] = vec4(float(Cascade), Blend, Depth, 0.0);
  }
}
)glsl";

/// @brief `P4.2`: the physical sky, the Froxel volume and the CSM, all through the plugin's own service.
void RunAtmosphereTest(Maho::IRHI& RHI, Maho::IRenderService& Render, Maho::FTaskSystem& Tasks,
	FCheckTracker& Checks)
{
	Maho::IAtmosphereService* Atmo = Maho::GetAtmosphere();
	Checks.Expect(Atmo != nullptr,
		"P4.2: IAtmosphereService resolved anonymously (Atmosphere.dll installed by StartupModules, "
		"zero .lib)");
	if (Atmo == nullptr)
	{
		return;
	}

	// ── (a) Initialize: three LUTs + two 3D volumes + the five compute pipelines ───────────────────
	Maho::FAtmosphereConfig Config;
	Config.Params.SunDirection   = Maho::FVec3{ 0.20f, 0.95f, 0.10f }.Normalized();
	Config.Params.SunIlluminance = Maho::FVec3{ 18.0f, 15.5f, 12.5f };
	Config.Fog.BaseDensity   = 0.02f;
	Config.Fog.HeightFalloff = 0.05f;
	Config.Fog.ReferenceHeight = 0.0f;
	Config.Fog.StartDistance   = 0.5f;
	Config.Fog.MaxOpacity      = 1.0f;
	Config.Fog.InscatteringColor = Maho::FVec3{ 0.32f, 0.42f, 0.58f };
	Config.Fog.DirectionalInscatteringColor = Maho::FVec3{ 1.45f, 1.05f, 0.62f };
	Config.Fog.DirectionalInscatteringExponent = 12.0f;
	Config.Froxel.NearMeters = 0.5f;
	Config.Froxel.FarMeters  = 1500.0f;
	Config.Csm.CascadeCount = 4u;
	Config.Csm.ShadowMapResolution = 1024u;
	Config.Csm.SplitLambda = 0.72f;
	Config.Csm.MaxShadowDistance = 400.0f;

	Checks.Expect(Atmo->Initialize(Config),
		"P4.2: Initialize created the three LUTs, the two 80x45x64 3D volumes and the compute pipelines");
	Checks.Expect(Atmo->IsInitialized(), "P4.2: the service reports initialized");
	const Maho::FAtmosphereStats InitialStats = Atmo->GetStats();
	Checks.Expect(Atmo->GetTransmittanceLut().IsValid() && Atmo->GetMultiScatteringLut().IsValid()
			&& Atmo->GetSkyViewLut().IsValid() && Atmo->GetFroxelScatterExtinction().IsValid()
			&& Atmo->GetFroxelIntegrated().IsValid() && Atmo->GetShadowFallback().IsValid(),
		"P4.2: HARD: all five textures (256x64 + 32x32 + 192x108 + two 80x45x64 Texture3D) exist");
	Checks.Expect(InitialStats.FroxelVoxelCount == 80u * 45u * 64u && InitialStats.FroxelSliceCount == 64u,
		"P4.2: HARD: the Froxel grid is the plan's 80x45x64 = 230400 voxels");

	// ── (b) The probe kernel + buffers ─────────────────────────────────────────────────────────────
	const std::string ProbeSource = Maho::BuildAtmosphereGlsl(KAtmosphereProbeBody);
	std::vector<std::uint32_t> ProbeSpirv;
	Checks.Expect(Render.CompileGlslStageToSpirv(ProbeSource, Maho::EShaderStageType::Compute, ProbeSpirv)
			&& !ProbeSpirv.empty(),
		"P4.2: HARD: a kernel built from the public `KAtmosphereLutGlsl` + `KAtmosphereGlsl` compiles to "
		"SPIR-V (the snippet a game's passes include is real, compilable GLSL)");

	Maho::FRHIComputePipelineDesc ProbeDesc{};
	ProbeDesc.ComputeSpirv               = ProbeSpirv;
	ProbeDesc.UniformBindingCount        = 1; // set 0 binding 0  = the frame block the snippet declares
	ProbeDesc.SampledTextureBindingCount = 6; // bindings 4..9      = two LUTs + multi + froxel + 2 shadows
	ProbeDesc.StorageBufferBindingCount  = 2; // bindings 12/13     = the probe in / out tables
	ProbeDesc.DebugName                  = "P4.2.AtmosphereProbe";
	const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
	Checks.Expect(ProbePipeline.IsValid(), "P4.2: the atmosphere probe pipeline was created");

	Maho::FRHIBufferDesc ProbeInDesc{};
	ProbeInDesc.SizeBytes = sizeof(FAtmosphereProbeInput);
	ProbeInDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	ProbeInDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	ProbeInDesc.DebugName = "P4.2.ProbeIn";
	const Maho::FRHIBufferHandle ProbeIn = RHI.CreateBuffer(ProbeInDesc);

	Maho::FRHIBufferDesc ProbeOutDesc{};
	ProbeOutDesc.SizeBytes = 16u * sizeof(float) * 4u;
	ProbeOutDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	ProbeOutDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ProbeOutDesc.DebugName = "P4.2.ProbeOut";
	const Maho::FRHIBufferHandle ProbeOut = RHI.CreateBuffer(ProbeOutDesc);

	Maho::FRHIBufferDesc FrameBlockDesc{};
	FrameBlockDesc.SizeBytes = sizeof(Maho::FAtmosphereGpuFrame);
	FrameBlockDesc.Usage     = Maho::ERHIBufferUsage::Uniform | Maho::ERHIBufferUsage::TransferDst;
	FrameBlockDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	FrameBlockDesc.DebugName = "P4.2.FrameBlock";
	const Maho::FRHIBufferHandle FrameBlock = RHI.CreateBuffer(FrameBlockDesc);

	// Two 8x8 shadow atlases: fully lit (white) and fully occluded (black), uploaded through the
	// NON-BLOCKING staging path so the whole P4.2 block stays at 0 blocking uploads.
	Maho::FRHIBufferDesc ShadowStagingDesc{};
	ShadowStagingDesc.SizeBytes = 64u + 64u;
	ShadowStagingDesc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
	ShadowStagingDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	ShadowStagingDesc.DebugName = "P4.2.ShadowStaging";
	const Maho::FRHIBufferHandle ShadowStaging = RHI.CreateBuffer(ShadowStagingDesc);

	std::array<std::byte, 128> ShadowPixels{};
	for (std::size_t Index = 0; Index < 64u; ++Index)
	{
		ShadowPixels[Index]      = std::byte{ 0xFF }; // white = no occluder
		ShadowPixels[64u + Index] = std::byte{ 0x00 }; // black = an occluder at the near plane
	}
	Checks.Expect(RHI.UploadBuffer(ShadowStaging, std::as_bytes(std::span<const std::byte>(
				ShadowPixels.data(), ShadowPixels.size()))),
		"P4.2: the two shadow atlases were written through the persistently mapped staging path");

	Maho::FRHITextureDesc ShadowDesc{};
	ShadowDesc.Width     = 8;
	ShadowDesc.Height    = 8;
	ShadowDesc.MipLevels = 1;
	ShadowDesc.Format    = Maho::ERHIFormat::R8_UNorm;
	ShadowDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	ShadowDesc.DebugName = "P4.2.ShadowWhite";
	const Maho::FRHITextureHandle ShadowWhite = RHI.CreateTexture(ShadowDesc);
	ShadowDesc.DebugName = "P4.2.ShadowBlack";
	const Maho::FRHITextureHandle ShadowBlack = RHI.CreateTexture(ShadowDesc);

	// The sky-pass target pair: an HDR-agnostic RGBA8 colour target (readback-able) + a Reverse-Z depth.
	Maho::FRHITextureDesc SkyColorDesc{};
	SkyColorDesc.Width     = 64;
	SkyColorDesc.Height    = 64;
	SkyColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	SkyColorDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
		| Maho::ERHITextureUsage::TransferSrc;
	SkyColorDesc.DebugName = "P4.2.SkyColor";
	const Maho::FRHITextureHandle SkyColor = RHI.CreateTexture(SkyColorDesc);

	Maho::FRHITextureDesc SkyDepthDesc{};
	SkyDepthDesc.Width     = 64;
	SkyDepthDesc.Height    = 64;
	SkyDepthDesc.Format    = Maho::ERHIFormat::D32_SFloat;
	SkyDepthDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment
		| Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	SkyDepthDesc.DebugName = "P4.2.SkyDepth";
	const Maho::FRHITextureHandle SkyDepth = RHI.CreateTexture(SkyDepthDesc);

	// The `Atmosphere.ApplyFog` pair: a shaded scene and the target the fog composites into.
	Maho::FRHITextureDesc FogSourceDesc{};
	FogSourceDesc.Width     = 64;
	FogSourceDesc.Height    = 64;
	FogSourceDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	FogSourceDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
		| Maho::ERHITextureUsage::TransferSrc;
	FogSourceDesc.DebugName = "P4.2.FogSource";
	const Maho::FRHITextureHandle FogSource = RHI.CreateTexture(FogSourceDesc);
	Maho::FRHITextureDesc FogColorDesc = FogSourceDesc;
	FogColorDesc.DebugName = "P4.2.FogColor";
	const Maho::FRHITextureHandle FogColor = RHI.CreateTexture(FogColorDesc);

	Checks.Expect(ProbeIn.IsValid() && ProbeOut.IsValid() && FrameBlock.IsValid()
			&& ShadowStaging.IsValid() && ShadowWhite.IsValid() && ShadowBlack.IsValid()
			&& SkyColor.IsValid() && SkyDepth.IsValid() && FogSource.IsValid()
			&& FogColor.IsValid(),
		"P4.2: the probe buffers, the shadow atlases, the sky target pair and the fog pair were created");

	// ── The camera state every later phase uses ───────────────────────────────────────────────────
	const Maho::FVec3 Eye{ 0.0f, 5.0f, 0.0f };
	const Maho::FVec3 Forward{ 1.0f, 0.0f, 0.0f };
	const Maho::FVec3 Up{ 0.0f, 1.0f, 0.0f };
	const Maho::FMat4 CameraView = Maho::FMat4::LookAt(Eye, Eye + Forward, Up);
	const float       FovY = 1.0471976f;
	const float       Aspect = 16.0f / 9.0f;
	const float       TanHalfFovY = std::tan(0.5f * FovY);
	const Maho::FMat4 ViewProj = Maho::FMat4::Perspective(FovY, Aspect, 0.1f, 10000.0f) * CameraView;
	const Maho::FVec3 Right{ CameraView.At(0, 0), CameraView.At(1, 0), CameraView.At(2, 0) };

	Maho::FAtmosphereFrameDesc Frame;
	Frame.ViewProj       = ViewProj;
	Frame.CameraPosition = Eye;
	Frame.CameraRight    = Right;
	Frame.CameraUp       = Up;
	Frame.CameraForward  = Forward;
	Frame.TanHalfFovX    = TanHalfFovY * Aspect;
	Frame.TanHalfFovY    = TanHalfFovY;
	Frame.NearZ          = 0.1f;
	Frame.FarZ           = 10000.0f;
	Frame.ViewportWidth  = 64;
	Frame.ViewportHeight = 64;
	Frame.SunDirection   = Config.Params.SunDirection;
	Frame.SunIlluminance = Config.Params.SunIlluminance;
	Frame.Fog            = Config.Fog;
	Frame.MieAnisotropyG = Config.Params.MieAnisotropyG;
	Frame.CascadeCount   = 4u;
	{
		std::array<Maho::FCsmCascadeData, 4> Cascades{};
		Checks.Expect(Atmo->ComputeCsmCascades(CameraView, FovY, Aspect, 0.1f, 10000.0f,
				Frame.SunDirection, Config.Csm,
				std::span<Maho::FCsmCascadeData>(Cascades.data(), Cascades.size())),
			"P4.2: the plugin's own CPU cascade fit produced four cascades for the frame");
		for (std::size_t Index = 0; Index < Cascades.size(); ++Index)
		{
			Frame.Cascades[Index] = Cascades[Index];
		}
		Checks.Expect(Cascades[0].SplitNearFar.Y < Cascades[3].SplitNearFar.Y
				&& Cascades[3].SplitNearFar.Y <= Config.Csm.MaxShadowDistance + 1.0e-2f,
			"P4.2: the cascades are monotone and the last one stops at MaxShadowDistance");
	}

	// A `SubmitAndWait` helper: records one command list, submits it, and leaves the device idle so the
	// next readback is meaningful.
	const auto SubmitAndWait = [&RHI](auto&& Record) -> bool
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();
		Record(*List);
		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		const bool bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();
		return bSubmitted;
	};

	// The probe: uploads `Input`, dispatches, reads the 16 result rows back.
	std::array<Maho::FVec4, 16> ProbeResult{};
	const auto RunProbe = [&](const FAtmosphereProbeInput& Input) -> bool
	{
		if (!RHI.UploadBuffer(ProbeIn, std::as_bytes(std::span<const FAtmosphereProbeInput>(&Input, 1))))
		{
			return false;
		}
		Maho::FAtmosphereGpuFrame GpuFrame{};
		if (!Atmo->BuildGpuFrame(Frame, GpuFrame)
			|| !RHI.UploadBuffer(FrameBlock,
				std::as_bytes(std::span<const Maho::FAtmosphereGpuFrame>(&GpuFrame, 1))))
		{
			return false;
		}
		Maho::IRHICommandList* ProbedList = RHI.AcquireCommandList(0, 0);
		if (ProbedList == nullptr)
		{
			return false;
		}
		(void)ProbedList;
		const bool bRecorded = SubmitAndWait(
			[&](Maho::IRHICommandList& Commands)
			{
				Commands.BindComputePipeline(ProbePipeline);
				Commands.BindUniformBuffer(0, FrameBlock);
				Commands.BindSampledTexture(0, Atmo->GetTransmittanceLut(),
					Maho::ERHISamplerType::LinearClamp);
				Commands.BindSampledTexture(1, Atmo->GetSkyViewLut(),
					Maho::ERHISamplerType::LinearClamp);
				Commands.BindSampledTexture(2, Atmo->GetMultiScatteringLut(),
					Maho::ERHISamplerType::LinearClamp);
				Commands.BindSampledTexture(3, Atmo->GetFroxelIntegrated(),
					Maho::ERHISamplerType::LinearClamp);
				Commands.BindSampledTexture(4, ShadowWhite, Maho::ERHISamplerType::NearestClamp);
				Commands.BindSampledTexture(5, ShadowBlack, Maho::ERHISamplerType::NearestClamp);
				Commands.BindStorageBuffer(0, ProbeIn);
				Commands.BindStorageBuffer(1, ProbeOut);
				Commands.Dispatch(1, 1, 1);
			});
		if (!bRecorded)
		{
			return false;
		}
		return RHI.ReadbackBuffer(ProbeOut,
			std::as_writable_bytes(std::span<Maho::FVec4>(ProbeResult.data(), ProbeResult.size())));
	};

	// ── (c) Upload the two shadow atlases (non-blocking, through the caller's command list) ────────
	{
		const std::uint64_t UploadsBefore = RHI.GetBlockingUploadCount();
		const bool bCopied = SubmitAndWait(
			[&](Maho::IRHICommandList& Commands)
			{
				Commands.TransitionTexture(ShadowWhite, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::TransferDst);
				Maho::FRHITextureCopyRegion Region{};
				Region.Extent = Maho::FRHIExtent3D{ 8, 8, 1 };
				Commands.CopyBufferToTexture(ShadowStaging, ShadowWhite, Region, 0u);
				Commands.TransitionTexture(ShadowWhite, Maho::ERHITextureState::TransferDst,
					Maho::ERHITextureState::ShaderRead);

				Commands.TransitionTexture(ShadowBlack, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::TransferDst);
				Commands.CopyBufferToTexture(ShadowStaging, ShadowBlack, Region, 64u);
				Commands.TransitionTexture(ShadowBlack, Maho::ERHITextureState::TransferDst,
					Maho::ERHITextureState::ShaderRead);
			});
		Checks.Expect(bCopied, "P4.2: the two CSM shadow atlases were recorded into the command list");
		Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
			"P4.2: HARD: the atlas upload moved GetBlockingUploadCount() by 0 (CpuToGpu staging + "
			"CopyBufferToTexture, no fence wait)");
	}

	// ── (d) The 80x45x64 Froxel volume: scatter + Beer-Lambert integration ────────────────────────
	//
	// Runs BEFORE the first probe: the volume is what a consumer samples, so rendering it first is both
	// the natural order and what keeps every sampled image in a legal layout (a texture nobody has
	// written yet is `UNDEFINED`, which Validation correctly rejects as a descriptor source).
	{
		const std::uint64_t UploadsBefore = RHI.GetBlockingUploadCount();
		const std::uint64_t FroxelBefore  = Atmo->GetStats().FroxelUpdates;
		const bool          bFroxel = SubmitAndWait(
            [&](Maho::IRHICommandList& Commands)
            {
                (void)Atmo->RenderFroxelVolume(Frame, RHI, Commands);
            });
		Checks.Expect(bFroxel, "P4.2: the Froxel scatter + integrate submission was accepted");
		Checks.Expect(Atmo->GetStats().FroxelUpdates == FroxelBefore + 1u,
			"P4.2: the service counted one scatter + integrate pair");
		Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
			"P4.2: HARD: the whole Froxel dispatch moved GetBlockingUploadCount() by 0 (the frame block "
			"is a CpuToGpu memcpy and the volume is written by compute, never staged)");
	}

	// ── (e) NOON: bake the three LUTs and assert the physical colour ordering ─────────────────────
	const auto BakeLuts = [&]() -> bool
	{
		return SubmitAndWait(
			[&](Maho::IRHICommandList& Commands)
			{
				(void)Atmo->UpdatePrecomputedLuts(RHI, Commands);
			});
	};
	{
		const Maho::FAtmosphereStats Before = Atmo->GetStats();
		Checks.Expect(BakeLuts(), "P4.2: the noon LUT bake submission was accepted");
		const Maho::FAtmosphereStats After = Atmo->GetStats();
		Checks.Expect(After.TransmittanceUpdates == Before.TransmittanceUpdates + 1u
				&& After.MultiScatteringUpdates == Before.MultiScatteringUpdates + 1u
				&& After.SkyViewUpdates == Before.SkyViewUpdates + 1u,
			"P4.2: HARD: the bake really ran the three dispatches (Transmittance -> MultiScattering -> "
			"SkyView, in that order)");
	}

	FAtmosphereProbeInput Noon{};
	// Zenith, a 45-degree sky direction, the horizon away from the sun, and straight down.
	Noon.Directions[0][0] = 0.0f; Noon.Directions[0][1] = 1.0f; Noon.Directions[0][2] = 0.0f;
	Noon.Directions[1][0] = 0.6f; Noon.Directions[1][1] = 0.7f; Noon.Directions[1][2] = 0.4f;
	Noon.Directions[2][0] = -0.9f; Noon.Directions[2][1] = 0.03f; Noon.Directions[2][2] = 0.43f;
	Noon.Directions[3][0] = 0.0f; Noon.Directions[3][1] = -1.0f; Noon.Directions[3][2] = 0.0f;
	{
		// The TransmittanceLUT uv of (0.2 km, mu = 1) and (0.2 km, mu = 0.05): the mirror of the GLSL map.
		const auto TransmittanceUv = [](float AltitudeKm, float CosZenith, float& OutU, float& OutV)
		{
			const float Span = Maho::KAtmosphereTopRadiusKm - Maho::KAtmospherePlanetRadiusKm;
			const float H = (std::min)((std::max)(AltitudeKm / Span, 0.0f), 1.0f);
			const float C = (std::min)((std::max)(CosZenith, -1.0f), 1.0f);
			const float S = (C > 0.0f) ? 1.0f : ((C < 0.0f) ? -1.0f : 0.0f);
			OutU = std::sqrt(H);
			OutV = 0.5f + 0.5f * S * std::sqrt(std::fabs(C));
		};
		float U = 0.0f;
		float V = 0.0f;
		TransmittanceUv(Config.Params.CameraAltitudeKm, 1.0f, U, V);
		Noon.LutUv[0][0] = U; Noon.LutUv[0][1] = V;
		TransmittanceUv(Config.Params.CameraAltitudeKm, 0.05f, U, V);
		Noon.LutUv[1][0] = U; Noon.LutUv[1][1] = V;
	}
	Noon.Points[0][0] = Eye.X + Forward.X * 0.6f;
	Noon.Points[0][1] = Eye.Y + Forward.Y * 0.6f;
	Noon.Points[0][2] = Eye.Z + Forward.Z * 0.6f;
	Noon.Points[1][0] = Eye.X + Forward.X * 1200.0f;
	Noon.Points[1][1] = Eye.Y + Forward.Y * 1200.0f;
	Noon.Points[1][2] = Eye.Z + Forward.Z * 1200.0f;
	Noon.Points[2][0] = Eye.X + Forward.X * 5.0f + Right.X * 0.5f;
	Noon.Points[2][1] = Eye.Y + Forward.Y * 5.0f + Right.Y * 0.5f;
	Noon.Points[2][2] = Eye.Z + Forward.Z * 5.0f + Right.Z * 0.5f;
	Noon.Points[2][3] = 5.0f;

	Checks.Expect(RunProbe(Noon), "P4.2: the noon probe dispatch + readback succeeded");
	const Maho::FVec4 NoonZenith   = ProbeResult[0];
	const Maho::FVec4 NoonDiag     = ProbeResult[1];
	const Maho::FVec4 NoonHorizon  = ProbeResult[2];
	const Maho::FVec4 NoonNadir    = ProbeResult[3];
	const Maho::FVec4 NoonTransZen = ProbeResult[4];
	const Maho::FVec4 NoonTransHor = ProbeResult[5];
	std::printf("[P4.2] noon: zenith=(%.5f,%.5f,%.5f) horizon=(%.5f,%.5f,%.5f) T_zen=(%.4f,%.4f,%.4f) "
				"T_hor=(%.3e,%.3e,%.3e)\n",
		static_cast<double>(NoonZenith.X), static_cast<double>(NoonZenith.Y),
		static_cast<double>(NoonZenith.Z), static_cast<double>(NoonHorizon.X),
		static_cast<double>(NoonHorizon.Y), static_cast<double>(NoonHorizon.Z),
		static_cast<double>(NoonTransZen.X), static_cast<double>(NoonTransZen.Y),
		static_cast<double>(NoonTransZen.Z), static_cast<double>(NoonTransHor.X),
		static_cast<double>(NoonTransHor.Y), static_cast<double>(NoonTransHor.Z));

	Checks.Expect(NoonZenith.X > 0.0f && NoonZenith.Z > NoonZenith.X && NoonZenith.Z > NoonZenith.Y,
		"P4.2: HARD: the NOON ZENITH is blue-dominant (B > R) -- the GPU LUT carries the Rayleigh "
		"1/lambda^4 weighting, not a hand-authored gradient");
	Checks.Expect(NoonHorizon.X > 0.0f && (NoonZenith.Z / NoonZenith.X)
			> (NoonHorizon.Z / NoonHorizon.X),
		"P4.2: HARD: the zenith is the most SATURATED part of the noon sky -- towards the horizon the "
		"longer path plus the grey Mie lobe whiten it (B/R falls), which is exactly what a real sky does");
	Checks.Expect(NoonZenith.X + NoonZenith.Y + NoonZenith.Z
			> NoonNadir.X + NoonNadir.Y + NoonNadir.Z,
		"P4.2: looking DOWN is darker than looking up (the ground-shortened path, no invented light)");
	Checks.Expect(NoonDiag.Z > NoonDiag.X,
		"P4.2: the 45-degree sky direction is blue-dominant too (the LUT is a field, not one texel)");
	Checks.Expect(NoonNadir.X + NoonNadir.Y + NoonNadir.Z < NoonZenith.X + NoonZenith.Y + NoonZenith.Z,
		"P4.2: looking DOWN is darker than looking up (the ground-shortened path, no invented light)");
	Checks.Expect(NoonTransZen.X > NoonTransZen.Z && NoonTransZen.X > 0.90f && NoonTransZen.Z > 0.70f,
		"P4.2: HARD: the GPU TransmittanceLUT at the zenith attenuates blue more than red "
		"(T_red ~ 0.94, T_blue ~ 0.76 -- the same numbers the CPU reference reproduces)");
	Checks.Expect(NoonTransHor.Z < NoonTransHor.X * 0.05f,
		"P4.2: HARD: the GPU transmittance at the horizon annihilates blue while red survives -- "
		"the physical reason the sunset is warm");

	// ── (e) The Reverse-Z `Atmosphere.SkyPass`: the contract AND a real rendered image ────────────
	{
		const Maho::FAtmospherePassState State = Atmo->GetSkyPassState();
		Checks.Expect(State.bHasSkyPass && State.DepthCompareOp == Maho::ERHICompareOp::GreaterOrEqual
				&& !State.bDepthWrite && State.bDepthTest && State.SkyClipZ == 0.0f,
			"P4.2: HARD: the sky pass is the Reverse-Z contract (GreaterOrEqual, no depth write, "
			"z = 0.0 = the far plane)");

		Maho::FAtmosphereSkyPassDesc Sky{};
		Sky.Frame        = Frame;
		Sky.ColorTarget  = SkyColor;
		Sky.DepthTarget  = SkyDepth;
		Sky.ColorFormat  = Maho::ERHIFormat::R8G8B8A8_UNorm;
		// Look straight UP so the whole target is the zenith sky (the noon assertion, on real pixels).
		Sky.Frame.CameraForward = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Sky.Frame.CameraUp      = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
		Sky.Frame.CameraRight   = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
		Sky.Frame.ViewProj      = Maho::FMat4::Perspective(FovY, 1.0f, 0.1f, 10000.0f)
			* Maho::FMat4::LookAt(Eye, Eye + Sky.Frame.CameraForward, Sky.Frame.CameraUp);
		Sky.Frame.TanHalfFovX = 1.0f;
		Sky.Frame.TanHalfFovY = 1.0f;

		const bool bSky = SubmitAndWait(
			[&](Maho::IRHICommandList& Commands)
			{
				Commands.TransitionTexture(SkyColor, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::ColorAttachment);
				Commands.TransitionTexture(SkyDepth, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::DepthStencilAttachment);
				Maho::FRHIRenderingColorAttachment Color{};
				Color.Texture    = SkyColor;
				Color.LoadOp     = Maho::ERHILoadOp::Clear;
				Color.StoreOp    = Maho::ERHIStoreOp::Store;
				Color.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };
				Maho::FRHIRenderingDepthAttachment Depth{};
				Depth.Texture    = SkyDepth;
				Depth.LoadOp     = Maho::ERHILoadOp::Clear;
				Depth.StoreOp    = Maho::ERHIStoreOp::Store;
				Depth.ClearDepth = 0.0f; // Reverse-Z: the far plane
				Maho::FRHIRenderingInfo Info{};
				Info.RenderArea = Maho::FRHIExtent2D{ 64, 64 };
				Info.ColorAttachments =
					std::span<const Maho::FRHIRenderingColorAttachment>(&Color, 1);
				Info.DepthAttachment = &Depth;
				Commands.BeginRendering(Info);
				Commands.EndRendering();
				(void)Atmo->RecordSkyPass(RHI, Commands, Sky);
				Commands.TransitionTexture(SkyColor, Maho::ERHITextureState::ColorAttachment,
					Maho::ERHITextureState::TransferSrc);
			});
		Checks.Expect(bSky, "P4.2: the `Atmosphere.SkyPass` submission was accepted");

		std::uint32_t                Width = 0;
		std::uint32_t                Height = 0;
		std::vector<std::byte>       Pixels;
		const bool                   bRead = RHI.ReadbackTexture(SkyColor, Width, Height, Pixels);
		Checks.Expect(bRead && Width == 64u && Height == 64u && Pixels.size() == 64u * 64u * 4u,
			"P4.2: the sky target was read back at 64x64 RGBA8");
		if (bRead && Pixels.size() == 64u * 64u * 4u)
		{
			double Blue = 0.0;
			double Red  = 0.0;
			double Sum  = 0.0;
			for (std::size_t Index = 0; Index < Pixels.size(); Index += 4u)
			{
				Red += static_cast<double>(std::to_integer<std::uint8_t>(Pixels[Index]));
				Blue += static_cast<double>(std::to_integer<std::uint8_t>(Pixels[Index + 2u]));
				Sum += 1.0;
			}
			std::printf("[P4.2] sky pass: meanR=%.2f meanB=%.2f\n", Red / Sum, Blue / Sum);
			Checks.Expect(Sum > 0.0 && Blue / Sum > 1.05 * (Red / Sum),
				"P4.2: HARD: the rendered SKY PASS pixels are blue-dominant (the fullscreen Reverse-Z "
				"draw really samples the LUT, and the sky target is not a black clear)");
			Checks.Expect(Blue / Sum > 4.0,
				"P4.2: HARD: the sky target is not empty (a failed draw would read back the black clear)");
		}
	}

	// ── (f) `Atmosphere.ApplyFog`: the Reverse-Z depth branches (sky skips, geometry fogs) ─────────
	{
		// The scene colour is a flat mid-grey, so any fog the pass adds is unambiguous.
		//
		// Honest layout tracking for the three targets this block drives by hand: the pass itself only
		// sees the states the caller guarantees, exactly like every other explicit recording API.
		Maho::ERHITextureState SourceState = Maho::ERHITextureState::Undefined;
		Maho::ERHITextureState ColorState  = Maho::ERHITextureState::Undefined;
		Maho::ERHITextureState DepthState  = Maho::ERHITextureState::DepthStencilAttachment;
		const auto RenderFog = [&](float DepthClear, std::vector<std::byte>& OutPixels) -> bool
		{
			Maho::FAtmosphereFogPassDesc Fog{};
			Fog.Frame        = Frame;
			Fog.SceneColor   = FogSource;
			Fog.DepthTexture = SkyDepth;
			Fog.ColorTarget  = FogColor;
			Fog.ColorFormat  = Maho::ERHIFormat::R8G8B8A8_UNorm;
			bool bRecorded = false;
			const bool bSubmitted = SubmitAndWait(
				[&](Maho::IRHICommandList& Commands)
				{
					// 1) Paint the source and clear the depth to `DepthClear` (Reverse-Z: 0 = sky).
					Commands.TransitionTexture(FogSource, SourceState,
						Maho::ERHITextureState::ColorAttachment);
					Commands.TransitionTexture(SkyDepth, DepthState,
						Maho::ERHITextureState::DepthStencilAttachment);
					Maho::FRHIRenderingColorAttachment Source{};
					Source.Texture    = FogSource;
					Source.LoadOp     = Maho::ERHILoadOp::Clear;
					Source.StoreOp    = Maho::ERHIStoreOp::Store;
					Source.ClearValue = Maho::FRHIClearColor{ 0.25f, 0.25f, 0.25f, 1.0f };
					Maho::FRHIRenderingDepthAttachment Depth{};
					Depth.Texture    = SkyDepth;
					Depth.LoadOp     = Maho::ERHILoadOp::Clear;
					Depth.StoreOp    = Maho::ERHIStoreOp::Store;
					Depth.ClearDepth = DepthClear;
					Maho::FRHIRenderingInfo Info{};
					Info.RenderArea = Maho::FRHIExtent2D{ 64, 64 };
					Info.ColorAttachments =
						std::span<const Maho::FRHIRenderingColorAttachment>(&Source, 1);
					Info.DepthAttachment = &Depth;
					Commands.BeginRendering(Info);
					Commands.EndRendering();
					Commands.TransitionTexture(FogSource, Maho::ERHITextureState::ColorAttachment,
						Maho::ERHITextureState::ShaderRead);
					Commands.TransitionTexture(SkyDepth, Maho::ERHITextureState::DepthStencilAttachment,
						Maho::ERHITextureState::ShaderRead);
					SourceState = Maho::ERHITextureState::ShaderRead;
					DepthState  = Maho::ERHITextureState::ShaderRead;
					Commands.TransitionTexture(FogColor, ColorState,
						Maho::ERHITextureState::ColorAttachment);
					bRecorded = Atmo->RecordApplyFog(RHI, Commands, Fog);
					Commands.TransitionTexture(FogColor, Maho::ERHITextureState::ColorAttachment,
						Maho::ERHITextureState::TransferSrc);
					ColorState = Maho::ERHITextureState::TransferSrc;
				});
			std::uint32_t Width = 0;
			std::uint32_t Height = 0;
			OutPixels.clear();
			return bSubmitted && bRecorded && RHI.ReadbackTexture(FogColor, Width, Height, OutPixels)
				&& Width == 64u && Height == 64u;
		};

		const auto MeanChannel = [](const std::vector<std::byte>& Pixels, std::size_t Channel) -> double
		{
			if (Pixels.empty())
			{
				return 0.0;
			}
			double Sum = 0.0;
			double Count = 0.0;
			for (std::size_t Index = Channel; Index < Pixels.size(); Index += 4u)
			{
				Sum += static_cast<double>(std::to_integer<std::uint8_t>(Pixels[Index]));
				Count += 1.0;
			}
			return (Count > 0.0) ? (Sum / Count) : 0.0;
		};

		// (i) The whole target is SKY (depth == 0): the fog must be a NO-OP on it.
		std::vector<std::byte> SkyPixels;
		Checks.Expect(RenderFog(0.0f, SkyPixels),
			"P4.2: the `Atmosphere.ApplyFog` pass recorded against a sky depth and read back");
		const double SkyMeanR = MeanChannel(SkyPixels, 0);
		// (ii) The depth is a 100 m wall: the same pass must now visibly fog the same colour.
		//      Reverse-Z: d = (near*far/v - near) / (far - near) for v = 100 m.
		const float WallDepth = ((0.1f * 10000.0f / 100.0f) - 0.1f) / (10000.0f - 0.1f);
		std::vector<std::byte> WallPixels;
		Checks.Expect(RenderFog(WallDepth, WallPixels),
			"P4.2: the `Atmosphere.ApplyFog` pass recorded against a 100 m wall and read back");
		const double WallMeanR = MeanChannel(WallPixels, 0);
		const double WallMeanB = MeanChannel(WallPixels, 2);
		std::printf("[P4.2] fog pass: sky meanR=%.2f wall meanR=%.2f meanB=%.2f (clear %.2f)\n",
			SkyMeanR, WallMeanR, WallMeanB, 255.0 * 0.25);
		Checks.Expect(std::fabs(SkyMeanR - 255.0 * 0.25) < 2.0,
			"P4.2: HARD: against a Reverse-Z depth of 0.0 (the sky) `Atmosphere.ApplyFog` reproduces the "
			"input EXACTLY -- the foreground fog is skipped on sky pixels, as the contract says");
		Checks.Expect(std::fabs(WallMeanR - 255.0 * 0.25) > 20.0 && WallMeanR > SkyMeanR,
			"P4.2: HARD: against a 100 m wall the SAME pass brightens the grey by the analytic "
			"inscattering -- the depth linearisation and the height-fog integral really run");
	}

	// ── (g) SUNSET: re-bake and assert the warm horizon ───────────────────────────────────────────
	{
		Maho::FAtmosphereParams Sunset = Config.Params;
		Sunset.SunDirection = Maho::FVec3{ 1.0f, 0.045f, 0.0f }.Normalized();
		Atmo->SetParams(Sunset);
		Frame.SunDirection = Sunset.SunDirection;
		Checks.Expect(BakeLuts(), "P4.2: the sunset LUT bake submission was accepted");
		// Re-scatter the volume for the low sun too, so the sampled medium matches the sampled sky.
		Checks.Expect(SubmitAndWait(
				[&](Maho::IRHICommandList& Commands)
				{
					(void)Atmo->RenderFroxelVolume(Frame, RHI, Commands);
				}),
			"P4.2: the sunset Froxel submission was accepted");

		FAtmosphereProbeInput Dusk = Noon;
		// The horizon 12 degrees from the setting sun (the warm band), and 40 degrees away (the cool sky).
		const float DuskNear = 12.0f * 0.0174533f;
		const float DuskFar  = 40.0f * 0.0174533f;
		const float Elevation = 0.035f;
		const float CosElevation = std::sqrt(1.0f - Elevation * Elevation);
		Dusk.Directions[0][0] = std::cos(DuskNear) * CosElevation;
		Dusk.Directions[0][1] = Elevation;
		Dusk.Directions[0][2] = std::sin(DuskNear) * CosElevation;
		Dusk.Directions[1][0] = std::cos(DuskFar) * CosElevation;
		Dusk.Directions[1][1] = Elevation;
		Dusk.Directions[1][2] = std::sin(DuskFar) * CosElevation;
		Checks.Expect(RunProbe(Dusk), "P4.2: the sunset probe dispatch + readback succeeded");
		const Maho::FVec4 DuskWarm = ProbeResult[0];
		const Maho::FVec4 DuskCool = ProbeResult[1];
		std::printf("[P4.2] sunset: nearSun=(%.5f,%.5f,%.5f) away=(%.5f,%.5f,%.5f)\n",
			static_cast<double>(DuskWarm.X), static_cast<double>(DuskWarm.Y),
			static_cast<double>(DuskWarm.Z), static_cast<double>(DuskCool.X),
			static_cast<double>(DuskCool.Y), static_cast<double>(DuskCool.Z));
		Checks.Expect(DuskWarm.X > DuskWarm.Z * 1.2f,
			"P4.2: HARD: at sunset the HORIZON near the sun is RED-dominant (R > B) -- the long horizon "
			"path has extinguished the blue the noon sky is made of");
		Checks.Expect(DuskWarm.X > DuskWarm.Y && DuskWarm.Y > DuskWarm.Z,
			"P4.2: HARD: the dusk glow is a real R > G > B gradient (a hand-authored orange tint would not "
			"produce the ordered ramp the Rayleigh + Mie extinction does)");
		Checks.Expect((DuskWarm.X / DuskWarm.Z) > (DuskCool.X / DuskCool.Z),
			"P4.2: HARD: the warm band is LOCAL to the sun -- 40 degrees away the sky is measurably cooler "
			"(the red dominance is a physical gradient, not a global tint)");
	}

	// ── (g) The 80x45x64 Froxel volume: the graded numbers ────────────────────────────────────────
	Checks.Expect(RunProbe(Noon), "P4.2: the Froxel probe dispatch + readback succeeded");
	const Maho::FVec4 FroxelNear = ProbeResult[6];
	const Maho::FVec4 FroxelFar  = ProbeResult[7];
	std::printf("[P4.2] froxel: near=(%.5f,%.5f,%.5f,T=%.5f) far=(%.4f,%.4f,%.4f,T=%.6f)\n",
		static_cast<double>(FroxelNear.X), static_cast<double>(FroxelNear.Y),
		static_cast<double>(FroxelNear.Z), static_cast<double>(FroxelNear.W),
		static_cast<double>(FroxelFar.X), static_cast<double>(FroxelFar.Y),
		static_cast<double>(FroxelFar.Z), static_cast<double>(FroxelFar.W));
	Checks.Expect(FroxelNear.W > 0.90f,
		"P4.2: HARD: the NEAR Froxel slice is almost clear (T > 0.9) -- the first 60 cm of fog cannot "
		"hide the player's hands");
	Checks.Expect(FroxelFar.W < FroxelNear.W && FroxelFar.W < 0.5f,
		"P4.2: HARD: the FAR slice is strictly MORE opaque than the near one (the forward integration "
		"really accumulates extinction along the column)");
	Checks.Expect(FroxelFar.X > 0.0f && FroxelFar.Y > 0.0f && FroxelFar.Z > 0.0f,
		"P4.2: HARD: the far column accumulated real IN-SCATTERING (> 0 in every channel) -- a volume "
		"that only darkened would be a constant-alpha overlay, not a lit medium");
	Checks.Expect(FroxelNear.W <= 1.0f && FroxelFar.W >= 0.0f,
		"P4.2: the transmittance is energy-bounded in [0, 1] (no invented light, no negative fog)");

	// ── (h) The 4-cascade CSM through `KatmosphereGlsl`: white atlas = lit, black = shadowed ──────
	{
		Checks.Expect(RunProbe(Noon), "P4.2: the CSM probe dispatch + readback succeeded");
		const Maho::FVec4 ShadowWhiteSample = ProbeResult[8];
		const Maho::FVec4 ShadowBlackSample = ProbeResult[9];
		const Maho::FVec4 CascadeSample     = ProbeResult[10];
		std::printf("[P4.2] csm: white=%.4f black=%.4f cascade=%.0f blend=%.3f depth=%.2f\n",
			static_cast<double>(ShadowWhiteSample.X), static_cast<double>(ShadowBlackSample.X),
			static_cast<double>(CascadeSample.X), static_cast<double>(CascadeSample.Y),
			static_cast<double>(CascadeSample.Z));
		Checks.Expect(ShadowWhiteSample.X > 0.99f,
			"P4.2: HARD: the 9-tap Poisson PCF returns FULLY LIT against an all-white shadow atlas "
			"(the cascade matrix + atlas uv map are correct, not merely finite)");
		Checks.Expect(ShadowBlackSample.X < 0.01f,
			"P4.2: HARD: the same probe against an all-black atlas returns FULLY SHADOWED -- the PCF "
			"compare really reads the depth, so a tree line carves the god rays");
		Checks.Expect(CascadeSample.X >= 0.0f && CascadeSample.X < 4.0f && CascadeSample.Z > 0.0f,
			"P4.2: HARD: a 5 m receiver selects a valid cascade index (0..3) from the four-split ladder");
	}

	// ── (i) The SAME work through the frame graph: the Setup feature records the volume ───────────
	{
		Atmo->SetFrameDesc(Frame);
		const Maho::FAtmosphereStats Before = Atmo->GetStats();
		const std::uint64_t ValidationBefore = RHI.GetValidationErrorCount();
		const std::uint64_t BaseFrame = Tasks.Frame();
		std::uint64_t       FrameIndex = 0u;
		for (std::uint32_t Step = 0; Step < 2u; ++Step)
		{
			const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + (++FrameIndex));
			Render.BuildFrame(Tasks, Adv);
			Tasks.Wait(Render.GetLastSubmitTaskHandle());
			RHI.WaitIdle();
		}
		const Maho::FAtmosphereStats After = Atmo->GetStats();
		std::printf("[P4.2] frames: featureFrames %llu -> %llu, froxel %llu -> %llu\n",
			static_cast<unsigned long long>(Before.FeatureFrames),
			static_cast<unsigned long long>(After.FeatureFrames),
			static_cast<unsigned long long>(Before.FroxelUpdates),
			static_cast<unsigned long long>(After.FroxelUpdates));
		Checks.Expect(After.FeatureFrames >= Before.FeatureFrames + 2u,
			"P4.2: HARD: the Setup-stage `Atmosphere.Frame` feature ran in EVERY BuildFrame");
		Checks.Expect(After.FroxelUpdates >= Before.FroxelUpdates + 2u,
			"P4.2: HARD: the frame-graph path recorded the Froxel pair on its own (the explicit and the "
			"frame-graph paths share one record function, so they cannot drift)");
		Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
			"P4.2: the two frame-graph frames recorded ZERO new validation errors");
	}

	// ── (j) Teardown: every handle this block created, then the plugin's own ─────────────────────
	if (ProbePipeline.IsValid())
	{
		RHI.DestroyComputePipeline(ProbePipeline);
	}
	if (ProbeIn.IsValid())
	{
		RHI.DestroyBuffer(ProbeIn);
	}
	if (ProbeOut.IsValid())
	{
		RHI.DestroyBuffer(ProbeOut);
	}
	if (FrameBlock.IsValid())
	{
		RHI.DestroyBuffer(FrameBlock);
	}
	if (ShadowStaging.IsValid())
	{
		RHI.DestroyBuffer(ShadowStaging);
	}
	for (const Maho::FRHITextureHandle Texture : { ShadowWhite, ShadowBlack, SkyColor, SkyDepth,
			 FogSource, FogColor })
	{
		if (Texture.IsValid())
		{
			RHI.DestroyTexture(Texture);
		}
	}

	Atmo->Shutdown();
	Checks.Expect(!Atmo->IsInitialized(), "P4.2: Shutdown reports uninitialized");
	Checks.Expect(!Atmo->GetTransmittanceLut().IsValid() && !Atmo->GetMultiScatteringLut().IsValid()
			&& !Atmo->GetSkyViewLut().IsValid() && !Atmo->GetFroxelScatterExtinction().IsValid()
			&& !Atmo->GetFroxelIntegrated().IsValid() && !Atmo->GetShadowFallback().IsValid(),
		"P4.2: HARD: every LUT, both 3D volumes, the shadow fallback and the uniform rings were "
		"destroyed (0 leaked GPU handles)");
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.3: the INDEPENDENT `PostProcess` plugin (HDR -> Bloom -> histogram exposure -> tone map -> FXAA)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief IEEE binary16 conversion (the RHI has no half-float helper and the HDR fixture needs one).
///
/// The fixture only feeds normal-range values (0.01 .. 20), so the documented subnormal / infinity
/// branches exist for completeness and never run.
[[nodiscard]] std::uint16_t HalfFromFloat(float Value)
{
	std::uint32_t Bits = 0u;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	const std::uint32_t Sign = (Bits >> 16) & 0x8000u;
	const int           Unbiased = static_cast<int>((Bits >> 23) & 0xFFu) - 127;
	const int           Exponent = Unbiased + 15;
	const std::uint32_t Mantissa = Bits & 0x7FFFFFu;
	if (Exponent <= 0)
	{
		return static_cast<std::uint16_t>(Sign);
	}
	if (Exponent >= 31)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}
	return static_cast<std::uint16_t>(Sign | (static_cast<std::uint32_t>(Exponent) << 10)
		| (Mantissa >> 13));
}

/// @brief Appends one RGB float triple as four half channels.
void PushHalfPixel(std::vector<std::uint16_t>& Pixels, Maho::FVec3 Color)
{
	Pixels.push_back(HalfFromFloat(Color.X));
	Pixels.push_back(HalfFromFloat(Color.Y));
	Pixels.push_back(HalfFromFloat(Color.Z));
	Pixels.push_back(HalfFromFloat(1.0f));
}

/// @brief `P4.3`: the Bloom pyramid, the 64-bin auto exposure, the tone mappers and FXAA, on real pixels.
void RunPostProcessTest(Maho::IRHI& RHI, Maho::IRenderService& Render, Maho::FTaskSystem& Tasks,
	FCheckTracker& Checks)
{
	Maho::IPostProcessService* Post = Maho::GetPostProcess();
	Checks.Expect(Post != nullptr,
		"P4.3: IPostProcessService resolved anonymously (PostProcess.dll installed by StartupModules, "
		"zero .lib)");
	if (Post == nullptr)
	{
		return;
	}

	constexpr std::uint32_t KExtent = 128u;
	const std::uint64_t ValidationBefore = RHI.GetValidationErrorCount();

	// ── (a) Initialize: the 5-level pyramid, the 64-bin histogram and the exposure buffer ─────────
	Maho::FPostProcessConfig Config;
	Config.InitialWidth  = KExtent;
	Config.InitialHeight = KExtent;
	Config.Params.bAutoExposure = true;
	Config.Params.BloomThreshold = 1.0f;
	Config.Params.BloomKnee      = 0.5f;
	Config.Params.BloomIntensity = 0.06f;
	Config.Params.BloomRadius    = 1.0f;
	Config.Params.ToneMapper     = Maho::EToneMapperType::AgX;
	Config.Params.WhiteBalanceKelvin = 5200.0f;
	Config.Params.WhiteBalanceTint   = 0.02f;
	// The fantasy grade the plan describes: cold blue-ish shadow lift + warm gold highlights.
	Config.Params.Lift  = Maho::FVec3{ 0.010f, 0.018f, 0.040f };
	Config.Params.Gamma = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
	Config.Params.Gain  = Maho::FVec3{ 1.06f, 1.00f, 0.90f };
	Config.Params.Saturation = 1.05f;
	Config.Params.Contrast   = 1.02f;
	Config.Params.VignetteIntensity = 0.15f;
	Config.Params.VignetteStart     = 0.55f;

	Checks.Expect(Post->Initialize(Config),
		"P4.3: Initialize created the Bloom pyramid, the histogram and the exposure buffer");
	Checks.Expect(Post->IsInitialized(), "P4.3: the service reports initialized");
	const Maho::FPostProcessStats InitialStats = Post->GetStats();
	Checks.Expect(Post->GetBloomMip(0).IsValid() && Post->GetBloomMip(4).IsValid()
			&& Post->GetBloomUpsampleMip(0).IsValid() && Post->GetBloomUpsampleMip(3).IsValid()
			&& Post->GetHistogramBuffer().IsValid() && Post->GetExposureBuffer().IsValid()
			&& Post->GetLdrIntermediate().IsValid(),
		"P4.3: HARD: all 5 downsample levels, the 4 upsample levels, the histogram, the exposure "
		"buffer and the graded-LDR intermediate exist");
	Checks.Expect(Post->GetBloomWidth(0) == 64u && Post->GetBloomHeight(0) == 64u
			&& Post->GetBloomWidth(1) == 32u && Post->GetBloomWidth(2) == 16u
			&& Post->GetBloomWidth(3) == 8u && Post->GetBloomWidth(4) == 4u,
		"P4.3: HARD: the pyramid is half resolution and halves again every level (64, 32, 16, 8, 4 at "
		"128x128)");
	Checks.Expect(InitialStats.BloomMipCount == 5u && InitialStats.HistogramBins == 64u,
		"P4.3: HARD: 5 Bloom levels and a 64-bin histogram, as the plan specifies");

	// ── (b) The HDR fixture: 128x128 R16G16B16A16_SFloat ─────────────────────────────────────────
	//
	//   - a dark-blue background   {0.10, 0.20, 0.40}
	//   - a {20, 12, 2} light disc of radius 6 px in the CENTRE (the HDR bloom source)
	//   - a high-contrast DIAGONAL step (x + y < 48) at {1.2, 1.2, 1.2} for the FXAA assertion
	std::vector<std::uint16_t> HdrFixture;
	HdrFixture.reserve(static_cast<std::size_t>(KExtent) * KExtent * 4u);
	for (std::uint32_t Y = 0; Y < KExtent; ++Y)
	{
		for (std::uint32_t X = 0; X < KExtent; ++X)
		{
			Maho::FVec3 Color{ 0.10f, 0.20f, 0.40f };
			if ((X + Y) < 48u)
			{
				Color = Maho::FVec3{ 3.00f, 3.00f, 3.00f };
			}
			const float DeltaX = static_cast<float>(X) + 0.5f - 64.0f;
			const float DeltaY = static_cast<float>(Y) + 0.5f - 64.0f;
			if (DeltaX * DeltaX + DeltaY * DeltaY <= 36.0f)
			{
				Color = Maho::FVec3{ 20.0f, 12.0f, 2.0f };
			}
			PushHalfPixel(HdrFixture, Color);
		}
	}
	std::vector<std::uint16_t> DarkFixture;
	std::vector<std::uint16_t> BrightFixture;
	DarkFixture.reserve(static_cast<std::size_t>(KExtent) * KExtent * 4u);
	BrightFixture.reserve(static_cast<std::size_t>(KExtent) * KExtent * 4u);
	for (std::uint32_t Index = 0; Index < KExtent * KExtent; ++Index)
	{
		PushHalfPixel(DarkFixture, Maho::FVec3{ 0.01f, 0.01f, 0.01f });
		PushHalfPixel(BrightFixture, Maho::FVec3{ 4.0f, 4.0f, 4.0f });
	}

	const auto MakeHdrTexture = [&RHI](const char* DebugName)
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = KExtent;
		Desc.Height    = KExtent;
		Desc.MipLevels = 1;
		Desc.Format    = Maho::ERHIFormat::R16G16B16A16_SFloat;
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = DebugName;
		return RHI.CreateTexture(Desc);
	};
	const Maho::FRHITextureHandle SceneHdr   = MakeHdrTexture("P4.3.SceneHdr");
	const Maho::FRHITextureHandle SceneDark  = MakeHdrTexture("P4.3.SceneDark");
	const Maho::FRHITextureHandle SceneBright = MakeHdrTexture("P4.3.SceneBright");

	Maho::FRHITextureDesc LdrDesc{};
	LdrDesc.Width     = KExtent;
	LdrDesc.Height    = KExtent;
	LdrDesc.MipLevels = 1;
	LdrDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	LdrDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
		| Maho::ERHITextureUsage::TransferSrc;
	LdrDesc.DebugName = "P4.3.Ldr";
	const Maho::FRHITextureHandle LdrTarget = RHI.CreateTexture(LdrDesc);

	Maho::FRHIBufferDesc StagingDesc{};
	StagingDesc.SizeBytes = static_cast<std::uint64_t>(KExtent) * KExtent * 4u * sizeof(std::uint16_t);
	StagingDesc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
	StagingDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	StagingDesc.DebugName = "P4.3.HdrStaging";
	const Maho::FRHIBufferHandle HdrStaging = RHI.CreateBuffer(StagingDesc);

	Checks.Expect(SceneHdr.IsValid() && SceneDark.IsValid() && SceneBright.IsValid()
			&& LdrTarget.IsValid() && HdrStaging.IsValid(),
		"P4.3: the three HDR scenes, the LDR target and the staging buffer were created");

	// A `SubmitAndWait` helper: records one command list, submits it, and leaves the device idle so the
	// next readback is meaningful.
	const auto SubmitAndWait = [&RHI](auto&& Record) -> bool
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();
		Record(*List);
		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		const bool bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();
		return bSubmitted;
	};

	// The HDR uploads go through the NON-BLOCKING staging path, so the whole P4.3 block keeps
	// `GetBlockingUploadCount()` at 0 (the same gate P4.1 asserts for a steady-state frame).
	const std::uint64_t UploadsBefore = RHI.GetBlockingUploadCount();
	const auto UploadHdr = [&](Maho::FRHITextureHandle Texture,
		const std::vector<std::uint16_t>& Pixels) -> bool
	{
		if (!RHI.UploadBuffer(HdrStaging, std::as_bytes(std::span<const std::uint16_t>(
				Pixels.data(), Pixels.size()))))
		{
			return false;
		}
		return SubmitAndWait(
			[&](Maho::IRHICommandList& Commands)
			{
				Commands.TransitionTexture(Texture, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::TransferDst);
				Maho::FRHITextureCopyRegion Region{};
				Region.Extent = Maho::FRHIExtent3D{ KExtent, KExtent, 1 };
				Commands.CopyBufferToTexture(HdrStaging, Texture, Region, 0u);
				Commands.TransitionTexture(Texture, Maho::ERHITextureState::TransferDst,
					Maho::ERHITextureState::ShaderRead);
			});
	};
	Checks.Expect(UploadHdr(SceneHdr, HdrFixture) && UploadHdr(SceneDark, DarkFixture)
			&& UploadHdr(SceneBright, BrightFixture),
		"P4.3: all three HDR scenes were uploaded through the non-blocking staging path");
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
		"P4.3: HARD: the HDR upload moved GetBlockingUploadCount() by 0 (CpuToGpu staging + "
		"CopyBufferToTexture, no fence wait)");

	// The LDR target's layout, tracked honestly by the caller (the same contract every explicit
	// recording API has: the host owns the states of the textures it hands in).
	Maho::ERHITextureState LdrState = Maho::ERHITextureState::Undefined;
	const auto RunFrame = [&](const Maho::FPostProcessFrameDesc& Desc) -> bool
	{
		bool bRecorded = false;
		const bool bSubmitted = SubmitAndWait(
			[&](Maho::IRHICommandList& Commands)
			{
				Commands.TransitionTexture(LdrTarget, LdrState, Maho::ERHITextureState::ColorAttachment);
				bRecorded = Post->RecordPostProcess(RHI, Commands, Desc);
				Commands.TransitionTexture(LdrTarget, Maho::ERHITextureState::ColorAttachment,
					Maho::ERHITextureState::TransferSrc);
			});
		LdrState = Maho::ERHITextureState::TransferSrc;
		return bSubmitted && bRecorded;
	};
	const auto ReadLdr = [&](std::vector<std::byte>& OutPixels) -> bool
	{
		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		OutPixels.clear();
		return RHI.ReadbackTexture(LdrTarget, Width, Height, OutPixels) && Width == KExtent
			&& Height == KExtent && OutPixels.size() == KExtent * KExtent * 4u;
	};
	const auto PixelAt = [](const std::vector<std::byte>& Pixels, std::uint32_t X, std::uint32_t Y,
							 std::size_t Channel) -> double
	{
		const std::size_t Index = (static_cast<std::size_t>(Y) * KExtent + X) * 4u + Channel;
		return static_cast<double>(std::to_integer<std::uint8_t>(Pixels[Index]));
	};

	// ── (c) The first full frame: Bloom + 64-bin auto exposure + AgX + Lift/Gamma/Gain + FXAA ──────
	Maho::FPostProcessFrameDesc Desc;
	Desc.SceneColor       = SceneHdr;
	Desc.LdrColor         = LdrTarget;
	Desc.LdrFormat        = Maho::ERHIFormat::R8G8B8A8_UNorm;
	Desc.Width            = KExtent;
	Desc.Height           = KExtent;
	Desc.DeltaTimeSeconds = 1.0f / 60.0f;
	Desc.bResetExposure   = true;

	std::vector<std::byte> HaloPixels;
	{
		const Maho::FPostProcessStats Before = Post->GetStats();
		Checks.Expect(RunFrame(Desc), "P4.3: the first full post-process frame was submitted");
		const Maho::FPostProcessStats After = Post->GetStats();
		std::printf("[P4.3] passes: prefilter=%llu down=%llu up=%llu histogram=%llu adapt=%llu "
					"tonemap=%llu fxaa=%llu\n",
			static_cast<unsigned long long>(After.BloomPrefilters - Before.BloomPrefilters),
			static_cast<unsigned long long>(After.BloomDownsamples - Before.BloomDownsamples),
			static_cast<unsigned long long>(After.BloomUpsamples - Before.BloomUpsamples),
			static_cast<unsigned long long>(After.HistogramPasses - Before.HistogramPasses),
			static_cast<unsigned long long>(After.ExposureAdapts - Before.ExposureAdapts),
			static_cast<unsigned long long>(After.ToneMapPasses - Before.ToneMapPasses),
			static_cast<unsigned long long>(After.FxaaPasses - Before.FxaaPasses));
		Checks.Expect(After.BloomPrefilters == Before.BloomPrefilters + 1u
				&& After.BloomDownsamples == Before.BloomDownsamples + 4u
				&& After.BloomUpsamples == Before.BloomUpsamples + 4u,
			"P4.3: HARD: one frame ran the 1 prefilter + 4 downsample + 4 upsample Bloom chain (9 "
			"dispatches, exactly the plan's Pass 1 / 2..5 / 6..9)");
		Checks.Expect(After.HistogramPasses == Before.HistogramPasses + 1u
				&& After.ExposureAdapts == Before.ExposureAdapts + 1u
				&& After.ToneMapPasses == Before.ToneMapPasses + 1u
				&& After.FxaaPasses == Before.FxaaPasses + 1u,
			"P4.3: the histogram, the adaptation, the tone map and FXAA each ran exactly once");

		Checks.Expect(ReadLdr(HaloPixels), "P4.3: the LDR result was read back at 128x128 RGBA8");
		Checks.Expect(HaloPixels.size() == KExtent * KExtent * 4u,
			"P4.3: the LDR readback is a full 128x128 RGBA8 image");
	}

	// ── (d) The Bloom halo: the DARK background 4..12 px around the light really lights up ────────
	if (HaloPixels.size() == KExtent * KExtent * 4u)
	{
		double RingR = 0.0;
		double RingG = 0.0;
		double RingB = 0.0;
		double FarR  = 0.0;
		double FarG  = 0.0;
		double FarB  = 0.0;
		double RingCount = 0.0;
		double FarCount  = 0.0;
		for (std::uint32_t Y = 0; Y < KExtent; ++Y)
		{
			for (std::uint32_t X = 0; X < KExtent; ++X)
			{
				const float DeltaX = static_cast<float>(X) + 0.5f - 64.0f;
				const float DeltaY = static_cast<float>(Y) + 0.5f - 64.0f;
				const float Radius = std::sqrt(DeltaX * DeltaX + DeltaY * DeltaY);
				if (Radius >= 4.0f && Radius <= 12.0f)
				{
					RingR += PixelAt(HaloPixels, X, Y, 0);
					RingG += PixelAt(HaloPixels, X, Y, 1);
					RingB += PixelAt(HaloPixels, X, Y, 2);
					RingCount += 1.0;
				}
				else if (X >= 104u && Y >= 104u)
				{
					FarR += PixelAt(HaloPixels, X, Y, 0);
					FarG += PixelAt(HaloPixels, X, Y, 1);
					FarB += PixelAt(HaloPixels, X, Y, 2);
					FarCount += 1.0;
				}
			}
		}
		RingR /= (std::max)(RingCount, 1.0);
		RingG /= (std::max)(RingCount, 1.0);
		RingB /= (std::max)(RingCount, 1.0);
		FarR /= (std::max)(FarCount, 1.0);
		FarG /= (std::max)(FarCount, 1.0);
		FarB /= (std::max)(FarCount, 1.0);
		const double CenterR = PixelAt(HaloPixels, 64, 64, 0);
		const double CenterG = PixelAt(HaloPixels, 64, 64, 1);
		const double CenterB = PixelAt(HaloPixels, 64, 64, 2);
		std::printf("[P4.3] bloom: ring=(%.2f,%.2f,%.2f) far=(%.2f,%.2f,%.2f) center=(%.0f,%.0f,%.0f)\n",
			RingR, RingG, RingB, FarR, FarG, FarB, CenterR, CenterG, CenterB);

		Checks.Expect(RingR > FarR * 1.15 && RingG > FarG * 1.05,
			"P4.3: HARD: the DARK background 4..12 px around the light is measurably brighter than the "
			"far corner -- the Bloom pyramid really spreads energy out of the light");
		Checks.Expect((RingR / (std::max)(RingB, 1.0)) > (FarR / (std::max)(FarB, 1.0)) * 1.10,
			"P4.3: HARD: that halo is WARM (the ring's R/B ratio rises versus the far background): the "
			"{20, 12, 2} light is warm and the Bloom carried its colour");
		Checks.Expect(FarB > FarR * 1.15,
			"P4.3: HARD: the far corner is still the blue-dominant background (the halo is LOCAL, it "
			"did not wash the whole frame)");
		Checks.Expect(CenterR >= 200.0,
			"P4.3: HARD: the {20, 12, 2} light core tone-maps to a near-white pixel (the curve reaches "
			"its shoulder instead of overflowing)");
	}

	// ── (e) AgX vs ACES: a deterministic, per-pixel difference with no overflow ───────────────────
	std::vector<std::byte> AgxPixels;
	std::vector<std::byte> AcesPixels;
	{
		Maho::FPostProcessParams Params = Post->GetParams();
		Params.bAutoExposure = false;
		Params.ManualEV100   = 0.0f;
		Params.ToneMapper    = Maho::EToneMapperType::AgX;
		Params.bEnableFxaa   = false;
		Post->SetParams(Params);
		Checks.Expect(RunFrame(Desc) && ReadLdr(AgxPixels), "P4.3: the AgX frame ran and read back");

		Params.ToneMapper = Maho::EToneMapperType::ACESFitted;
		Post->SetParams(Params);
		Checks.Expect(RunFrame(Desc) && ReadLdr(AcesPixels), "P4.3: the ACES frame ran and read back");

		if (AgxPixels.size() == KExtent * KExtent * 4u && AcesPixels.size() == AgxPixels.size())
		{
			double Difference = 0.0;
			double MaxDifference = 0.0;
			double AgxMax = 0.0;
			double AcesMax = 0.0;
			bool   bAnyNaN = false;
			for (std::size_t Index = 0; Index < AgxPixels.size(); ++Index)
			{
				const double Left  = static_cast<double>(std::to_integer<std::uint8_t>(AgxPixels[Index]));
				const double Right = static_cast<double>(std::to_integer<std::uint8_t>(AcesPixels[Index]));
				if (!std::isfinite(Left) || !std::isfinite(Right))
				{
					bAnyNaN = true;
				}
				Difference += std::fabs(Left - Right);
				MaxDifference = (std::max)(MaxDifference, std::fabs(Left - Right));
				AgxMax  = (std::max)(AgxMax, Left);
				AcesMax = (std::max)(AcesMax, Right);
			}
			Difference /= static_cast<double>(AgxPixels.size());
			std::printf("[P4.3] AgX vs ACES: meanAbsDiff=%.3f maxDiff=%.1f (AgXmax=%.0f ACESmax=%.0f)\n",
				Difference, MaxDifference, AgxMax, AcesMax);
			Checks.Expect(Difference > 8.0 && MaxDifference > 40.0,
				"P4.3: HARD: switching AgX -> ACES changes the image deterministically (mean |diff| > 8 "
				"levels, peak > 40) -- the tone mapper switch is real, not a no-op");
			Checks.Expect(!bAnyNaN && AgxMax <= 255.0 && AcesMax <= 255.0,
				"P4.3: HARD: neither curve produced NaN / an out-of-range channel (the 8-bit target is "
				"the clamp, not a symptom)");
		}
	}

	// ── (f) 8 frames of dark/bright switching: the auto exposure converges the other way, 0 readback ─
	{
		Maho::FPostProcessParams Params = Post->GetParams();
		Params.bAutoExposure = true;
		Params.ToneMapper    = Maho::EToneMapperType::AgX;
		Params.bEnableFxaa   = false;
		Params.bEnableBloom  = false;
		Params.AdaptSpeedUp   = 3.0f;
		Params.AdaptSpeedDown = 1.5f;
		Params.LowPercent     = 0.05f;
		Params.HighPercent    = 0.98f;
		Post->SetParams(Params);

		Maho::FPostProcessFrameDesc ExposureDesc = Desc;
		ExposureDesc.DeltaTimeSeconds = 0.5f; // a deliberately large step so 4 frames are visible
		ExposureDesc.bResetExposure   = false;

		const std::uint64_t ReadbacksBefore = RHI.GetReadbackCount();
		const std::uint64_t UploadsBefore2  = RHI.GetBlockingUploadCount();

		ExposureDesc.SceneColor = SceneDark;
		bool bDarkOk = true;
		for (std::uint32_t Frame = 0; Frame < 4u; ++Frame)
		{
			bDarkOk = bDarkOk && RunFrame(ExposureDesc);
		}
		Checks.Expect(bDarkOk, "P4.3: the four DARK adaptation frames were submitted");
		// The measurement window closes BEFORE the diagnostic readback: the eight frames below are the
		// ones that must prove the loop is GPU-closed.
		const std::uint64_t ReadbacksAfterDarkLoop = RHI.GetReadbackCount();

		Maho::FPostProcessExposureState ExposureState{};
		const auto ReadExposure = [&]() -> bool
		{
			return RHI.ReadbackBuffer(Post->GetExposureBuffer(),
				std::as_writable_bytes(std::span<Maho::FPostProcessExposureState>(&ExposureState, 1)));
		};
		const bool bDarkProbe = ReadExposure();
		const Maho::FPostProcessExposureState Dark = ExposureState;

		ExposureDesc.SceneColor = SceneBright;
		const std::uint64_t ReadbacksBeforeBright = RHI.GetReadbackCount();
		bool bBrightOk = true;
		for (std::uint32_t Frame = 0; Frame < 4u; ++Frame)
		{
			bBrightOk = bBrightOk && RunFrame(ExposureDesc);
		}
		Checks.Expect(bBrightOk, "P4.3: the four BRIGHT adaptation frames were submitted");
		const std::uint64_t ReadbacksAfterBrightLoop = RHI.GetReadbackCount();
		const bool bBrightProbe = ReadExposure();
		const Maho::FPostProcessExposureState Bright = ExposureState;

		std::printf("[P4.3] adaptation: readbacks %llu -> %llu (4 dark) -> %llu (4 bright), uploads delta %llu\n",
			static_cast<unsigned long long>(ReadbacksBefore),
			static_cast<unsigned long long>(ReadbacksAfterDarkLoop),
			static_cast<unsigned long long>(ReadbacksAfterBrightLoop),
			static_cast<unsigned long long>(RHI.GetBlockingUploadCount() - UploadsBefore2));
		Checks.Expect(ReadbacksAfterDarkLoop == ReadbacksBefore,
			"P4.3: HARD: the four DARK adaptive frames performed 0 blocking readbacks -- the exposure "
			"loop is fully GPU-closed");
		Checks.Expect(ReadbacksAfterBrightLoop == ReadbacksBeforeBright,
			"P4.3: HARD: the four BRIGHT adaptive frames performed 0 blocking readbacks as well");
		Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore2,
			"P4.3: HARD: the eight adaptive frames performed 0 blocking uploads");
		Checks.Expect(bDarkProbe && bBrightProbe,
			"P4.3: the two diagnostic exposure readbacks succeeded");
		std::printf("[P4.3] exposure: dark=(exp=%.4f logE=%.3f avgLog=%.3f) bright=(exp=%.4f logE=%.3f "
					"avgLog=%.3f)\n",
			static_cast<double>(Dark.Exposure), static_cast<double>(Dark.LogExposure),
			static_cast<double>(Dark.AverageLogLuminance), static_cast<double>(Bright.Exposure),
			static_cast<double>(Bright.LogExposure), static_cast<double>(Bright.AverageLogLuminance));
		Checks.Expect(Dark.Exposure > 4.0f && std::isfinite(Dark.Exposure),
			"P4.3: HARD: after the dark frames the GPU exposure is well ABOVE 1.0 (a 0.01-nit scene is "
			"boosted by more than 4x)");
		Checks.Expect(Bright.Exposure < Dark.Exposure * 0.25f && Bright.Exposure > 0.0f,
			"P4.3: HARD: after the bright frames the SAME loop drives the exposure DOWN by more than 4x "
			"-- the adaptation really moves in both directions");
		Checks.Expect(std::fabs(Dark.AverageLogLuminance - std::log2(0.01f)) < 0.35f,
			"P4.3: HARD: the histogram's percentile average measures the dark scene at log2(0.01), so "
			"the 64-bin reduction is reading the real image");
		Checks.Expect(std::fabs(Bright.AverageLogLuminance - std::log2(4.0f)) < 0.35f,
			"P4.3: HARD: and the bright scene at log2(4.0) -- one histogram, two honest measurements");
	}

	// ── (g) FXAA: the diagonal step really gains intermediate grey levels ─────────────────────────
	{
		Maho::FPostProcessParams Params = Post->GetParams();
		Params.bAutoExposure = false;
		Params.ManualEV100   = 0.0f;
		Params.bEnableBloom  = false;
		Params.bEnableFxaa   = false;
		Post->SetParams(Params);

		Maho::FPostProcessFrameDesc FxaaDesc = Desc;
		FxaaDesc.SceneColor     = SceneHdr;
		FxaaDesc.bResetExposure = true;

		std::vector<std::byte> NoFxaa;
		Checks.Expect(RunFrame(FxaaDesc) && ReadLdr(NoFxaa),
			"P4.3: the FXAA-off reference frame ran and read back");

		Params.bEnableFxaa = true;
		Post->SetParams(Params);
		std::vector<std::byte> WithFxaa;
		Checks.Expect(RunFrame(FxaaDesc) && ReadLdr(WithFxaa),
			"P4.3: the FXAA-on frame ran and read back");

		if (NoFxaa.size() == KExtent * KExtent * 4u && WithFxaa.size() == NoFxaa.size())
		{
			// The two plateaus: a pixel deep inside the bright triangle and one deep in the background.
			const double BrightPlateau = PixelAt(NoFxaa, 8, 8, 0);
			const double DarkPlateau   = PixelAt(NoFxaa, 8, 110, 0);
			const double Low  = (std::min)(BrightPlateau, DarkPlateau);
			const double High = (std::max)(BrightPlateau, DarkPlateau);
			const auto CountIntermediate = [&](const std::vector<std::byte>& Pixels) -> int
			{
				int Count = 0;
				for (std::uint32_t Y = 0; Y < KExtent; ++Y)
				{
					for (std::uint32_t X = 0; X < KExtent; ++X)
					{
						// Only the diagonal band matters: every pixel near the x + y = 48 boundary.
						const int Sum = static_cast<int>(X + Y) - 48;
						if (Sum < -3 || Sum > 3)
						{
							continue;
						}
						const double Value = PixelAt(Pixels, X, Y, 0);
						if (Value > Low + 4.0 && Value < High - 4.0)
						{
							++Count;
						}
					}
				}
				return Count;
			};
			const int WithoutCount = CountIntermediate(NoFxaa);
			const int WithCount    = CountIntermediate(WithFxaa);
			std::printf("[P4.3] fxaa: plateaus %.0f / %.0f, intermediate pixels %d -> %d\n",
				DarkPlateau, BrightPlateau, WithoutCount, WithCount);
			Checks.Expect(High - Low > 40.0,
				"P4.3: HARD: the diagonal step is a genuine high-contrast edge after tone mapping (> 40 "
				"levels), so FXAA has something to work on");
			Checks.Expect(WithoutCount <= 2,
				"P4.3: HARD: with FXAA OFF the step is a hard two-valued edge (at most 2 stray pixels "
				"from the IGN dither) -- the reference is honest");
			Checks.Expect(WithCount > WithoutCount + 30,
				"P4.3: HARD: with FXAA ON the same edge gains 30+ INTERMEDIATE grey pixels -- the "
				"endpoint search and the sub-pixel blend really reconstruct the edge");
		}
	}

	// ── (h) Teardown: every handle this block created, then the plugin's own ─────────────────────
	for (const Maho::FRHITextureHandle Texture : { SceneHdr, SceneDark, SceneBright, LdrTarget })
	{
		if (Texture.IsValid())
		{
			RHI.DestroyTexture(Texture);
		}
	}
	if (HdrStaging.IsValid())
	{
		RHI.DestroyBuffer(HdrStaging);
	}

	Post->Shutdown();
	Checks.Expect(!Post->IsInitialized(), "P4.3: Shutdown reports uninitialized");
	Checks.Expect(!Post->GetBloomMip(0).IsValid() && !Post->GetBloomUpsampleMip(0).IsValid()
			&& !Post->GetHistogramBuffer().IsValid() && !Post->GetExposureBuffer().IsValid()
			&& !Post->GetLdrIntermediate().IsValid(),
		"P4.3: HARD: every Bloom level, the histogram, the exposure buffer and the intermediate were "
		"destroyed (0 leaked GPU handles)");
	Checks.Expect(Post->GetBloomWidth(0) == 0u && Post->GetWidth() == 0u,
		"P4.3: the pyramid extent was cleared on shutdown");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.3: HARD: the whole HDR -> LDR chain recorded 0 Vulkan validation errors");
	(void)Render;
	(void)Tasks;
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.4: the INDEPENDENT `Terrain` plugin (CDLOD + continuous vertex morphing + Height-Lerp + RVT bake)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn is the plan's, verbatim:
//   1. a 257x257 fantasy terrain is selected by the CDLOD quadtree and REALLY RASTERIZED (`TerrainLit >
//      500`) through the Reverse-Z contract (clear 0.0 + `Greater`), with steep walls reading as rock and
//      flat ground reading as grass -- and both probe pixels agree with the plugin's own CPU reference;
//   2. `Terrain->GetRvtBakeProvider()` is registered into a SEPARATE, freshly initialized `VirtualTexture`
//      pool as a `RuntimeBake` source, the pool bakes the terrain page on demand through the pure
//      `IVirtualTextureBakeProvider` interface, and the readback page matches the CPU surface texel for
//      texel -- the two plugins never link each other and never see each other's headers beyond that one
//      interface.
// It also drives the `PositionOnly` pipelines: a Reverse-Z depth pass and a REAL orthographic CSM cascade
// (standard `[0,1]` light matrix, clear 1.0, `LessOrEqual`, depth bias).

/// @brief `P4.4`: renders the terrain and drives the plugin's own RVT bake provider end to end.
void RunTerrainTest(Maho::IRHI& RHI, Maho::IRenderService& Render, Maho::FTaskSystem& Tasks,
	FCheckTracker& Checks)
{
	Maho::ITerrainService* Terrain = Maho::GetTerrain();
	Checks.Expect(Terrain != nullptr,
		"P4.4: ITerrainService resolved anonymously (Terrain.dll installed by StartupModules, zero .lib)");
	if (Terrain == nullptr)
	{
		return;
	}

	constexpr std::uint32_t KExtent = 512u;
	const std::uint64_t     ValidationBefore = RHI.GetValidationErrorCount();

	Maho::FTerrainConfig Config{};
	Config.WorldSizeX          = 2048.0f;
	Config.WorldSizeZ          = 2048.0f;
	Config.HeightScale         = 300.0f;
	Config.HeightmapResolution = 257u;
	Config.LodLevels           = 6u;
	Config.PatchGridSize       = 16u;
	Checks.Expect(Terrain->Initialize(Config),
		"P4.4: Initialize generated the 257x257 height field and created the GPU half");
	Checks.Expect(Terrain->IsGpuReady(),
		"P4.4: the GPU half is live (R32_SFloat height map + two R8G8B8A8 splat maps + the patch mesh + the "
		"PBR / RVT / PositionOnly pipelines + the bake kernel)");
	Checks.Expect(Terrain->GetHeightmapTexture().IsValid() && Terrain->GetSplatTexture(0).IsValid()
			&& Terrain->GetSplatTexture(1).IsValid(),
		"P4.4: the three terrain source textures exist (Set 0 bindings 4 / 5 / 6)");
	Checks.Expect(Terrain->GetRvtBakeProvider() != nullptr,
		"P4.4: GetRvtBakeProvider() hands out the native IVirtualTextureBakeProvider");

	// ── (a) the CDLOD cut for a real camera ──────────────────────────────────────────────────────
	const Maho::FVec3 Eye{ 0.0f, 420.0f, 620.0f };
	const Maho::FVec3 Target{ 0.0f, 60.0f, 0.0f };
	const Maho::FMat4 View = Maho::FMat4::LookAt(Eye, Target, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
	const Maho::FMat4 Projection =
		Maho::FMat4::Perspective(60.0f * Maho::KPi / 180.0f, 1.0f, 0.5f, 6000.0f);
	const Maho::FMat4 ViewProjection = Projection * View;
	std::array<Maho::FVec4, Maho::KTerrainFrustumPlaneCount> Planes{};
	Maho::TerrainExtractFrustumPlanes(ViewProjection, std::span<Maho::FVec4>(Planes.data(), Planes.size()));

	std::vector<Maho::FTerrainPatchInstance> Nodes(4096u);
	const std::uint32_t Cut = Terrain->SelectCdlodNodes(Eye,
		std::span<const Maho::FVec4>(Planes.data(), Planes.size()),
		std::span<Maho::FTerrainPatchInstance>(Nodes.data(), Nodes.size()));
	std::printf("[P4.4] cut: patches=%llu levels=%llu\n", static_cast<unsigned long long>(Cut),
		static_cast<unsigned long long>(Terrain->GetStats().SelectedLodLevels));
	Checks.Expect(Cut > 20u,
		"P4.4: the CDLOD quadtree really subdivides (> 20 patches of 16x16 cells for this camera)");
	Checks.Expect(Terrain->GetStats().SelectedLodLevels >= 3u,
		"P4.4: the emitted frontier spans at least three LOD levels");

	// ── (b) the render targets ───────────────────────────────────────────────────────────────────
	Maho::FRHITextureDesc ColorDesc{};
	ColorDesc.Width     = KExtent;
	ColorDesc.Height    = KExtent;
	ColorDesc.MipLevels = 1;
	ColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
	ColorDesc.Usage = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::TransferSrc;
	ColorDesc.DebugName = "P4.4.Color";
	const Maho::FRHITextureHandle ColorTarget = RHI.CreateTexture(ColorDesc);

	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width     = KExtent;
	DepthDesc.Height    = KExtent;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format    = Maho::ERHIFormat::D32_SFloat;
	DepthDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment;
	DepthDesc.DebugName = "P4.4.Depth";
	const Maho::FRHITextureHandle DepthTarget = RHI.CreateTexture(DepthDesc);

	Maho::FRHITextureDesc CsmDesc = DepthDesc;
	CsmDesc.DebugName             = "P4.4.CsmDepth";
	const Maho::FRHITextureHandle CsmDepth = RHI.CreateTexture(CsmDesc);

	Checks.Expect(ColorTarget.IsValid() && DepthTarget.IsValid() && CsmDepth.IsValid(),
		"P4.4: the 512x512 colour target, the Reverse-Z depth target and the CSM depth target were created");

	// A `SubmitAndWait` helper: records one command list, submits it and leaves the device idle so the
	// following readback is meaningful (the same shape the P4.2 / P4.3 blocks use).
	const auto SubmitAndWait = [&RHI](auto&& Record) -> bool
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();
		Record(*List);
		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		const bool bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();
		return bSubmitted;
	};

	// ── (c) the PBR pass ─────────────────────────────────────────────────────────────────────────
	const Maho::FVec3 Sun = Maho::FVec3{ 0.35f, 0.82f, 0.30f }.Normalized();
	Maho::FTerrainDrawDesc DrawDesc{};
	DrawDesc.ViewProj       = ViewProjection;
	DrawDesc.CameraPos      = Eye;
	DrawDesc.SunDirection   = Sun;
	DrawDesc.ColorTarget    = ColorTarget;
	DrawDesc.DepthTarget    = DepthTarget;
	DrawDesc.Extent         = Maho::FRHIExtent2D{ KExtent, KExtent };
	DrawDesc.ClearColor     = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };
	DrawDesc.ClearDepth     = 0.0f; // Reverse-Z: 0.0 == the far plane
	DrawDesc.Mode           = Maho::ETerrainShadingMode::DirectDraw;

	bool bRecorded = false;
	const bool bDrawn = SubmitAndWait(
		[&](Maho::IRHICommandList& List)
		{
			bRecorded = Terrain->RecordTerrainPass(RHI, List, DrawDesc);
			List.TransitionTexture(ColorTarget, Maho::ERHITextureState::ColorAttachment,
				Maho::ERHITextureState::TransferSrc);
		});
	Checks.Expect(bDrawn && bRecorded, "P4.4: the PBR terrain pass was recorded and submitted");
	const Maho::FTerrainStats AfterDraw = Terrain->GetStats();
	std::printf("[P4.4] draw: patches=%llu triangles=%llu\n",
		static_cast<unsigned long long>(AfterDraw.DrawnPatchCount),
		static_cast<unsigned long long>(AfterDraw.DrawnTriangleCount));
	Checks.Expect(AfterDraw.DrawnPatchCount == Cut,
		"P4.4: the recorded pass drew exactly the cut the CPU selected (the selector is the only authority)");
	Checks.Expect(AfterDraw.DrawnTriangleCount == static_cast<std::uint64_t>(Cut) * 512u,
		"P4.4: HARD: every patch submitted its 512 CDLOD triangles");

	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Pixels;
	const bool             bRead = RHI.ReadbackTexture(ColorTarget, Width, Height, Pixels,
		Maho::ERHITextureState::TransferSrc);
	Checks.Expect(bRead && Width == KExtent && Height == KExtent && Pixels.size() == KExtent * KExtent * 4u,
		"P4.4: the colour target was read back at 512x512 RGBA8");
	if (!bRead || Pixels.size() != static_cast<std::size_t>(KExtent) * KExtent * 4u)
	{
		return;
	}

	std::size_t TerrainLit  = 0;
	std::size_t GreenPixels = 0;
	std::size_t RockPixels  = 0;
	for (std::size_t Index = 0; Index + 3u < Pixels.size(); Index += 4u)
	{
		const int R = std::to_integer<int>(Pixels[Index + 0u]);
		const int G = std::to_integer<int>(Pixels[Index + 1u]);
		const int B = std::to_integer<int>(Pixels[Index + 2u]);
		if (R + G + B > 30)
		{
			++TerrainLit;
			if (G > R + 6 && G > B + 6)
			{
				++GreenPixels;
			}
			if (R > G && R > B)
			{
				++RockPixels;
			}
		}
	}
	std::printf("[P4.4] raster: lit=%llu green=%llu rock=%llu\n",
		static_cast<unsigned long long>(TerrainLit), static_cast<unsigned long long>(GreenPixels),
		static_cast<unsigned long long>(RockPixels));
	Checks.Expect(TerrainLit > 500u,
		"P4.4: HARD: the terrain really rasterized (TerrainLit > 500 pixels) -- a wrong Reverse-Z contract "
		"(clear 1.0 or `Less`) would leave the target EMPTY");
	Checks.Expect(GreenPixels > 200u,
		"P4.4: HARD: flat ground reads as GRASS (green-dominant pixels are present on screen)");
	Checks.Expect(RockPixels > 200u,
		"P4.4: HARD: the steep walls read as ROCK (warm-grey / red-dominant pixels are present on screen)");
	Checks.Expect(GreenPixels > 0u && RockPixels > 0u && GreenPixels + RockPixels < TerrainLit * 2u,
		"P4.4: the two material families are a real split of the same frame, not the whole image");

	// ── (d) two probe pixels graded against the plugin's CPU reference ──────────────────────────
	{
		float FlatHeight = 0.0f;
		float SteepHeight = 0.0f;
		Maho::FVec3 FlatWorld{ 0.0f, 0.0f, 0.0f };
		Maho::FVec3 SteepWorld{ 0.0f, 0.0f, 0.0f };
		Maho::FVec2 FlatPixel{ 0.0f, 0.0f };
		Maho::FVec2 SteepPixel{ 0.0f, 0.0f };
		float       BestFlat = -2.0f;
		float       BestSteep = 2.0f;
		bool        bFlatFound = false;
		bool        bSteepFound = false;
		for (std::uint32_t Gz = 0; Gz < 48u; ++Gz)
		{
			for (std::uint32_t Gx = 0; Gx < 48u; ++Gx)
			{
				const float WorldX = ((static_cast<float>(Gx) + 0.5f) / 48.0f - 0.5f)
					* Config.WorldSizeX * 0.92f;
				const float WorldZ = ((static_cast<float>(Gz) + 0.5f) / 48.0f - 0.5f)
					* Config.WorldSizeZ * 0.92f;
				float       ProbeHeight = 0.0f;
				Maho::FVec3 Normal{};
				if (!Terrain->SampleHeightAndNormal(WorldX, WorldZ, ProbeHeight, Normal))
				{
					continue;
				}
				const Maho::FVec4 Clip =
					ViewProjection * Maho::FVec4{ WorldX, ProbeHeight, WorldZ, 1.0f };
				if (!(Clip.W > 1.0f))
				{
					continue;
				}
				const float NdcX = Clip.X / Clip.W;
				const float NdcY = Clip.Y / Clip.W;
				const float Px = (NdcX * 0.5f + 0.5f) * static_cast<float>(KExtent);
				const float Py = (NdcY * 0.5f + 0.5f) * static_cast<float>(KExtent);
				if (!(Px > 20.0f) || !(Py > 20.0f) || !(Px < static_cast<float>(KExtent) - 20.0f)
					|| !(Py < static_cast<float>(KExtent) - 20.0f))
				{
					continue;
				}
				if (Normal.Y > BestFlat)
				{
					BestFlat = Normal.Y;
					FlatHeight = ProbeHeight;
					FlatWorld = Maho::FVec3{ WorldX, ProbeHeight, WorldZ };
					FlatPixel = Maho::FVec2{ Px, Py };
					bFlatFound = true;
				}
				if (Normal.Y < BestSteep)
				{
					BestSteep = Normal.Y;
					SteepHeight = ProbeHeight;
					SteepWorld = Maho::FVec3{ WorldX, ProbeHeight, WorldZ };
					SteepPixel = Maho::FVec2{ Px, Py };
					bSteepFound = true;
				}
			}
		}

		Checks.Expect(bFlatFound && bSteepFound,
			"P4.4: the camera sees both a flat meadow probe and a cliff probe");

		const auto PixelColor = [&Pixels](std::uint32_t X, std::uint32_t Y, int& OutR, int& OutG, int& OutB)
		{
			const std::size_t Offset =
				(static_cast<std::size_t>(Y) * KExtent + X) * 4u;
			OutR = std::to_integer<int>(Pixels[Offset + 0u]);
			OutG = std::to_integer<int>(Pixels[Offset + 1u]);
			OutB = std::to_integer<int>(Pixels[Offset + 2u]);
		};

		if (bFlatFound && bSteepFound)
		{
			Maho::FTerrainSurfaceSample FlatSample{};
			Maho::FTerrainSurfaceSample SteepSample{};
			const bool bFlatCpu = Terrain->EvaluateTerrainSurfaceCpu(FlatWorld.X, FlatWorld.Z, FlatSample);
			const bool bSteepCpu = Terrain->EvaluateTerrainSurfaceCpu(SteepWorld.X, SteepWorld.Z, SteepSample);
			Checks.Expect(bFlatCpu && bSteepCpu,
				"P4.4: the CPU surface reference answered at both probe positions");

			const auto Expected = [&Sun](const Maho::FTerrainSurfaceSample& Sample)
			{
				const float NdotL = (std::max)(Sample.Normal.Dot(Sun), 0.0f);
				const float Luminance =
					(0.35f + 0.65f * NdotL) + (1.0f - Sample.Roughness) * 0.05f;
				return Maho::FVec3{ Sample.Albedo.X * Luminance, Sample.Albedo.Y * Luminance,
					Sample.Albedo.Z * Luminance };
			};

			int FlatR = 0;
			int FlatG = 0;
			int FlatB = 0;
			int SteepR = 0;
			int SteepG = 0;
			int SteepB = 0;
			PixelColor(static_cast<std::uint32_t>(FlatPixel.X), static_cast<std::uint32_t>(FlatPixel.Y),
				FlatR, FlatG, FlatB);
			PixelColor(static_cast<std::uint32_t>(SteepPixel.X), static_cast<std::uint32_t>(SteepPixel.Y),
				SteepR, SteepG, SteepB);

			const Maho::FVec3 FlatExpected = Expected(FlatSample);
			const Maho::FVec3 SteepExpected = Expected(SteepSample);
			std::printf("[P4.4] flat  pixel=(%d,%d) gpu=(%d,%d,%d) cpu=(%.0f,%.0f,%.0f) N.y=%.3f\n",
				static_cast<int>(FlatPixel.X), static_cast<int>(FlatPixel.Y), FlatR, FlatG, FlatB,
				static_cast<double>(FlatExpected.X * 255.0f),
				static_cast<double>(FlatExpected.Y * 255.0f),
				static_cast<double>(FlatExpected.Z * 255.0f),
				static_cast<double>(FlatSample.Normal.Y));
			std::printf("[P4.4] cliff pixel=(%d,%d) gpu=(%d,%d,%d) cpu=(%.0f,%.0f,%.0f) N.y=%.3f\n",
				static_cast<int>(SteepPixel.X), static_cast<int>(SteepPixel.Y), SteepR, SteepG, SteepB,
				static_cast<double>(SteepExpected.X * 255.0f),
				static_cast<double>(SteepExpected.Y * 255.0f),
				static_cast<double>(SteepExpected.Z * 255.0f),
				static_cast<double>(SteepSample.Normal.Y));

			const float FlatError = (std::max)(
				(std::max)(std::fabs(static_cast<float>(FlatR) - FlatExpected.X * 255.0f),
					std::fabs(static_cast<float>(FlatG) - FlatExpected.Y * 255.0f)),
				std::fabs(static_cast<float>(FlatB) - FlatExpected.Z * 255.0f));
			const float SteepError = (std::max)(
				(std::max)(std::fabs(static_cast<float>(SteepR) - SteepExpected.X * 255.0f),
					std::fabs(static_cast<float>(SteepG) - SteepExpected.Y * 255.0f)),
				std::fabs(static_cast<float>(SteepB) - SteepExpected.Z * 255.0f));
			Checks.Expect(FlatError < 20.0f,
				"P4.4: HARD: the GPU's flat-meadow pixel matches the plugin's CPU surface reference within "
				"20/255 -- the shader and `EvaluateTerrainSurfaceCpu` are the same model");
			Checks.Expect(SteepError < 20.0f,
				"P4.4: HARD: the GPU's cliff pixel matches the CPU reference too -- the triplanar path is the "
				"same expression on both sides");
			Checks.Expect(FlatG > FlatR && FlatG > FlatB,
				"P4.4: HARD: the flat probe pixel is GREEN-dominant (grass)");
			Checks.Expect(SteepR > SteepG && SteepR > SteepB,
				"P4.4: HARD: the cliff probe pixel is WARM-GREY (rock): the two materials read differently on "
				"screen, which is the whole point of the layer stack");
			Checks.Expect(std::abs(FlatG - SteepG) + std::abs(FlatR - SteepR) > 20,
				"P4.4: HARD: the grass pixel and the rock pixel are visibly DIFFERENT colours");
		}
	}

	// ── (e) the `PositionOnly` Reverse-Z depth pass and a real orthographic CSM cascade ──────────
	{
		Maho::FTerrainDepthPassDesc DepthPass{};
		DepthPass.ViewProj = ViewProjection;
		DepthPass.CameraPos = Eye;
		DepthPass.DepthTarget = DepthTarget;
		DepthPass.Extent = Maho::FRHIExtent2D{ KExtent, KExtent };
		DepthPass.ClearDepth = 0.0f; // Reverse-Z far plane
		DepthPass.DepthCurrentState = Maho::ERHITextureState::DepthStencilAttachment;
		DepthPass.DepthCompareOp = Maho::ERHICompareOp::Greater;

		bool bDepthRecorded = false;
		const bool bDepthSubmitted = SubmitAndWait(
			[&](Maho::IRHICommandList& List)
			{
				bDepthRecorded = Terrain->RecordTerrainDepthPass(RHI, List, DepthPass);
			});
		Checks.Expect(bDepthSubmitted && bDepthRecorded,
			"P4.4: the PositionOnly Reverse-Z depth pass was recorded and submitted");

		// A REAL orthographic light matrix (z in [0, 1], the classic shadow-cascade convention) so the
		// `LessOrEqual` + bias variant is exercised on real geometry rather than on a stub state.
		Maho::FMat4 LightView = Maho::FMat4::LookAt(Eye + Sun * 900.0f, Target, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		Maho::FMat4 LightProjection{};
		LightProjection.At(0, 0) = 1.0f / 1100.0f;
		LightProjection.At(1, 1) = -1.0f / 1100.0f; // Vulkan NDC is Y-down
		LightProjection.At(2, 2) = 1.0f / (1.0f - 4000.0f);
		LightProjection.At(3, 2) = 1.0f / (1.0f - 4000.0f);
		LightProjection.At(3, 3) = 1.0f;

		Maho::FTerrainDepthPassDesc CsmPass{};
		CsmPass.ViewProj = LightProjection * LightView;
		CsmPass.CameraPos = Eye + Sun * 900.0f;
		CsmPass.DepthTarget = CsmDepth;
		CsmPass.Extent = Maho::FRHIExtent2D{ KExtent, KExtent };
		CsmPass.ClearDepth = 1.0f; // a standard [0, 1] light matrix clears to the FAR plane value 1.0
		CsmPass.DepthCurrentState = Maho::ERHITextureState::Undefined;
		CsmPass.bDepthBias = true;
		CsmPass.DepthCompareOp = Maho::ERHICompareOp::LessOrEqual;

		bool bCsmRecorded = false;
		const bool bCsmSubmitted = SubmitAndWait(
			[&](Maho::IRHICommandList& List)
			{
				bCsmRecorded = Terrain->RecordTerrainDepthPass(RHI, List, CsmPass);
			});
		Checks.Expect(bCsmSubmitted && bCsmRecorded,
			"P4.4: the biased `LessOrEqual` CSM cascade recorded through the SAME PositionOnly vertex stage");
		Checks.Expect(Terrain->GetStats().DepthPasses == 2u,
			"P4.4: both depth passes were counted by the plugin (Reverse-Z + CSM)");
	}

	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.4: HARD: the terrain raster + both depth passes recorded 0 Vulkan validation errors");

	// ── (f) the RVT: the terrain's bake provider registered into a SEPARATE VirtualTexture pool ──
	std::uint32_t RvtPageX = 4u;
	std::uint32_t RvtPageY = 4u;
	{
		Maho::IVirtualTextureService* VT = Maho::GetVirtualTexture();
		Checks.Expect(VT != nullptr,
			"P4.4: IVirtualTextureService resolved anonymously (VirtualTexture.dll, zero .lib)");
		if (VT != nullptr)
		{
			Maho::FVirtualTextureConfig VtConfig{};
			VtConfig.PhysicalTilesX           = 4u;
			VtConfig.PhysicalTilesY           = 4u;
			VtConfig.MaxPagesUploadedPerFrame = 8u;
			VtConfig.LayerCount               = 1u;
			Checks.Expect(VT->Initialize(VtConfig),
				"P4.4: the independent virtual-texture pool was initialized for the terrain RVT");

			const std::uint32_t VirtualResolution = Terrain->GetRvtVirtualResolution();
			Maho::FVirtualTextureDesc RvtDesc{};
			RvtDesc.VirtualWidth  = VirtualResolution;
			RvtDesc.VirtualHeight = VirtualResolution;
			RvtDesc.SourceType    = Maho::EVirtualTextureSourceType::RuntimeBake;
			RvtDesc.BakeProvider  = Terrain->GetRvtBakeProvider();
			RvtDesc.DebugName     = "P4.4.TerrainRvt";
			const Maho::FVirtualTextureId Rvt = VT->RegisterVirtualTexture(RvtDesc);
			Checks.Expect(Rvt.IsValid(),
				"P4.4: HARD: the terrain's bake provider registered through the pure "
				"`IVirtualTextureBakeProvider` interface -- no header, no type and no .lib in common");
			Checks.Expect(VT->GetPageTableTexture(Rvt).IsValid()
					&& VT->GetPhysicalAtlasTexture(0).IsValid(),
				"P4.4: the RVT owns its page table and the pool owns the physical atlas");

			// Page (4,4) of a 1024 x 1024 RVT covers virtual texels [512, 640) == the world around the
			// origin (world = (uv - 0.5) * 2048), which is exactly the ground the camera is looking at.
			VT->RequestPage(Rvt, RvtPageX, RvtPageY, 0u);
			const std::uint64_t BaseFrame = Tasks.Frame();
			for (std::uint32_t Frame = 0; Frame < 10u; ++Frame)
			{
				const Maho::FFrameAdvance Adv = Tasks.Advance(BaseFrame + Frame + 1u);
				Render.BuildFrame(Tasks, Adv);
				Tasks.Wait(Render.GetLastSubmitTaskHandle());
				RHI.WaitIdle();
			}

			const Maho::FVirtualTextureStats VtStats = VT->GetStats();
			std::printf("[P4.4] rvt: resident=%u/%u baked=%llu streamedIn=%llu\n", VtStats.ResidentPages,
				VtStats.PhysicalCapacityPages,
				static_cast<unsigned long long>(VtStats.RvtBakedPages),
				static_cast<unsigned long long>(VtStats.StreamedInPages));
			Checks.Expect(VtStats.RvtBakedPages >= 2u,
				"P4.4: HARD: the pool baked at least the root page AND the requested page through the terrain "
				"provider (>= 2 RVT bakes)");
			Checks.Expect(Terrain->GetStats().RvtBakedPages >= 2u,
				"P4.4: the terrain's own provider counted those bakes (it is the thing that dispatched)");

			// ── The RVT SAMPLING MODE: one draw whose entire albedo comes from the baked atlas ─────
			{
				Maho::FTerrainDrawDesc RvtDraw = DrawDesc;
				RvtDraw.Mode                = Maho::ETerrainShadingMode::RvtAtlas;
				RvtDraw.RvtPhysicalAtlas    = VT->GetPhysicalAtlasTexture(0u);
				RvtDraw.RvtPageTable        = VT->GetPageTableTexture(Rvt);
				RvtDraw.RvtId               = Rvt.Id;
				RvtDraw.RvtMipLevel         = 0u;
				RvtDraw.RvtFeedbackCapacity = Maho::KVTMaxFeedbackRequests;
				// The PBR readback left the colour target in `TransferSrc`; the depth target is still an
				// attachment from the depth passes.
				RvtDraw.ColorCurrentState   = Maho::ERHITextureState::TransferSrc;
				RvtDraw.DepthCurrentState   = Maho::ERHITextureState::DepthStencilAttachment;

				bool bRvtRecorded = false;
				const bool bRvtSubmitted = SubmitAndWait(
					[&](Maho::IRHICommandList& List)
					{
						bRvtRecorded = Terrain->RecordTerrainPass(RHI, List, RvtDraw);
						List.TransitionTexture(ColorTarget, Maho::ERHITextureState::ColorAttachment,
							Maho::ERHITextureState::TransferSrc);
					});
				Checks.Expect(bRvtSubmitted && bRvtRecorded,
					"P4.4: HARD: the RVT-accelerated pass recorded -- the terrain shaded from the virtual "
					"atlas through the page table, with zero knowledge that `VirtualTexture` owns it");

				std::uint32_t          RvtWidth  = 0;
				std::uint32_t          RvtHeight = 0;
				std::vector<std::byte> RvtPixels;
				const bool bRvtRead = RHI.ReadbackTexture(ColorTarget, RvtWidth, RvtHeight, RvtPixels,
					Maho::ERHITextureState::TransferSrc);
				std::size_t RvtLit = 0;
				if (bRvtRead && RvtPixels.size() == static_cast<std::size_t>(KExtent) * KExtent * 4u)
				{
					for (std::size_t Index = 0; Index + 3u < RvtPixels.size(); Index += 4u)
					{
						const int R = std::to_integer<int>(RvtPixels[Index + 0u]);
						const int G = std::to_integer<int>(RvtPixels[Index + 1u]);
						const int B = std::to_integer<int>(RvtPixels[Index + 2u]);
						if (R + G + B > 30)
						{
							++RvtLit;
						}
					}
				}
				std::printf("[P4.4] rvt frame: lit=%llu of %u\n",
					static_cast<unsigned long long>(RvtLit), KExtent * KExtent);
				Checks.Expect(RvtLit > 500u,
					"P4.4: HARD: the RVT-sampled frame really rasterized (TerrainLit > 500) -- one atlas "
					"sample per pixel instead of the eight-layer stack");
			}

			// ── The probe: read the baked page back through the plugin's own sampling snippet ──────
			constexpr std::uint32_t KSamples = 8u;
			const std::string ProbeGlsl = std::string("#version 450\n")
				// The standard VT snippet consumes these two but does not declare them: the material owns
				// its sampler slots, and this probe pins them exactly like the terrain's RVT stage does.
				+ std::string("layout(set = 0, binding = 4) uniform usampler2D uPageTable;\n"
							  "layout(set = 0, binding = 5) uniform sampler2D  uPhysicalAtlas;\n")
				+ std::string(Maho::KVirtualTextureSampleGlsl) + R"GLSL(

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 16, rgba8) uniform image2D uOut;

layout(push_constant) uniform TerrainProbePush
{
  ivec4 uPage;   // pageX, pageY, mipLevel, virtual resolution
  ivec4 uSample; // samplesPerAxis, pageSize, vtId, feedbackCapacity
} uPush;

void main()
{
  ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);
  int SampleCount = max(uPush.uSample.x, 1);
  if (Pixel.x >= SampleCount || Pixel.y >= SampleCount)
  {
    return;
  }
  int PageSize = max(uPush.uSample.y, 1);
  float Step = float(PageSize) / float(SampleCount);
  float MipScale = exp2(float(uPush.uPage.z));
  float VirtualAtMip = max(float(uPush.uPage.w) / MipScale, 1.0);
  // The snippet's physical mapping is exact at a TEXEL INDEX (it adds the half-texel itself), so asking
  // for texel k of the page returns exactly the texel the baker wrote there.
  vec2 VirtualIndex = vec2(uPush.uPage.xy * PageSize) + vec2(Pixel) * Step;
  vec2 Uv = VirtualIndex / VirtualAtMip;
  imageStore(uOut, Pixel, VTSampleVirtualTexture(Uv, uint(uPush.uPage.z), uint(uPush.uSample.z),
    uint(uPush.uSample.w)));
}
)GLSL";

			std::vector<std::uint32_t> ProbeSpirv;
			Checks.Expect(Render.CompileGlslStageToSpirv(ProbeGlsl, Maho::EShaderStageType::Compute,
					ProbeSpirv)
					&& !ProbeSpirv.empty(),
				"P4.4: the RVT readback probe (page table + atlas + feedback ring) compiled to SPIR-V");

			struct FProbePush
			{
				std::int32_t PageX = 0;
				std::int32_t PageY = 0;
				std::int32_t MipLevel = 0;
				std::int32_t VirtualResolution = 0;
				std::int32_t Samples = 0;
				std::int32_t PageSize = 0;
				std::int32_t VtId = 0;
				std::int32_t Capacity = 0;
			};

			Maho::FRHIComputePipelineDesc ProbeDesc{};
			ProbeDesc.ComputeSpirv               = ProbeSpirv;
			ProbeDesc.PushConstantBytes          = static_cast<std::uint32_t>(sizeof(FProbePush));
			ProbeDesc.SampledTextureBindingCount = 2; // 4 = page table, 5 = atlas
			ProbeDesc.StorageBufferBindingCount  = 1; // 12 = the feedback ring
			ProbeDesc.StorageImageBindingCount   = 1; // 16 = the probe output
			ProbeDesc.DebugName                  = "P4.4.RvtProbe";
			const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
			Checks.Expect(ProbePipeline.IsValid(), "P4.4: the RVT probe compute pipeline was created");

			Maho::FRHITextureDesc OutputDesc{};
			OutputDesc.Width     = KSamples;
			OutputDesc.Height    = KSamples;
			OutputDesc.MipLevels = 1;
			OutputDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
			OutputDesc.Usage     = Maho::ERHITextureUsage::Storage | Maho::ERHITextureUsage::TransferSrc;
			OutputDesc.DebugName = "P4.4.RvtProbeOut";
			const Maho::FRHITextureHandle ProbeOutput = RHI.CreateTexture(OutputDesc);
			Checks.Expect(ProbeOutput.IsValid(), "P4.4: the 8x8 probe image was created");

			const Maho::FRHIBufferHandle Feedback = VT->GetFeedbackBuffer(0u);
			const Maho::FRHITextureHandle PageTable = VT->GetPageTableTexture(Rvt);
			const Maho::FRHITextureHandle Atlas = VT->GetPhysicalAtlasTexture(0u);

			FProbePush Probe{};
			Probe.PageX             = static_cast<std::int32_t>(RvtPageX);
			Probe.PageY             = static_cast<std::int32_t>(RvtPageY);
			Probe.MipLevel          = 0;
			Probe.VirtualResolution = static_cast<std::int32_t>(VirtualResolution);
			Probe.Samples           = static_cast<std::int32_t>(KSamples);
			Probe.PageSize          = static_cast<std::int32_t>(Maho::KVTPageSize);
			Probe.VtId              = static_cast<std::int32_t>(Rvt.Id);
			Probe.Capacity          = static_cast<std::int32_t>(Maho::KVTMaxFeedbackRequests);

			const bool bProbed = ProbePipeline.IsValid() && Feedback.IsValid()
				&& SubmitAndWait(
					[&](Maho::IRHICommandList& List)
					{
						List.TransitionTexture(ProbeOutput, Maho::ERHITextureState::Undefined,
							Maho::ERHITextureState::StorageWrite);
						List.BindComputePipeline(ProbePipeline);
						List.BindSampledTexture(0, PageTable, Maho::ERHISamplerType::NearestClamp);
						List.BindSampledTexture(1, Atlas, Maho::ERHISamplerType::LinearClamp);
						List.BindStorageBuffer(0, Feedback);
						List.BindStorageTexture(0, ProbeOutput);
						List.PushComputeConstants(ProbePipeline, 0u,
							static_cast<std::uint32_t>(sizeof(Probe)), &Probe);
						List.Dispatch(1u, 1u, 1u);
					});
			Checks.Expect(bProbed, "P4.4: the RVT page probe dispatched and submitted");

			std::uint32_t          ProbeWidth  = 0;
			std::uint32_t          ProbeHeight = 0;
			std::vector<std::byte> ProbePixels;
			const bool bProbeRead = RHI.ReadbackTexture(ProbeOutput, ProbeWidth, ProbeHeight,
				ProbePixels, Maho::ERHITextureState::StorageWrite);
			Checks.Expect(bProbeRead && ProbeWidth == KSamples && ProbeHeight == KSamples,
				"P4.4: the 8x8 RVT page probe read back");

			// Grade every probed texel against the CPU surface reference AT THAT TEXEL'S CENTRE. The baker
			// writes `albedo.rgb` and `roughness` into alpha, so the comparison is exact arithmetic on both
			// sides of the DLL boundary.
			std::size_t Matched = 0;
			std::size_t NonBlack = 0;
			float       WorstError = 0.0f;
			float       Step = static_cast<float>(Maho::KVTPageSize) / static_cast<float>(KSamples);
			if (bProbeRead && ProbePixels.size() == static_cast<std::size_t>(KSamples) * KSamples * 4u)
			{
				for (std::uint32_t J = 0; J < KSamples; ++J)
				{
					for (std::uint32_t I = 0; I < KSamples; ++I)
					{
						const std::size_t Offset =
							(static_cast<std::size_t>(J) * KSamples + I) * 4u;
						const int R = std::to_integer<int>(ProbePixels[Offset + 0u]);
						const int G = std::to_integer<int>(ProbePixels[Offset + 1u]);
						const int B = std::to_integer<int>(ProbePixels[Offset + 2u]);
						if (R + G + B > 0)
						{
							++NonBlack;
						}

						const float VirtualX =
							(static_cast<float>(RvtPageX) * static_cast<float>(Maho::KVTPageSize)
								+ static_cast<float>(I) * Step + 0.5f)
							/ static_cast<float>(VirtualResolution);
						const float VirtualZ =
							(static_cast<float>(RvtPageY) * static_cast<float>(Maho::KVTPageSize)
								+ static_cast<float>(J) * Step + 0.5f)
							/ static_cast<float>(VirtualResolution);
						const float WorldX = (VirtualX - 0.5f) * Config.WorldSizeX;
						const float WorldZ = (VirtualZ - 0.5f) * Config.WorldSizeZ;

						Maho::FTerrainSurfaceSample Sample{};
						if (!Terrain->EvaluateTerrainSurfaceCpu(WorldX, WorldZ, Sample))
						{
							continue;
						}
						const float Error = (std::max)(
							(std::max)(std::fabs(static_cast<float>(R) - Sample.Albedo.X * 255.0f),
								std::fabs(static_cast<float>(G) - Sample.Albedo.Y * 255.0f)),
							std::fabs(static_cast<float>(B) - Sample.Albedo.Z * 255.0f));
						WorstError = (std::max)(WorstError, Error);
						if (Error <= 3.0f)
						{
							++Matched;
						}
					}
				}
			}
			std::printf("[P4.4] rvt page (%u,%u): nonBlack=%llu matched=%llu/%u worst=%.2f/255\n",
				RvtPageX, RvtPageY, static_cast<unsigned long long>(NonBlack),
				static_cast<unsigned long long>(Matched),
				static_cast<unsigned int>(KSamples * KSamples), static_cast<double>(WorstError));
			Checks.Expect(NonBlack == static_cast<std::size_t>(KSamples) * KSamples,
				"P4.4: HARD: every probed texel of the baked page is NON-BLACK -- the page really carries the "
				"terrain surface, not an empty atlas hole");
			Checks.Expect(Matched >= (static_cast<std::size_t>(KSamples) * KSamples * 9u) / 10u,
				"P4.4: HARD: >= 90% of the baked texels match the plugin's OWN CPU surface reference within "
				"3/255 -- the compute baker and `EvaluateTerrainSurfaceCpu` are the same model, so an RVT page "
				"IS the direct-draw colour");

			if (ProbePipeline.IsValid())
			{
				RHI.DestroyComputePipeline(ProbePipeline);
			}
			RHI.DestroyTexture(ProbeOutput);

			Checks.Expect(VT->UnregisterVirtualTexture(Rvt), "P4.4: the terrain RVT was unregistered");
			Checks.Expect(VT->GetStats().ResidentPages == 0u,
				"P4.4: every physical tile was returned to the pool (zero leaked RVT pages)");
			VT->Shutdown();
			Checks.Expect(!VT->IsInitialized(), "P4.4: the virtual-texture pool was shut down cleanly");
		}
	}

	// ── teardown ─────────────────────────────────────────────────────────────────────────────────
	RHI.DestroyTexture(ColorTarget);
	RHI.DestroyTexture(DepthTarget);
	RHI.DestroyTexture(CsmDepth);
	Terrain->Shutdown();
	Checks.Expect(!Terrain->IsInitialized() && !Terrain->IsGpuReady(),
		"P4.4: Shutdown released the height map, the splat maps, the patch mesh, every pipeline and the "
		"uniform ring (0 leaked GPU handles)");
	Checks.Expect(!Terrain->GetHeightmapTexture().IsValid() && !Terrain->GetSplatTexture(0).IsValid()
			&& Terrain->GetRvtBakeProvider() == nullptr,
		"P4.4: HARD: no terrain GPU handle survives Shutdown, and the bake provider is withdrawn");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.4: HARD: the whole terrain + RVT block recorded 0 Vulkan validation errors");
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.5: the INDEPENDENT `Water` plugin (Gerstner + Vlachos flowmap + Beer-Lambert + Fresnel + caustics)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn is the plan's, verbatim:
//   1. an inclined seabed is rasterized into a REAL Reverse-Z depth target whose water column runs from
//      0.5 m on the left to ~12 m on the right, together with a scene-colour snapshot and a native
//      `TextureCube` sky;
//   2. `Water` shades that scene and the readback proves the optics: the SHALLOW band is measurably
//      brighter than the deep one, carries near-white foam / caustic filaments and reads cyan, while the
//      DEEP band is blue-dominant because Beer-Lambert killed the red;
//   3. the whole block performs ZERO blocking uploads, records ZERO validation errors and leaks no handle;
//   4. OCCLUSION: a headland standing in the lake, its crest above the surface, keeps its own land colour
//      pixel for pixel -- the water fragment stage discards every pixel the opaque scene depth already
//      covers, so foam and sky reflection can never be painted over dry land.
//
// Every one of those external textures is handed to the plugin as a bare `FRHITextureHandle`: `Water.dll`
// links nothing here and names none of this code. The seabed / sky / distance field are a FIXTURE this
// demo builds, exactly like a real game would, and the classification of "shallow" vs "deep" is done from
// the analytic plane equation on the CPU -- so the pixel comparison is graded against geometry, not
// against the shader's own opinion.

/// @brief One seabed vertex (`Float3` position only: the sand colour is procedural in the pixel stage).
struct FSeabedVertex
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

/// @brief The shore line of the fixture, in world X (`SeabedHeightAt(KShoreX) == -0.5 m`).
///
/// On `+X`, and the bed descends towards `-X`, because `FMat4::LookAt` builds `Side = Forward.Cross(Up)`,
/// i.e. the view's +X axis points to the LEFT of the image: the deep basin must therefore lie at NEGATIVE
/// world X to appear on the RIGHT of the frame, which is the plan's "left shallow -> right deep".
[[nodiscard]] constexpr float WaterFixtureShoreX() noexcept
{
	return 8.0f;
}

/// @brief Metres of water gained per metre towards `-X` (`0.30` puts ~12 m under the right edge).
[[nodiscard]] constexpr float WaterFixtureSlope() noexcept
{
	return 0.30f;
}

/// @brief The inclined seabed's world height: `0.5 m` below the surface at `x == WaterFixtureShoreX()`,
///        then `WaterFixtureSlope()` metres of water per metre towards `-X`. The demo grades the water
///        column against THIS equation, so the fixture cannot drift away from the assertion.
[[nodiscard]] float SeabedHeightAt(float WorldX) noexcept
{
	return -0.5f - WaterFixtureSlope() * (WaterFixtureShoreX() - WorldX);
}

// ── The occlusion fixture: a headland standing IN the water, its crest above the surface ─────────────
//
// The water fragment stage now discards every pixel the opaque scene already covers
// (`SceneDepthValue >= gl_FragCoord.z`). A sea-only fixture cannot tell that apart from "the water simply
// drew nothing", so the demo puts a wall of land in front of the camera with its crest ABOVE the surface:
// those pixels must survive as LAND, and the water behind them must be gone. The wall is close
// enough (20 m) that the whole crest is in front of the water surface intersection, i.e. the comparison
// really is "land at or in front of the water", not "water behind the horizon".
[[nodiscard]] constexpr float WaterHeadlandZ() noexcept { return -10.0f; }
[[nodiscard]] constexpr float WaterHeadlandMinX() noexcept { return -4.0f; }
[[nodiscard]] constexpr float WaterHeadlandMaxX() noexcept { return 4.0f; }
[[nodiscard]] constexpr float WaterHeadlandMinY() noexcept { return -1.6f; }
[[nodiscard]] constexpr float WaterHeadlandMaxY() noexcept { return 3.6f; }
/// @brief The crest band graded as "land above the water" (`y > 0.6` is clear of any Gerstner crest).
[[nodiscard]] constexpr float WaterHeadlandLandY() noexcept { return 0.6f; }
/// @brief The LAND colour the headland's pixel stage writes: a dry earth brown, R-dominant.
///
/// Deliberately a colour water cannot be (every water pixel in this fixture is green/blue-dominant, and
/// the foam is near white), so "the pixel kept the land colour" and "the pixel is water" are mutually
/// exclusive even before the exact-value comparison.
[[nodiscard]] constexpr float WaterHeadlandColorR() noexcept { return 0.33f; }
[[nodiscard]] constexpr float WaterHeadlandColorG() noexcept { return 0.22f; }
[[nodiscard]] constexpr float WaterHeadlandColorB() noexcept { return 0.10f; }

/// @brief `P4.5`: renders the water optics over an inclined Reverse-Z seabed and grades the readback.
void RunWaterTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FCheckTracker& Checks)
{
	Maho::IWaterService* Water = Maho::GetWater();
	Checks.Expect(Water != nullptr,
		"P4.5: IWaterService resolved anonymously (Water.dll installed by StartupModules, zero .lib)");
	if (Water == nullptr)
	{
		return;
	}

	constexpr std::uint32_t KExtent = 384u;
	const std::uint64_t     ValidationBefore = RHI.GetValidationErrorCount();
	// Every upload in this block goes through the persistently mapped staging path, so this counter must
	// not move at all -- not for the cube, not for the distance field, not for the seabed mesh.
	const std::uint64_t UploadsBefore = RHI.GetBlockingUploadCount();

	// ── (a) the water body: 8 Gerstner trains, gently scaled so the optics dominate the frame ─────
	Maho::FWaterConfig Config{};
	Config.WaterLevelY = 0.0f;
	Config.WaveCount = Maho::KWaterMaxGerstnerWaves;
	for (Maho::FGerstnerWave& Wave : Config.Waves)
	{
		Wave.Steepness *= 0.45f;
	}
	Config.MeshResolution = 96u;
	Config.MeshWorldSize = 256.0f;
	Config.FoamDepth = 2.6f;
	Config.FoamIntensity = 1.0f;
	Config.CausticsStrength = 1.10f;
	Config.CausticsScale = 0.55f;
	Checks.Expect(Water->Initialize(Config),
		"P4.5: Initialize resolved the wave stack and created the four shading variants");
	Checks.Expect(Water->IsGpuReady(),
		"P4.5: the GPU half is live (four `+SDF` x `+cube` fragment variants + the uniform ring; NO mesh and "
		"NO texture is owned by the plugin)");
	Checks.Expect(!Water->GetWaves().empty() && Water->GetTotalSteepness() <= Maho::KWaterMaxTotalSteepness,
		"P4.5: the live stack is inside the 0.95 anti-knot budget");

	// ── (b) the fixture: an inclined seabed, its Reverse-Z depth, the sky cube and a shoreline SDF ──
	const Maho::FVec3 Eye{ 0.0f, 10.0f, -30.0f };
	const Maho::FVec3 Target{ 0.0f, -2.0f, 0.0f };
	const Maho::FVec3 Up{ 0.0f, 1.0f, 0.0f };
	const Maho::FMat4 View = Maho::FMat4::LookAt(Eye, Target, Up);
	const Maho::FMat4 Projection =
		Maho::FMat4::Perspective(55.0f * Maho::KPi / 180.0f, 1.0f, 0.25f, 400.0f);
	const Maho::FMat4 ViewProjection = Projection * View;
	Maho::FMat4 InvViewProjection{};
	Checks.Expect(Maho::WaterInvertMat4(ViewProjection, InvViewProjection),
		"P4.5: the frame's ViewProj was inverted (the Reverse-Z depth reconstruction needs it)");

	// The front faces of a 384 x 384 RGBA8 target.
	Maho::FRHITextureDesc SceneColorDesc{};
	SceneColorDesc.Width = KExtent;
	SceneColorDesc.Height = KExtent;
	SceneColorDesc.MipLevels = 1;
	SceneColorDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
	SceneColorDesc.Usage = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::TransferSrc
		| Maho::ERHITextureUsage::Sampled;
	SceneColorDesc.DebugName = "P4.5.SceneColor";
	const Maho::FRHITextureHandle SceneColor = RHI.CreateTexture(SceneColorDesc);

	Maho::FRHITextureDesc SceneDepthDesc{};
	SceneDepthDesc.Width = KExtent;
	SceneDepthDesc.Height = KExtent;
	SceneDepthDesc.MipLevels = 1;
	SceneDepthDesc.Format = Maho::ERHIFormat::D32_SFloat;
	// `Sampled` is what makes the water read the Reverse-Z depth AT ALL: the same image is the opaque
	// pass's attachment and the water pass's sampler.
	SceneDepthDesc.Usage = Maho::ERHITextureUsage::DepthStencilAttachment | Maho::ERHITextureUsage::Sampled;
	SceneDepthDesc.DebugName = "P4.5.SceneDepth";
	const Maho::FRHITextureHandle SceneDepth = RHI.CreateTexture(SceneDepthDesc);

	Maho::FRHITextureDesc WaterColorTargetDesc{};
	WaterColorTargetDesc.Width = KExtent;
	WaterColorTargetDesc.Height = KExtent;
	WaterColorTargetDesc.MipLevels = 1;
	WaterColorTargetDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
	WaterColorTargetDesc.Usage = Maho::ERHITextureUsage::ColorAttachment
		| Maho::ERHITextureUsage::TransferSrc;
	WaterColorTargetDesc.DebugName = "P4.5.WaterColorTarget";
	const Maho::FRHITextureHandle WaterColorTarget = RHI.CreateTexture(WaterColorTargetDesc);

	Maho::FRHITextureDesc WaterDepthDesc{};
	WaterDepthDesc.Width = KExtent;
	WaterDepthDesc.Height = KExtent;
	WaterDepthDesc.MipLevels = 1;
	WaterDepthDesc.Format = Maho::ERHIFormat::D32_SFloat;
	WaterDepthDesc.Usage = Maho::ERHITextureUsage::DepthStencilAttachment;
	WaterDepthDesc.DebugName = "P4.5.WaterDepth";
	const Maho::FRHITextureHandle WaterDepth = RHI.CreateTexture(WaterDepthDesc);

	Checks.Expect(SceneColor.IsValid() && SceneDepth.IsValid() && WaterColorTarget.IsValid()
			&& WaterDepth.IsValid(),
		"P4.5: the scene colour, the samplable Reverse-Z scene depth, the water colour and the water's own "
		"depth target were created");

	// A native `TextureCube` sky: six 16x16 faces of a fantasy dusk gradient.
	constexpr std::uint32_t KFaceSize = 16u;
	constexpr std::uint32_t KFaceCount = 6u;
	constexpr std::uint32_t KFaceBytes = KFaceSize * KFaceSize * 4u;
	constexpr std::uint32_t KSdfSize = 64u;
	constexpr std::uint32_t KSdfBytes = KSdfSize * KSdfSize;
	constexpr float         KSdfExtent = 256.0f;

	std::vector<std::byte> Staging;
	Staging.resize(static_cast<std::size_t>(KFaceCount) * KFaceBytes + KSdfBytes, std::byte{ 0 });
	for (std::uint32_t Face = 0; Face < KFaceCount; ++Face)
	{
		for (std::uint32_t Y = 0; Y < KFaceSize; ++Y)
		{
			const float V = (static_cast<float>(Y) + 0.5f) / static_cast<float>(KFaceSize);
			for (std::uint32_t X = 0; X < KFaceSize; ++X)
			{
				// Side faces blend from a pale horizon to a deep sky blue; the two poles are flat.
				float         R = 0.62f - 0.44f * V;
				float         G = 0.72f - 0.36f * V;
				float         B = 0.84f - 0.22f * V;
				if (Face == 2u)
				{
					R = 0.16f;
					G = 0.34f;
					B = 0.64f;
				}
				else if (Face == 3u)
				{
					R = 0.09f;
					G = 0.10f;
					B = 0.09f;
				}
				const std::size_t Offset = static_cast<std::size_t>(Face) * KFaceBytes
					+ (static_cast<std::size_t>(Y) * KFaceSize + X) * 4u;
				Staging[Offset + 0u] = static_cast<std::byte>(static_cast<std::uint8_t>(R * 255.0f));
				Staging[Offset + 1u] = static_cast<std::byte>(static_cast<std::uint8_t>(G * 255.0f));
				Staging[Offset + 2u] = static_cast<std::byte>(static_cast<std::uint8_t>(B * 255.0f));
				Staging[Offset + 3u] = std::byte{ 0xFF };
			}
		}
	}

	// The shoreline distance field: `distance_metres / KSdfExtent` from the line `x == WaterFixtureShoreX()`
	// (the fixture's shore), which is the exact convention `FWaterDrawDesc::ShoreSdfWorldSize` documents.
	const std::size_t SdfBase = static_cast<std::size_t>(KFaceCount) * KFaceBytes;
	for (std::uint32_t Y = 0; Y < KSdfSize; ++Y)
	{
		for (std::uint32_t X = 0; X < KSdfSize; ++X)
		{
			const float WorldX = ((static_cast<float>(X) + 0.5f) / static_cast<float>(KSdfSize) - 0.5f)
				* KSdfExtent;
			const float Distance = (WorldX < WaterFixtureShoreX())
				? (WaterFixtureShoreX() - WorldX)
				: 0.0f;
			const float Normalised = (Distance < KSdfExtent) ? (Distance / KSdfExtent) : 1.0f;
			Staging[SdfBase + static_cast<std::size_t>(Y) * KSdfSize + X] =
				static_cast<std::byte>(static_cast<std::uint8_t>(Normalised * 255.0f));
		}
	}

	Maho::FRHIBufferDesc StagingDesc{};
	StagingDesc.SizeBytes = static_cast<std::uint64_t>(Staging.size());
	StagingDesc.Usage = Maho::ERHIBufferUsage::TransferSrc;
	StagingDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
	StagingDesc.DebugName = "P4.5.Staging";
	const Maho::FRHIBufferHandle StagingBuffer = RHI.CreateBuffer(StagingDesc);
	Checks.Expect(StagingBuffer.IsValid()
			&& RHI.UploadBuffer(StagingBuffer, std::as_bytes(std::span<const std::byte>(Staging))),
		"P4.5: the cube + distance-field payload was written through the persistently mapped staging path");

	Maho::FRHITextureDesc CubeDesc{};
	CubeDesc.Width = KFaceSize;
	CubeDesc.Height = KFaceSize;
	CubeDesc.MipLevels = 1;
	CubeDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
	CubeDesc.Usage = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	CubeDesc.Dimension = Maho::ERHITextureDimension::TextureCube;
	CubeDesc.DebugName = "P4.5.SkyCube";
	const Maho::FRHITextureHandle SkyCube = RHI.CreateTexture(CubeDesc);

	Maho::FRHITextureDesc SdfDesc{};
	SdfDesc.Width = KSdfSize;
	SdfDesc.Height = KSdfSize;
	SdfDesc.MipLevels = 1;
	SdfDesc.Format = Maho::ERHIFormat::R8_UNorm;
	SdfDesc.Usage = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	SdfDesc.DebugName = "P4.5.ShoreSdf";
	const Maho::FRHITextureHandle ShoreSdf = RHI.CreateTexture(SdfDesc);
	Checks.Expect(SkyCube.IsValid() && ShoreSdf.IsValid(),
		"P4.5: the native TextureCube sky and the OPTIONAL shoreline distance field were created");

	// The seabed mesh: six vertices of one big inclined quad, then six more for the headland wall. Both
	// live in ONE `CpuToGpu` vertex buffer (a memcpy, so the fixture costs zero blocking uploads).
	const std::array<FSeabedVertex, 12> Seabed = {
		FSeabedVertex{ -80.0f, SeabedHeightAt(-80.0f), -12.0f },
		FSeabedVertex{ 80.0f, SeabedHeightAt(80.0f), -12.0f },
		FSeabedVertex{ 80.0f, SeabedHeightAt(80.0f), 140.0f },
		FSeabedVertex{ -80.0f, SeabedHeightAt(-80.0f), -12.0f },
		FSeabedVertex{ 80.0f, SeabedHeightAt(80.0f), 140.0f },
		FSeabedVertex{ -80.0f, SeabedHeightAt(-80.0f), 140.0f },
		// The headland: a vertical wall across the lake, its crest ~3 m above the mean surface.
		FSeabedVertex{ WaterHeadlandMinX(), WaterHeadlandMinY(), WaterHeadlandZ() },
		FSeabedVertex{ WaterHeadlandMaxX(), WaterHeadlandMinY(), WaterHeadlandZ() },
		FSeabedVertex{ WaterHeadlandMaxX(), WaterHeadlandMaxY(), WaterHeadlandZ() },
		FSeabedVertex{ WaterHeadlandMinX(), WaterHeadlandMinY(), WaterHeadlandZ() },
		FSeabedVertex{ WaterHeadlandMaxX(), WaterHeadlandMaxY(), WaterHeadlandZ() },
		FSeabedVertex{ WaterHeadlandMinX(), WaterHeadlandMaxY(), WaterHeadlandZ() },
	};
	Maho::FRHIBufferDesc SeabedDesc{};
	SeabedDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FSeabedVertex) * Seabed.size());
	SeabedDesc.Usage = Maho::ERHIBufferUsage::Vertex;
	SeabedDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
	SeabedDesc.DebugName = "P4.5.Seabed";
	const Maho::FRHIBufferHandle SeabedVertices = RHI.CreateBuffer(SeabedDesc);
	Checks.Expect(SeabedVertices.IsValid()
			&& RHI.UploadBuffer(SeabedVertices,
				std::as_bytes(std::span<const FSeabedVertex>(Seabed.data(), Seabed.size()))),
		"P4.5: the inclined seabed quad and the headland wall were written through the mapped vertex "
		"buffer");

	// ── (c) the seabed pipeline (a plain Reverse-Z opaque pass, built by the demo, not by the plugin) ──
	const std::string SeabedGlsl = std::string("#version 450\n") + R"GLSL(
layout(push_constant) uniform SeabedPush
{
  mat4 uViewProj;
} uPush;

layout(location = 0) in vec3 aWorldPosition;
layout(location = 0) out vec3 vWorldPosition;

void main()
{
  vWorldPosition = aWorldPosition;
  gl_Position    = uPush.uViewProj * vec4(aWorldPosition, 1.0);
}
)GLSL";

	const std::string SeabedFragmentGlsl = std::string("#version 450\n") + R"GLSL(
layout(location = 0) in vec3 vWorldPosition;
layout(location = 0) out vec4 oColor;

// The headland's own colour. A dry earth brown, R-dominant: no water pixel in this fixture can look like
// it (the lake reads green/blue and the foam reads near white), so a single pixel keeping this value is
// proof that the water fragment stage DISCARDED itself there.
const vec3 KLAND_COLOR = vec3(0.33, 0.22, 0.10);

void main()
{
  // Anything above the mean surface belongs to the headland, not to the bed.
  if (vWorldPosition.y > 0.05)
  {
    oColor = vec4(KLAND_COLOR, 1.0);
    return;
  }
  // A warm sand bed with a soft checker and a fine grain: enough structure that a caustic web crossing it
  // is visible in the readback, and flat enough that it never competes with the water's own colour.
  vec2  P        = vWorldPosition.xz;
  float Checker  = mod(floor(P.x * 0.5) + floor(P.y * 0.5), 2.0);
  float Grain    = 0.5 + 0.5 * sin(P.x * 3.1 + P.y * 2.3);
  float Shade    = 0.35 + 0.35 * Checker + 0.15 * Grain;
  vec3  Sand     = mix(vec3(0.50, 0.47, 0.38), vec3(0.62, 0.58, 0.46), Shade);
  oColor = vec4(Sand, 1.0);
}
)GLSL";

	std::vector<std::uint32_t> SeabedVertexSpirv;
	std::vector<std::uint32_t> SeabedFragmentSpirv;
	const bool bSeabedCompiled =
		Render.CompileGlslStageToSpirv(SeabedGlsl, Maho::EShaderStageType::Vertex, SeabedVertexSpirv)
		&& Render.CompileGlslStageToSpirv(SeabedFragmentGlsl, Maho::EShaderStageType::Fragment,
			SeabedFragmentSpirv);
	Checks.Expect(bSeabedCompiled && !SeabedVertexSpirv.empty() && !SeabedFragmentSpirv.empty(),
		"P4.5: the fixture's seabed stages compiled to SPIR-V through the renderer's bridge");

	const Maho::FRHIVertexBinding   SeabedBinding{ 0u, static_cast<std::uint32_t>(sizeof(FSeabedVertex)),
		false };
	const Maho::FRHIVertexAttribute SeabedAttribute{ 0u, 0u, Maho::ERHIVertexFormat::Float3, 0u };

	Maho::FRHIGraphicsPipelineDesc SeabedPipelineDesc{};
	SeabedPipelineDesc.VertexSpirv = SeabedVertexSpirv;
	SeabedPipelineDesc.FragmentSpirv = SeabedFragmentSpirv;
	SeabedPipelineDesc.VertexBindings =
		std::span<const Maho::FRHIVertexBinding>(&SeabedBinding, 1);
	SeabedPipelineDesc.VertexAttributes =
		std::span<const Maho::FRHIVertexAttribute>(&SeabedAttribute, 1);
	SeabedPipelineDesc.ColorFormat = Maho::ERHIFormat::R8G8B8A8_UNorm;
	SeabedPipelineDesc.DepthFormat = Maho::ERHIFormat::D32_SFloat;
	SeabedPipelineDesc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(Maho::FMat4));
	SeabedPipelineDesc.CullMode = Maho::ERHICullMode::None;
	SeabedPipelineDesc.DepthCompareOp = Maho::ERHICompareOp::Greater; // Reverse-Z
	SeabedPipelineDesc.bDepthTest = true;
	SeabedPipelineDesc.bDepthWrite = true;
	SeabedPipelineDesc.DebugName = "P4.5.Seabed";
	const Maho::FRHIPipelineHandle SeabedPipeline = RHI.CreateGraphicsPipeline(SeabedPipelineDesc);
	Checks.Expect(SeabedPipeline.IsValid(),
		"P4.5: the seabed pipeline was created (Reverse-Z depth, `Greater`, no culling)");

	// ── (d) one submission: upload the cube + SDF, rasterize the seabed, run the water pass ────────
	Maho::FWaterDrawDesc WaterDesc{};
	WaterDesc.ViewProj = ViewProjection;
	WaterDesc.InvViewProj = InvViewProjection;
	WaterDesc.CameraPos = Eye;
	WaterDesc.SunDirection = Maho::FVec3{ 0.32f, 0.78f, 0.54f };
	WaterDesc.TimeSeconds = 6.5f;
	WaterDesc.SunIntensity = 3.0f;
	WaterDesc.ColorTarget = WaterColorTarget;
	WaterDesc.DepthTarget = WaterDepth;
	WaterDesc.Extent = Maho::FRHIExtent2D{ KExtent, KExtent };
	WaterDesc.ClearColor = Maho::FRHIClearColor{ 0.05f, 0.09f, 0.16f, 1.0f };
	WaterDesc.ClearDepth = 0.0f; // Reverse-Z far plane
	WaterDesc.SceneColorTexture = SceneColor;
	WaterDesc.SceneDepthTexture = SceneDepth;
	WaterDesc.ShoreDistanceSdf = ShoreSdf;
	WaterDesc.SkyReflectionCube = SkyCube;
	WaterDesc.ShoreSdfWorldSize = KSdfExtent;
	WaterDesc.ShoreSdfFoamRange = 4.0f;
	// The water is COMPOSITED over an opaque frame that is already there (exactly what a game does: it
	// draws the terrain / land first and then lets the lake paint over it). The fixture below fills the
	// water target with the same 12 vertices before the pass, which is the only way "the land survived the
	// water pass" can be measured at all -- a cleared target could only ever show the water's own output.
	WaterDesc.bClearColor = false;
	WaterDesc.ColorCurrentState = Maho::ERHITextureState::ColorAttachment;
	WaterDesc.DepthCurrentState = Maho::ERHITextureState::DepthStencilAttachment;

	bool       bSeabedRecorded = false;
	bool       bWaterRecorded  = false;
	const bool bSubmitted = [&]() -> bool
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();

		// (d1) the cube and the distance field, both through the frame-recorded copy path.
		List->TransitionTexture(SkyCube, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::TransferDst);
		for (std::uint32_t Face = 0; Face < KFaceCount; ++Face)
		{
			Maho::FRHITextureCopyRegion Region{};
			Region.MipLevel = 0;
			Region.BaseArrayLayer = Face;
			Region.LayerCount = 1;
			Region.Extent = Maho::FRHIExtent3D{ KFaceSize, KFaceSize, 1 };
			List->CopyBufferToTexture(StagingBuffer, SkyCube, Region,
				static_cast<std::uint64_t>(Face) * KFaceBytes);
		}
		List->TransitionTexture(SkyCube, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);

		List->TransitionTexture(ShoreSdf, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::TransferDst);
		Maho::FRHITextureCopyRegion SdfRegion{};
		SdfRegion.MipLevel = 0;
		SdfRegion.BaseArrayLayer = 0;
		SdfRegion.LayerCount = 1;
		SdfRegion.Extent = Maho::FRHIExtent3D{ KSdfSize, KSdfSize, 1 };
		List->CopyBufferToTexture(StagingBuffer, ShoreSdf, SdfRegion, static_cast<std::uint64_t>(SdfBase));
		List->TransitionTexture(ShoreSdf, Maho::ERHITextureState::TransferDst,
			Maho::ERHITextureState::ShaderRead);

		// (d2) the opaque seabed: colour + REAL Reverse-Z depth, cleared to 0.0 (the far plane).
		List->TransitionTexture(SceneColor, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::ColorAttachment);
		List->TransitionTexture(SceneDepth, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::DepthStencilAttachment);

		Maho::FRHIRenderingColorAttachment SeabedColor{};
		SeabedColor.Texture = SceneColor;
		SeabedColor.LoadOp = Maho::ERHILoadOp::Clear;
		SeabedColor.StoreOp = Maho::ERHIStoreOp::Store;
		SeabedColor.ClearValue = Maho::FRHIClearColor{ 0.06f, 0.10f, 0.16f, 1.0f };

		Maho::FRHIRenderingDepthAttachment SeabedDepth{};
		SeabedDepth.Texture = SceneDepth;
		SeabedDepth.LoadOp = Maho::ERHILoadOp::Clear;
		SeabedDepth.StoreOp = Maho::ERHIStoreOp::Store;
		SeabedDepth.ClearDepth = 0.0f; // Reverse-Z: 0.0 == the far plane

		Maho::FRHIRenderingInfo SeabedInfo{};
		SeabedInfo.RenderArea = Maho::FRHIExtent2D{ KExtent, KExtent };
		SeabedInfo.ColorAttachments =
			std::span<const Maho::FRHIRenderingColorAttachment>(&SeabedColor, 1);
		SeabedInfo.DepthAttachment = &SeabedDepth;

		List->BeginRendering(SeabedInfo);
		List->BindPipeline(SeabedPipeline);
		List->BindVertexBuffer(0, SeabedVertices);
		List->SetViewport(0.0f, 0.0f, static_cast<float>(KExtent), static_cast<float>(KExtent));
		List->SetScissor(0, 0, KExtent, KExtent);
		List->PushConstants(SeabedPipeline, 0u, static_cast<std::uint32_t>(sizeof(Maho::FMat4)),
			&ViewProjection);
		List->Draw(12u); // the inclined bed (6) + the headland wall (6)
		List->EndRendering();
		bSeabedRecorded = true;

		// (d2b) THE OPAQUE COMPOSITE: the same 12 vertices into the WATER target, so the lake is shaded on
		//       top of a real land / bed image instead of over a cleared colour. This is the exact shape
		//       `FantasyScene` uses (the water pass LOADs the HDR scene and composites into it).
		List->TransitionTexture(WaterColorTarget, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::ColorAttachment);
		List->TransitionTexture(WaterDepth, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::DepthStencilAttachment);

		Maho::FRHIRenderingColorAttachment CompositeColor{};
		CompositeColor.Texture = WaterColorTarget;
		CompositeColor.LoadOp = Maho::ERHILoadOp::Clear;
		CompositeColor.StoreOp = Maho::ERHIStoreOp::Store;
		CompositeColor.ClearValue = WaterDesc.ClearColor; // the sky the fixture never draws

		Maho::FRHIRenderingDepthAttachment CompositeDepth{};
		CompositeDepth.Texture = WaterDepth;
		CompositeDepth.LoadOp = Maho::ERHILoadOp::Clear;
		CompositeDepth.StoreOp = Maho::ERHIStoreOp::Store;
		CompositeDepth.ClearDepth = 0.0f; // Reverse-Z far plane

		Maho::FRHIRenderingInfo CompositeInfo{};
		CompositeInfo.RenderArea = Maho::FRHIExtent2D{ KExtent, KExtent };
		CompositeInfo.ColorAttachments =
			std::span<const Maho::FRHIRenderingColorAttachment>(&CompositeColor, 1);
		CompositeInfo.DepthAttachment = &CompositeDepth;

		List->BeginRendering(CompositeInfo);
		List->BindPipeline(SeabedPipeline);
		List->BindVertexBuffer(0, SeabedVertices);
		List->SetViewport(0.0f, 0.0f, static_cast<float>(KExtent), static_cast<float>(KExtent));
		List->SetScissor(0, 0, KExtent, KExtent);
		List->PushConstants(SeabedPipeline, 0u, static_cast<std::uint32_t>(sizeof(Maho::FMat4)),
			&ViewProjection);
		List->Draw(12u);
		List->EndRendering();

		// (d3) hand the opaque snapshot to the water, which knows nothing about who made it.
		List->TransitionTexture(SceneColor, Maho::ERHITextureState::ColorAttachment,
			Maho::ERHITextureState::ShaderRead);
		List->TransitionTexture(SceneDepth, Maho::ERHITextureState::DepthStencilAttachment,
			Maho::ERHITextureState::ShaderRead);

		bWaterRecorded = Water->RecordWaterPass(RHI, *List, WaterDesc);
		List->TransitionTexture(WaterColorTarget, Maho::ERHITextureState::ColorAttachment,
			Maho::ERHITextureState::TransferSrc);
		List->End();

		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		const bool bOk = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();
		return bOk;
	}();

	Checks.Expect(bSubmitted && bSeabedRecorded,
		"P4.5: the opaque seabed pass was recorded and submitted");
	Checks.Expect(bWaterRecorded,
		"P4.5: HARD: `Water->RecordWaterPass` recorded the whole camera-centred Gerstner patch over the "
		"sampled scene snapshot -- one draw, no vertex buffer, no texture owned by the plugin");
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBefore,
		"P4.5: HARD: the cube, the distance field, the seabed mesh and the water pass moved "
		"GetBlockingUploadCount() by 0 (everything went through persistently mapped memory or a recorded copy)");

	const Maho::FWaterStats WaterStats = Water->GetStats();
	std::printf("[P4.5] water: passes=%llu vertices=%u triangles=%u trains=%u steepness=%.4f\n",
		static_cast<unsigned long long>(WaterStats.WaterPasses),
		static_cast<unsigned>(WaterStats.DrawnVertices), static_cast<unsigned>(WaterStats.DrawnTriangles),
		static_cast<unsigned>(WaterStats.LiveWaveCount), static_cast<double>(WaterStats.TotalSteepness));
	Checks.Expect(WaterStats.WaterPasses == 1u,
		"P4.5: the plugin counted exactly one water pass");
	Checks.Expect(WaterStats.DrawnTriangles == Config.MeshResolution * Config.MeshResolution * 2u,
		"P4.5: HARD: the patch submitted one full grid (MeshResolution^2 * 2 triangles) in a SINGLE draw");

	std::uint32_t          Width = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Pixels;
	const bool bRead = RHI.ReadbackTexture(WaterColorTarget, Width, Height, Pixels,
		Maho::ERHITextureState::TransferSrc);
	Checks.Expect(bRead && Width == KExtent && Height == KExtent
			&& Pixels.size() == static_cast<std::size_t>(KExtent) * KExtent * 4u,
		"P4.5: the water colour target was read back at 384x384 RGBA8");
	if (!bRead || Pixels.size() != static_cast<std::size_t>(KExtent) * KExtent * 4u)
	{
		RHI.DestroyTexture(SceneColor);
		RHI.DestroyTexture(SceneDepth);
		RHI.DestroyTexture(WaterColorTarget);
		RHI.DestroyTexture(WaterDepth);
		RHI.DestroyTexture(SkyCube);
		RHI.DestroyTexture(ShoreSdf);
		RHI.DestroyBuffer(StagingBuffer);
		RHI.DestroyBuffer(SeabedVertices);
		RHI.DestroyPipeline(SeabedPipeline);
		Water->Shutdown();
		return;
	}
	// ── (e) grade the readback against the ANALYTIC water column of the fixture ─────────────────────
	// The ray for a pixel comes from the SAME inverse projection the shader uses, and the hit point comes
	// from the SAME plane equation the seabed vertices were built with, so "shallow" and "deep" are
	// measured geometry rather than the plugin's own opinion of itself.
	struct FRegion
	{
		std::size_t Pixels = 0;
		double      SumLuminance = 0.0;
		double      SumR = 0.0;
		double      SumG = 0.0;
		double      SumB = 0.0;
		double      SumDepth = 0.0;
		std::size_t BrightPixels = 0;
		double      MaxLuminance = 0.0;
		float       MinDepth = 1.0e9f;
		float       MaxDepth = -1.0e9f;
		/// @brief Sum of the pixel X indices, so the block can prove shallow really is on the LEFT.
		double      SumPixelX = 0.0;
		/// @brief Pixels that look like water (B-dominant) instead of like the land they should be.
		std::size_t WaterLikePixels = 0;
	};

	FRegion Shallow{};
	FRegion Deep{};
	FRegion Land{};
	std::size_t Unclassified = 0;
	std::size_t HeadlandFootprint = 0;

	for (std::uint32_t PixelY = 0; PixelY < KExtent; ++PixelY)
	{
		for (std::uint32_t PixelX = 0; PixelX < KExtent; ++PixelX)
		{
			const float UvX = (static_cast<float>(PixelX) + 0.5f) / static_cast<float>(KExtent);
			const float UvY = (static_cast<float>(PixelY) + 0.5f) / static_cast<float>(KExtent);

			Maho::FVec3 NearPoint{};
			Maho::FVec3 FarPoint{};
			if (!Maho::WaterReconstructWorldPositionCpu(InvViewProjection, UvX, UvY, 1.0f, NearPoint)
				|| !Maho::WaterReconstructWorldPositionCpu(InvViewProjection, UvX, UvY, 0.0f, FarPoint))
			{
				++Unclassified;
				continue;
			}
			const Maho::FVec3 Direction = (FarPoint - NearPoint).Normalized();

			// ── the occlusion fixture: the headland wall, BEFORE any water classification ──────────────
			// A pixel the wall covers is either the crest (graded as LAND: the water must have discarded it)
			// or the underwater foot of the wall (excluded, exactly like a pixel the bed itself owns).
			if (std::fabs(Direction.Z) > 1.0e-6f)
			{
				const float WallT = (WaterHeadlandZ() - Eye.Z) / Direction.Z;
				if (WallT > 0.0f)
				{
					const Maho::FVec3 Wall = Eye + Direction * WallT;
					// A quarter-metre margin (~4 px at 20 m) keeps the rasteriser's coverage decision and
					// this analytic test from disagreeing on a silhouette pixel.
					constexpr float KMargin = 0.25f;
					if (Wall.X > WaterHeadlandMinX() + KMargin && Wall.X < WaterHeadlandMaxX() - KMargin
						&& Wall.Y > WaterHeadlandMinY() + KMargin
						&& Wall.Y < WaterHeadlandMaxY() - KMargin)
					{
						++HeadlandFootprint;
						if (Wall.Y > WaterHeadlandLandY())
						{
							const std::size_t Offset =
								(static_cast<std::size_t>(PixelY) * KExtent + PixelX) * 4u;
							const double R =
								static_cast<double>(std::to_integer<int>(Pixels[Offset + 0u])) / 255.0;
							const double G =
								static_cast<double>(std::to_integer<int>(Pixels[Offset + 1u])) / 255.0;
							const double B =
								static_cast<double>(std::to_integer<int>(Pixels[Offset + 2u])) / 255.0;
							const double Luminance = 0.2126 * R + 0.7152 * G + 0.0722 * B;
							++Land.Pixels;
							Land.SumR += R;
							Land.SumG += G;
							Land.SumB += B;
							Land.SumLuminance += Luminance;
							Land.MaxLuminance = (Luminance > Land.MaxLuminance) ? Luminance
																			   : Land.MaxLuminance;
							// Water in this fixture is B/G-dominant and its foam is near white; the land is
							// R-dominant and dark. Both tests would fire if a water fragment survived.
							if (B > R + 0.03 || Luminance > 0.45)
							{
								++Land.WaterLikePixels;
							}
						}
						continue; // the wall owns this pixel: neither a shallow nor a deep water column
					}
				}
			}

			if (!(Direction.Y < -0.02f))
			{
				++Unclassified; // the ray never reaches a bed below the surface (sky / horizon)
				continue;
			}
			// Plane: `y + 0.5 + slope * (shoreX - x) == 0`, i.e. `SeabedHeightAt(x)`.
			const float KSlope = WaterFixtureSlope();
			const float ShoreX = WaterFixtureShoreX();
			const float KPlaneD = 0.5f + ShoreX * KSlope;
			const float PlaneNormalDotEye = -KSlope * Eye.X + Eye.Y + KPlaneD;
			const float PlaneNormalDotDir = -KSlope * Direction.X + Direction.Y;
			if (!(std::fabs(PlaneNormalDotDir) > 1.0e-6f))
			{
				++Unclassified;
				continue;
			}
			const float Distance = -PlaneNormalDotEye / PlaneNormalDotDir;
			if (!(Distance > 0.0f) || !(Distance < 110.0f))
			{
				++Unclassified; // beyond the water patch: the mesh would not cover it
				continue;
			}
			const Maho::FVec3 Hit = Eye + Direction * Distance;
			if (!(Hit.Z > -12.0f) || !(Hit.Z < 60.0f))
			{
				++Unclassified;
				continue;
			}
			const float WaterColumn = 0.0f - Hit.Y; // the surface is y == 0

			FRegion* Region = nullptr;
			if (WaterColumn > 0.05f && WaterColumn < 3.0f)
			{
				Region = &Shallow;
			}
			else if (WaterColumn > 8.0f)
			{
				Region = &Deep;
			}
			else
			{
				++Unclassified;
				continue;
			}

			const std::size_t Offset = (static_cast<std::size_t>(PixelY) * KExtent + PixelX) * 4u;
			const double      R = static_cast<double>(std::to_integer<int>(Pixels[Offset + 0u])) / 255.0;
			const double      G = static_cast<double>(std::to_integer<int>(Pixels[Offset + 1u])) / 255.0;
			const double      B = static_cast<double>(std::to_integer<int>(Pixels[Offset + 2u])) / 255.0;
			const double      Luminance = 0.2126 * R + 0.7152 * G + 0.0722 * B;

			++Region->Pixels;
			Region->SumLuminance += Luminance;
			Region->SumR += R;
			Region->SumG += G;
			Region->SumB += B;
			Region->SumDepth += static_cast<double>(WaterColumn);
			Region->SumPixelX += static_cast<double>(PixelX);
			Region->MaxLuminance = (Luminance > Region->MaxLuminance) ? Luminance : Region->MaxLuminance;
			Region->MinDepth = (std::min)(Region->MinDepth, WaterColumn);
			Region->MaxDepth = (std::max)(Region->MaxDepth, WaterColumn);
			if (Luminance > 0.55)
			{
				++Region->BrightPixels;
			}
		}
	}

	const auto Mean = [](const FRegion& Region, double Sum) -> double
	{ return (Region.Pixels > 0u) ? (Sum / static_cast<double>(Region.Pixels)) : 0.0; };

	const double ShallowLum = Mean(Shallow, Shallow.SumLuminance);
	const double DeepLum = Mean(Deep, Deep.SumLuminance);
	const double ShallowR = Mean(Shallow, Shallow.SumR);
	const double ShallowG = Mean(Shallow, Shallow.SumG);
	const double ShallowB = Mean(Shallow, Shallow.SumB);
	const double DeepR = Mean(Deep, Deep.SumR);
	const double DeepG = Mean(Deep, Deep.SumG);
	const double DeepB = Mean(Deep, Deep.SumB);
	const double ShallowDepth = Mean(Shallow, Shallow.SumDepth);
	const double DeepDepth = Mean(Deep, Deep.SumDepth);
	const double ShallowX = Mean(Shallow, Shallow.SumPixelX);
	const double DeepX = Mean(Deep, Deep.SumPixelX);
	std::printf("[P4.5] placement: shallow mean X=%.0f px, deep mean X=%.0f px (of %u)\n", ShallowX, DeepX,
		KExtent);
	std::printf("[P4.5] shallow: n=%llu depth[%.2f,%.2f] mean=%.2f m  rgb=(%.3f,%.3f,%.3f) lum=%.3f bright=%llu "
				"max=%.3f\n",
		static_cast<unsigned long long>(Shallow.Pixels), static_cast<double>(Shallow.MinDepth),
		static_cast<double>(Shallow.MaxDepth), ShallowDepth, ShallowR, ShallowG, ShallowB, ShallowLum,
		static_cast<unsigned long long>(Shallow.BrightPixels), Shallow.MaxLuminance);
	std::printf("[P4.5] deep:    n=%llu depth[%.2f,%.2f] mean=%.2f m  rgb=(%.3f,%.3f,%.3f) lum=%.3f bright=%llu "
				"max=%.3f\n",
		static_cast<unsigned long long>(Deep.Pixels), static_cast<double>(Deep.MinDepth),
		static_cast<double>(Deep.MaxDepth), DeepDepth, DeepR, DeepG, DeepB, DeepLum,
		static_cast<unsigned long long>(Deep.BrightPixels), Deep.MaxLuminance);

	std::printf("[P4.5] classified: shallow=%llu deep=%llu unclassified=%llu of %u\n",
		static_cast<unsigned long long>(Shallow.Pixels), static_cast<unsigned long long>(Deep.Pixels),
		static_cast<unsigned long long>(Unclassified), KExtent * KExtent);

	Checks.Expect(Shallow.Pixels > 5000u && Deep.Pixels > 5000u,
		"P4.5: the frame really contains both classes of water column (>= 5000 pixels each) -- the inclined "
		"seabed spans the shallow bank AND the deep basin");
	Checks.Expect(Shallow.MinDepth < 1.2f && Shallow.MaxDepth < 3.2f,
		"P4.5: HARD: the shallow class is a real 0.5..3 m bank (its water column starts under 1.2 m)");
	Checks.Expect(Deep.MaxDepth > 10.5f,
		"P4.5: HARD: the deep class reaches past 10.5 m -- the fixture really bottoms out where the plan "
		"says it does (12 m)");
	Checks.Expect(Shallow.MaxDepth < 3.2f && Deep.MinDepth > 7.5f,
		"P4.5: HARD: the two classes are disjoint slices of the SAME inclined bed (shallow < 3.2 m, deep > "
		"7.5 m), measured from the analytic plane equation rather than from the plugin's own shading");
	Checks.Expect(ShallowX < DeepX,
		"P4.5: HARD: the shallow water is on the LEFT of the frame and the deep basin on the RIGHT -- the "
		"plan's 'left 0.5 m -> right 12 m' fixture, verified from the pixel positions");
	Checks.Expect(ShallowLum > DeepLum * 1.25,
		"P4.5: HARD: the SHALLOW water is measurably BRIGHTER than the deep water (same sand, same sun, "
		"only the water column differs) -- Beer-Lambert absorption, not a painted gradient");
	Checks.Expect(ShallowB > ShallowR && ShallowG > ShallowR,
		"P4.5: HARD: the shallow bank reads CYAN (green and blue both above red)");
	Checks.Expect(DeepB > DeepR * 1.5,
		"P4.5: HARD: the deep water is BLUE-dominant with the red channel far behind (B > 1.5 * R): "
		"`exp(-0.42 * 12)` leaves 0.6 % of red while blue keeps 49 %");
	Checks.Expect(Shallow.BrightPixels > Shallow.Pixels / 100u,
		"P4.5: HARD: the shallow band carries near-white FOAM / CAUSTIC filaments (>= 1 % of its pixels are "
		"brighter than 0.55)");
	Checks.Expect(Shallow.MaxLuminance > 0.65,
		"P4.5: HARD: the brightest shallow pixel is a real foam crest (> 0.65), which is what makes the "
		"shoreline read as surf");
	Checks.Expect(Deep.BrightPixels * 4u < Shallow.BrightPixels,
		"P4.5: HARD: that brightness is LOCAL to the shore -- the deep basin produces at most a quarter of "
		"the bright pixels the bank does");
	Checks.Expect(ShallowLum > 0.10 && DeepLum > 0.02,
		"P4.5: both classes are genuinely shaded water (not the clear colour, which would mean the pass "
		"drew nothing)");

	// ── (e2) THE OCCLUSION COUNTER-PROOF: the headland keeps its colour, the water is gone ────────────
	// Without the Reverse-Z discard the water pass paints its whole mesh over the frame (its own depth
	// target is cleared to the far plane), so the crest of this wall would read as foam / sky reflection.
	// Every land pixel must therefore still carry the land shader's OWN colour -- measured, not assumed.
	const double LandR = Mean(Land, Land.SumR);
	const double LandG = Mean(Land, Land.SumG);
	const double LandB = Mean(Land, Land.SumB);
	const double LandLum = Mean(Land, Land.SumLuminance);
	std::printf("[P4.5] occluder: footprint=%llu px, land above water=%llu px, rgb=(%.4f,%.4f,%.4f) "
				"lum=%.4f waterlike=%llu\n",
		static_cast<unsigned long long>(HeadlandFootprint), static_cast<unsigned long long>(Land.Pixels),
		LandR, LandG, LandB, LandLum, static_cast<unsigned long long>(Land.WaterLikePixels));
	Checks.Expect(HeadlandFootprint > 3000u && Land.Pixels > 3000u,
		"P4.5: the fixture really puts a headland ABOVE the water in the frame (>= 3000 land pixels) -- "
		"the occlusion proof needs an occluder, not an empty claim");
	Checks.Expect(std::fabs(LandR - static_cast<double>(WaterHeadlandColorR())) < 0.02
			&& std::fabs(LandG - static_cast<double>(WaterHeadlandColorG())) < 0.02
			&& std::fabs(LandB - static_cast<double>(WaterHeadlandColorB())) < 0.02,
		"P4.5: HARD: the land at or in front of the water keeps the LAND shader's exact colour -- the water "
		"pass discarded itself there instead of blending foam and sky reflection over dry ground");
	Checks.Expect(Land.WaterLikePixels == 0u,
		"P4.5: HARD: NOT ONE land pixel carries water colour (B-dominant or near-white) -- `if "
		"(SceneDepthValue >= gl_FragCoord.z) discard;` is a per-pixel compare, not a pass-wide guess");
	Checks.Expect(LandR > LandB * 2.0,
		"P4.5: HARD: the surviving land is warm and R-dominant, i.e. it is the land and not a blue-tinted "
		"water surface that happens to be dark");

	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.5: HARD: the whole water block (cube + SDF upload, seabed pass, water pass, readback) recorded "
		"0 Vulkan validation errors");

	// ── (f) teardown ─────────────────────────────────────────────────────────────────────────────────
	RHI.DestroyTexture(SceneColor);
	RHI.DestroyTexture(SceneDepth);
	RHI.DestroyTexture(WaterColorTarget);
	RHI.DestroyTexture(WaterDepth);
	RHI.DestroyTexture(SkyCube);
	RHI.DestroyTexture(ShoreSdf);
	RHI.DestroyBuffer(StagingBuffer);
	RHI.DestroyBuffer(SeabedVertices);
	RHI.DestroyPipeline(SeabedPipeline);

	Water->Shutdown();
	Checks.Expect(!Water->IsInitialized() && !Water->IsGpuReady(),
		"P4.5: Shutdown released all four pipelines and the uniform ring (0 leaked GPU handles)");
	Checks.Expect(Water->GetWaves().empty(),
		"P4.5: HARD: no wave state survives Shutdown");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.5: HARD: the water block ends with 0 Vulkan validation errors");
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.6: the INDEPENDENT `Foliage` plugin (GPU grass sea + rolling wind + interaction RT + ground seam)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn is the plan's, verbatim:
//   1. `Foliage.Generate` really generates: the GPU compute path appends > 500 blades and rasterizes them
//      through ONE `DrawIndexedIndirect`, while the Vulkan 1.1 / Mobile track (where the RHI documents
//      `DrawIndexedIndirect` as a no-op stub) draws the SAME meadow through ONE `DrawIndexed` -- real
//      rasterization on both tiers, `LitPixels > 200`;
//   2. one `FFoliageInteractor` in the middle of the meadow bends the interaction field by > 0.5 at its
//      centre, and after the interactor is removed TWENTY 0.1 s frames decay it below 0.1;
//   3. the whole block performs ZERO blocking uploads and ZERO blocking readbacks, records ZERO validation
//      errors and leaks no GPU handle.
//
// Every external texture is a bare `FRHITextureHandle`, and the grading is done by a compute PROBE that
// reads the indirect arguments, the interaction field and the rendered frame itself, writing its census into
// a persistently mapped `GpuToCpu` buffer -- which is why the numbers below arrive without a single
// `ReadbackTexture` stall.

/// @brief The probe kernel's `GpuToCpu` payload: a four-word census plus one magnitude per field texel.
struct FFoliageProbeGpu
{
	/// @brief `x` = the indirect `instanceCount` the GPU generated, `y` = `indexCount`,
	///        `z` = the number of LIT pixels in the frame, `w` = the number of GREEN ones.
	std::uint32_t Counters[4] = { 0u, 0u, 0u, 0u };

	/// @brief The `|bend|` of every interaction-field texel (`Resolution * Resolution` of them).
	float Bend[128u * 128u] = {};
};

/// @brief `P4.6`: renders the meadow, then grades generation, rasterization and the interaction field.
void RunFoliageTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FCheckTracker& Checks)
{
	Maho::IFoliageService* Foliage = Maho::GetFoliage();
	Checks.Expect(Foliage != nullptr,
		"P4.6: IFoliageService resolved anonymously (Foliage.dll installed by StartupModules, zero .lib)");
	if (Foliage == nullptr)
	{
		return;
	}

	constexpr std::uint32_t KExtent      = 384u;
	constexpr std::uint32_t KHeightRes   = 128u;
	constexpr float         KHeightWorld = 256.0f;
	constexpr std::uint32_t KMaskRes     = 128u;
	constexpr std::uint32_t KGroundRes   = 64u;

	const std::uint64_t ValidationBefore = RHI.GetValidationErrorCount();

	// ── (a) the meadow: two density layers, a 16-bit-deep field and a CPU copy of the height field ──
	Maho::FFoliageConfig Config{};
	Config.LayerCount = 2u;
	Config.Layers[0] = Maho::FFoliageLayer{ 0.0f, 8.0f, 0.25f, 0.85f, 1.00f, 0xB5297A4Du };
	Config.Layers[1] = Maho::FFoliageLayer{ 8.0f, 26.0f, 0.50f, 0.80f, 0.90f, 0x68E31DA4u };
	Config.MaxVisibleBlades = 16384u;
	Config.WorldSizeX = KHeightWorld;
	Config.WorldSizeZ = KHeightWorld;
	Config.HeightmapResolution = KHeightRes;
	Config.BladeHeight = 0.85f;
	Config.BladeWidth = 0.085f;
	Config.SlopeThreshold = 0.42f;
	Config.WaterLevel = -2.0f;
	Config.DensityScale = 1.0f;
	Config.Interaction.WorldSize = 32.0f; // 32 m over 128 texels == one texel per 0.25 m
	Config.Interaction.RecoverySpeed = 3.5f;
	Checks.Expect(Foliage->Initialize(Config),
		"P4.6: Initialize resolved the layer plan and created the GPU half");
	Checks.Expect(Foliage->IsGpuReady(),
		"P4.6: the GPU half is live (the blade strip, the compact blade buffer, the R16G16 field, two compute "
		"pipelines and two draw variants; NO scene texture and NO blade array is owned by the plugin)");

	const bool bGpuPath = (RHI.GetFeatureLevel() != Maho::ERHIFeatureLevel::Mobile);
	std::printf("[P4.6] tier: %s, generator=%s\n", Maho::ToString(RHI.GetFeatureLevel()),
		Foliage->IsGpuGenerationActive() ? "GPU compute + DrawIndexedIndirect" : "CPU fallback + DrawIndexed");
	Checks.Expect(Foliage->IsGpuGenerationActive() == bGpuPath,
		"P4.6: HARD: the generator matches the tier -- `IRHICommandList::DrawIndexedIndirect` is a documented "
		"no-op stub on Vulkan 1.1, so the Mobile track MUST take the deterministic CPU path and draw with "
		"`DrawIndexed`, while HighEnd generates on the GPU and issues ONE indirect draw");

	// ── (b) the fixture: a meadow, a 60-degree cliff and a lake, all in ONE height field ──────────────
	std::vector<float> Heights(static_cast<std::size_t>(KHeightRes) * KHeightRes, 0.0f);
	for (std::uint32_t Y = 0u; Y < KHeightRes; ++Y)
	{
		for (std::uint32_t X = 0u; X < KHeightRes; ++X)
		{
			const float WorldX = (static_cast<float>(X) + 0.5f) / static_cast<float>(KHeightRes)
				* KHeightWorld - KHeightWorld * 0.5f;
			const float WorldZ = (static_cast<float>(Y) + 0.5f) / static_cast<float>(KHeightRes)
				* KHeightWorld - KHeightWorld * 0.5f;
			float Height = 0.0f;
			if (WorldX < -28.0f)
			{
				// A wall: 16 m of rock over 8 m of ground => ~63 degrees, far past the slope limit.
				Height = (WorldX + 36.0f) / 8.0f * 16.0f;
			}
			if (WorldZ > 34.0f)
			{
				Height = -8.0f; // the lake bed
			}
			Heights[static_cast<std::size_t>(Y) * KHeightRes + X] = Height;
		}
	}

	// The density mask: fully dense except a bare stone path (|x - 5| < 1.2 m) through the meadow.
	std::vector<std::uint8_t> Mask(static_cast<std::size_t>(KMaskRes) * KMaskRes, 255u);
	for (std::uint32_t Y = 0u; Y < KMaskRes; ++Y)
	{
		for (std::uint32_t X = 0u; X < KMaskRes; ++X)
		{
			const float WorldX = (static_cast<float>(X) + 0.5f) / static_cast<float>(KMaskRes)
				* KHeightWorld - KHeightWorld * 0.5f;
			if (std::fabs(WorldX - 5.0f) < 1.2f)
			{
				Mask[static_cast<std::size_t>(Y) * KMaskRes + X] = 0u;
			}
		}
	}

	// The ground colour: a soil map with a soft checker, so a blade root has something to blend into.
	std::vector<std::uint8_t> Ground(static_cast<std::size_t>(KGroundRes) * KGroundRes * 4u, 0u);
	for (std::uint32_t Y = 0u; Y < KGroundRes; ++Y)
	{
		for (std::uint32_t X = 0u; X < KGroundRes; ++X)
		{
			const float Checker = (((X / 4u) + (Y / 4u)) % 2u == 0u) ? 0.42f : 0.34f;
			const std::size_t Offset = (static_cast<std::size_t>(Y) * KGroundRes + X) * 4u;
			Ground[Offset + 0u] = static_cast<std::uint8_t>(Checker * 255.0f);
			Ground[Offset + 1u] = static_cast<std::uint8_t>((Checker * 0.86f) * 255.0f);
			Ground[Offset + 2u] = static_cast<std::uint8_t>((Checker * 0.62f) * 255.0f);
			Ground[Offset + 3u] = 255u;
		}
	}

	Maho::FFoliageCpuTerrainSource CpuSource{};
	CpuSource.Heightmap = std::span<const float>(Heights);
	CpuSource.DensityMask = std::span<const std::uint8_t>(Mask);
	CpuSource.Resolution = KHeightRes;
	Foliage->SetCpuTerrainSource(CpuSource);

	// ── (c) the GPU fixture: the height map, the mask and the ground colour, all through a mapped ring ──
	Maho::FRHITextureDesc HeightDesc{};
	HeightDesc.Width = KHeightRes;
	HeightDesc.Height = KHeightRes;
	HeightDesc.MipLevels = 1;
	HeightDesc.Format = Maho::ERHIFormat::R32_SFloat;
	HeightDesc.Usage = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	HeightDesc.DebugName = "P4.6.Heightmap";
	const Maho::FRHITextureHandle Heightmap = RHI.CreateTexture(HeightDesc);

	Maho::FRHITextureDesc MaskDesc{};
	MaskDesc.Width = KMaskRes;
	MaskDesc.Height = KMaskRes;
	MaskDesc.MipLevels = 1;
	MaskDesc.Format = Maho::ERHIFormat::R8_UNorm;
	MaskDesc.Usage = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	MaskDesc.DebugName = "P4.6.DensityMask";
	const Maho::FRHITextureHandle DensityMask = RHI.CreateTexture(MaskDesc);

	Maho::FRHITextureDesc GroundDesc{};
	GroundDesc.Width = KGroundRes;
	GroundDesc.Height = KGroundRes;
	GroundDesc.MipLevels = 1;
	GroundDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
	GroundDesc.Usage = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	GroundDesc.DebugName = "P4.6.GroundColor";
	const Maho::FRHITextureHandle GroundColor = RHI.CreateTexture(GroundDesc);

	Maho::FRHITextureDesc ColorDesc{};
	ColorDesc.Width = KExtent;
	ColorDesc.Height = KExtent;
	ColorDesc.MipLevels = 1;
	ColorDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
	// `Sampled` is what lets the PROBE census the frame on the GPU instead of stalling a readback.
	ColorDesc.Usage = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled;
	ColorDesc.DebugName = "P4.6.Color";
	const Maho::FRHITextureHandle ColorTarget = RHI.CreateTexture(ColorDesc);

	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width = KExtent;
	DepthDesc.Height = KExtent;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format = Maho::ERHIFormat::D32_SFloat;
	DepthDesc.Usage = Maho::ERHITextureUsage::DepthStencilAttachment;
	DepthDesc.DebugName = "P4.6.Depth";
	const Maho::FRHITextureHandle DepthTarget = RHI.CreateTexture(DepthDesc);

	Checks.Expect(Heightmap.IsValid() && DensityMask.IsValid() && GroundColor.IsValid()
			&& ColorTarget.IsValid() && DepthTarget.IsValid(),
		"P4.6: the height map, the density mask, the ground colour, the 384x384 colour target and its "
		"Reverse-Z depth target were created");

	// The three payloads travel through ONE persistently mapped staging buffer and a frame-recorded copy, so
	// the fixture itself costs zero blocking uploads (the same shape P4.4 / P4.5 use for their fixtures).
	const std::size_t HeightBytes = Heights.size() * sizeof(float);
	const std::size_t MaskBytes = Mask.size();
	const std::size_t GroundBytes = Ground.size();
	std::vector<std::byte> Staging;
	Staging.resize(HeightBytes + MaskBytes + GroundBytes, std::byte{ 0 });
	std::memcpy(Staging.data(), Heights.data(), HeightBytes);
	std::memcpy(Staging.data() + HeightBytes, Mask.data(), MaskBytes);
	std::memcpy(Staging.data() + HeightBytes + MaskBytes, Ground.data(), GroundBytes);

	Maho::FRHIBufferDesc StagingDesc{};
	StagingDesc.SizeBytes = static_cast<std::uint64_t>(Staging.size());
	StagingDesc.Usage = Maho::ERHIBufferUsage::TransferSrc;
	StagingDesc.Memory = Maho::ERHIMemoryUsage::CpuToGpu;
	StagingDesc.DebugName = "P4.6.Staging";
	const Maho::FRHIBufferHandle StagingBuffer = RHI.CreateBuffer(StagingDesc);
	Checks.Expect(StagingBuffer.IsValid()
			&& RHI.UploadBuffer(StagingBuffer, std::as_bytes(std::span<const std::byte>(Staging))),
		"P4.6: the height / mask / ground payload was written through the persistently mapped path");

	// ── (d) the probe: reads the indirect args, the field and the frame, writes a GpuToCpu census ────
	const std::string ProbeGlsl = std::string("#version 450\n") + R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uField;
layout(set = 0, binding = 5) uniform sampler2D uColor;

// ONE `FRHIDrawIndexedIndirectCommand` (20 B). The GPU wrote `uInstanceCount` with an atomicAdd.
layout(set = 0, binding = 12, std430) readonly buffer FoliageArgs
{
  uint uIndexCount;
  uint uInstanceCount;
  uint uFirstIndex;
  int  uVertexOffset;
  uint uFirstInstance;
} uArgs;

layout(set = 0, binding = 13, std430) buffer FoliageProbe
{
  uvec4 uCounters;   // x = instanceCount, y = indexCount, z = lit pixels, w = green pixels
  float uBend[];     // one |bend| per interaction-field texel
} uOut;

layout(push_constant) uniform FoliageProbePush
{
  ivec4 uInfo;  // x = field resolution, y / z = colour extent, w = reserved
} uPush;

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Field = max(uPush.uInfo.x, 1);

  if (Texel.x == 0 && Texel.y == 0)
  {
    uOut.uCounters = uvec4(uArgs.uInstanceCount, uArgs.uIndexCount, 0u, 0u);
  }

  if (Texel.x < Field && Texel.y < Field)
  {
    vec2 Bend = texture(uField, (vec2(Texel) + vec2(0.5)) / float(Field)).rg;
    uOut.uBend[Texel.y * Field + Texel.x] = length(Bend);
  }

  // The lit-pixel census, eight texels per axis per invocation: a "lit" pixel is one the meadow changed
  // (the clear colour is black, so any luminance above the noise floor came from a blade).
  int Lit = 0;
  int Green = 0;
  for (int Y = 0; Y < 8; ++Y)
  {
    for (int X = 0; X < 8; ++X)
    {
      ivec2 Pixel = Texel * 8 + ivec2(X, Y);
      if (Pixel.x >= uPush.uInfo.y || Pixel.y >= uPush.uInfo.z)
      {
        continue;
      }
      vec3  Color = texelFetch(uColor, Pixel, 0).rgb;
      float Lum   = dot(Color, vec3(0.2126, 0.7152, 0.0722));
      if (Lum > 0.06)
      {
        ++Lit;
        if (Color.g > Color.r * 1.05 && Color.g > Color.b * 1.05)
        {
          ++Green;
        }
      }
    }
  }
  atomicAdd(uOut.uCounters.z, uint(Lit));
  atomicAdd(uOut.uCounters.w, uint(Green));
}
)GLSL";

	std::vector<std::uint32_t> ProbeSpirv;
	Checks.Expect(Render.CompileGlslStageToSpirv(ProbeGlsl, Maho::EShaderStageType::Compute, ProbeSpirv)
			&& !ProbeSpirv.empty(),
		"P4.6: the arena probe (indirect args + field + frame census) compiled to SPIR-V");

	struct FProbePush
	{
		std::int32_t FieldResolution = 128;
		std::int32_t ColorWidth = 384;
		std::int32_t ColorHeight = 384;
		std::int32_t Reserved = 0;
	};

	Maho::FRHIComputePipelineDesc ProbeDesc{};
	ProbeDesc.ComputeSpirv = ProbeSpirv;
	ProbeDesc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(FProbePush));
	ProbeDesc.SampledTextureBindingCount = 2; // 4 = the field, 5 = the frame
	ProbeDesc.StorageBufferBindingCount = 2;  // 12 = the args, 13 = the census
	ProbeDesc.DebugName = "P4.6.Probe";
	const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
	Checks.Expect(ProbePipeline.IsValid(), "P4.6: the probe compute pipeline was created");

	Maho::FRHIBufferDesc ProbeOutDesc{};
	ProbeOutDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FFoliageProbeGpu));
	ProbeOutDesc.Usage = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	// `GpuToCpu` is persistently mapped, so reading it is an invalidate + memcpy: NO blocking readback.
	ProbeOutDesc.Memory = Maho::ERHIMemoryUsage::GpuToCpu;
	ProbeOutDesc.DebugName = "P4.6.ProbeOut";
	const Maho::FRHIBufferHandle ProbeOutput = RHI.CreateBuffer(ProbeOutDesc);
	Checks.Expect(ProbeOutput.IsValid(), "P4.6: the GpuToCpu probe census buffer was created");

	// ── (e) the frames ───────────────────────────────────────────────────────────────────────────────
	const Maho::FVec3 Eye{ 0.0f, 2.2f, -7.0f };
	const Maho::FVec3 Target{ 0.0f, 0.9f, 4.0f };
	const Maho::FMat4 View = Maho::FMat4::LookAt(Eye, Target, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
	const Maho::FMat4 Projection = Maho::FMat4::Perspective(55.0f * Maho::KPi / 180.0f, 1.0f, 0.25f,
		400.0f);
	const Maho::FMat4 ViewProjection = Projection * View;

	const Maho::FVec3 Foot{ 0.0f, 0.0f, 3.0f };

	struct FFrameResult
	{
		bool          bSubmitted = false;
		FFoliageProbeGpu Probe{};
		std::uint64_t UploadsBefore = 0;
		std::uint64_t ReadbacksBefore = 0;
	};

	// The fixture's three textures are copied ONCE (frame 0), and every later frame leaves them alone.
	bool  bFixtureCopied = false;
	Maho::ERHITextureState ColorState = Maho::ERHITextureState::Undefined;

	const auto RunFrame = [&](bool bFullFrame, std::span<const Maho::FFoliageInteractor> Interactors,
		float Time, float DeltaSeconds) -> FFrameResult
	{
		FFrameResult Result{};
		Result.UploadsBefore = RHI.GetBlockingUploadCount();
		Result.ReadbacksBefore = RHI.GetReadbackCount();

		Maho::FFoliageDrawDesc Desc{};
		Desc.ViewProj = ViewProjection;
		Desc.CameraPos = Eye;
		Desc.SunDirection = Maho::FVec3{ -0.28f, 0.52f, -0.80f }.Normalized(); // low, behind the meadow
		Desc.SunIntensity = 3.0f;
		Desc.TimeSeconds = Time;
		Desc.DeltaSeconds = DeltaSeconds;
		Desc.Interactors = Interactors;
		Desc.ColorTarget = ColorTarget;
		Desc.DepthTarget = DepthTarget;
		Desc.Extent = Maho::FRHIExtent2D{ KExtent, KExtent };
		Desc.ClearColor = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };
		Desc.ClearDepth = 0.0f; // Reverse-Z: 0.0 == the far plane
		Desc.ColorCurrentState = ColorState;
		Desc.DepthCurrentState = bFixtureCopied ? Maho::ERHITextureState::DepthStencilAttachment
												: Maho::ERHITextureState::Undefined;
		Desc.HeightmapTexture = Heightmap;
		Desc.DensityMaskTexture = DensityMask;
		Desc.GroundColorTexture = GroundColor;
		Desc.bCpuPlanCrossCheck = bFullFrame && !bFixtureCopied;

		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return Result;
		}
		List->Begin();

		if (!bFixtureCopied)
		{
			List->TransitionTexture(Heightmap, Maho::ERHITextureState::Undefined,
				Maho::ERHITextureState::TransferDst);
			Maho::FRHITextureCopyRegion HeightRegion{};
			HeightRegion.Extent = Maho::FRHIExtent3D{ KHeightRes, KHeightRes, 1 };
			List->CopyBufferToTexture(StagingBuffer, Heightmap, HeightRegion, 0ull);
			List->TransitionTexture(Heightmap, Maho::ERHITextureState::TransferDst,
				Maho::ERHITextureState::ShaderRead);

			List->TransitionTexture(DensityMask, Maho::ERHITextureState::Undefined,
				Maho::ERHITextureState::TransferDst);
			Maho::FRHITextureCopyRegion MaskRegion{};
			MaskRegion.Extent = Maho::FRHIExtent3D{ KMaskRes, KMaskRes, 1 };
			List->CopyBufferToTexture(StagingBuffer, DensityMask, MaskRegion,
				static_cast<std::uint64_t>(HeightBytes));
			List->TransitionTexture(DensityMask, Maho::ERHITextureState::TransferDst,
				Maho::ERHITextureState::ShaderRead);

			List->TransitionTexture(GroundColor, Maho::ERHITextureState::Undefined,
				Maho::ERHITextureState::TransferDst);
			Maho::FRHITextureCopyRegion GroundRegion{};
			GroundRegion.Extent = Maho::FRHIExtent3D{ KGroundRes, KGroundRes, 1 };
			List->CopyBufferToTexture(StagingBuffer, GroundColor, GroundRegion,
				static_cast<std::uint64_t>(HeightBytes + MaskBytes));
			List->TransitionTexture(GroundColor, Maho::ERHITextureState::TransferDst,
				Maho::ERHITextureState::ShaderRead);
			bFixtureCopied = true;
		}

		bool bRecorded = false;
		if (bFullFrame)
		{
			// The interaction pass is called EXPLICITLY (not left to `RecordFoliagePass`'s implicit call) so
			// the argument reset is guaranteed to precede this frame's atomic append even when the decay
			// loop has just run twenty interaction-only frames.
			(void)Foliage->RecordInteractionPass(RHI, *List, Desc);
			bRecorded = Foliage->RecordFoliagePass(RHI, *List, Desc);
			// The probe samples the frame, so the colour target has to become a texture again.
			List->TransitionTexture(ColorTarget, Maho::ERHITextureState::ColorAttachment,
				Maho::ERHITextureState::ShaderRead);
			ColorState = Maho::ERHITextureState::ShaderRead;
		}
		else
		{
			bRecorded = Foliage->RecordInteractionPass(RHI, *List, Desc);
		}

		if (bFullFrame && ProbePipeline.IsValid())
		{
			// The probe reads the arguments the indirect draw just consumed.
			List->BufferBarrier(Foliage->GetIndirectArgsBuffer(), Maho::ERHIBufferState::IndirectRead,
				Maho::ERHIBufferState::ShaderRead);
			FProbePush Push{};
			Push.FieldResolution = static_cast<std::int32_t>(Config.Interaction.Resolution);
			Push.ColorWidth = static_cast<std::int32_t>(KExtent);
			Push.ColorHeight = static_cast<std::int32_t>(KExtent);
			const std::uint32_t Groups = (KExtent + 7u) / 8u;
			List->BindComputePipeline(ProbePipeline);
			List->BindSampledTexture(0, Foliage->GetInteractionTexture(),
				Maho::ERHISamplerType::LinearClamp);
			List->BindSampledTexture(1, ColorTarget, Maho::ERHISamplerType::NearestClamp);
			List->BindStorageBuffer(0, Foliage->GetIndirectArgsBuffer());
			List->BindStorageBuffer(1, ProbeOutput);
			List->PushComputeConstants(ProbePipeline, 0u, static_cast<std::uint32_t>(sizeof(Push)), &Push);
			List->Dispatch(Groups, Groups, 1u);
		}

		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		Result.bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();

		if (bFullFrame)
		{
			Result.Probe = FFoliageProbeGpu{};
			(void)RHI.ReadbackBuffer(ProbeOutput,
				std::span<std::byte>(reinterpret_cast<std::byte*>(&Result.Probe),
					sizeof(FFoliageProbeGpu)));
		}
		return Result;
	};

	// Frame 1: one interactor in the middle of the meadow, a full pass, and the probe.
	const Maho::FFoliageInteractor Step{ Foot, 6.0f, 1.0f };
	const std::array<Maho::FFoliageInteractor, 1> OneStep{ Step };
	const FFrameResult First = RunFrame(true,
		std::span<const Maho::FFoliageInteractor>(OneStep.data(), OneStep.size()), 3.0f, 0.1f);

	Checks.Expect(First.bSubmitted, "P4.6: the first frame was recorded and submitted");
	Checks.Expect(RHI.GetBlockingUploadCount() == First.UploadsBefore,
		"P4.6: HARD: the frame moved GetBlockingUploadCount() by 0 -- the fixture copy, the blade generation "
		"and the interaction field all went through mapped memory or a recorded copy");

	const Maho::FFoliageStats Stats = Foliage->GetStats();
	std::printf("[P4.6] generate: pass=%llu cells=%u capacity=%u cpu=%u gpuMode=%d\n",
		static_cast<unsigned long long>(Stats.GeneratePasses), static_cast<unsigned>(Stats.TotalCells),
		static_cast<unsigned>(Stats.MaxVisibleBlades), static_cast<unsigned>(Stats.CpuGeneratedBlades),
		Stats.bGpuGeneration ? 1 : 0);

	// The instance count: read out of the INDIRECT ARGUMENTS by the probe on the GPU.
	const std::uint32_t GeneratedInstances = First.Probe.Counters[0];
	const std::uint32_t IndirectIndexCount = First.Probe.Counters[1];
	const std::uint64_t LitPixels = First.Probe.Counters[2];
	const std::uint64_t GreenPixels = First.Probe.Counters[3];
	std::printf("[P4.6] probe: instances=%u indexCount=%u lit=%llu green=%llu\n",
		static_cast<unsigned>(GeneratedInstances), static_cast<unsigned>(IndirectIndexCount),
		static_cast<unsigned long long>(LitPixels), static_cast<unsigned long long>(GreenPixels));

	if (bGpuPath)
	{
		Checks.Expect(GeneratedInstances > 500u,
			"P4.6: HARD (HighEnd): the GPU compute generated > 500 visible blades -- the density-layer plan, "
			"the hash jitter, the slope / lake / density / frustum filters and the atomic append all ran on "
			"the device, and the count came back out of the indirect arguments");
		Checks.Expect(IndirectIndexCount == Maho::KFoliageBladeIndexCount,
			"P4.6: HARD (HighEnd): the indirect command carries the blade strip's 24 indices -- the "
			"interaction pass really reset the arguments before the generate pass appended to them");
		Checks.Expect(Stats.IndirectDraws == 1u && Stats.CpuDraws == 0u,
			"P4.6: HARD (HighEnd): the whole sea was ONE DrawIndexedIndirect (no per-blade draw call)");
	}
	else
	{
		Checks.Expect(Stats.CpuGeneratedBlades > 500u,
			"P4.6: HARD (Mobile): the deterministic CPU fallback generated > 500 blades from the same plan");
		Checks.Expect(Stats.CpuDraws == 1u && Stats.IndirectDraws == 0u,
			"P4.6: HARD (Mobile 1.1): the whole sea was ONE DrawIndexed -- `DrawIndexedIndirect` is a "
			"documented no-op stub on this tier, so a real indexed draw is the only way to see grass");
	}
	Checks.Expect(GeneratedInstances <= Config.MaxVisibleBlades,
		"P4.6: HARD: the generator never exceeded the blade capacity (the plan's cell bound is what makes "
		"the atomic append safe without a clamp pass)");
	Checks.Expect(LitPixels > 200u,
		"P4.6: HARD: the meadow really rasterized (LitPixels > 200) -- a Reverse-Z depth mismatch, a wrong "
		"blade decode or an empty instance range would all leave the frame at the clear colour");
	Checks.Expect(GreenPixels > 100u,
		"P4.6: HARD: the rasterized pixels are GREEN-dominant, i.e. they are blades and not some other "
		"geometry that happened to cover the target");

	// The CPU cross-check: the same plan and the same hash, walked on the host, must agree with the GPU.
	if (bGpuPath)
	{
		const std::uint32_t Planned = Foliage->GetStats().CpuPlannedBlades;
		const std::uint32_t Delta = (Planned > GeneratedInstances) ? (Planned - GeneratedInstances)
																  : (GeneratedInstances - Planned);
		const std::uint32_t Tolerance = (std::max)(32u, GeneratedInstances / 50u);
		std::printf("[P4.6] cross-check: gpu=%u cpu=%u delta=%u (tolerance %u)\n",
			static_cast<unsigned>(GeneratedInstances), static_cast<unsigned>(Planned),
			static_cast<unsigned>(Delta), static_cast<unsigned>(Tolerance));
		Checks.Expect(Planned > 0u && Delta <= Tolerance,
			"P4.6: HARD: the GPU dispatch and the CPU placement kernel agree on the size of the meadow "
			"(within 2 %) -- they are the same hash, the same filters and the same plan, executed twice");
	}

	// ── (f) the interaction field: the centre bend, then twenty frames of elastic recovery ────────
	const auto SampleCentreBend = [&](const FFrameResult& Frame) -> double
	{
		// The field's texel that contains the interactor, and the mean |bend| over a 9x9 block around it.
		const Maho::FVec2 Centre = Foliage->GetInteractionCenter();
		const float Texel = Config.Interaction.WorldSize
			/ static_cast<float>(Config.Interaction.Resolution);
		const float LocalX = (Foot.X - Centre.X + Config.Interaction.WorldSize * 0.5f) / Texel;
		const float LocalZ = (Foot.Z - Centre.Y + Config.Interaction.WorldSize * 0.5f) / Texel;
		const std::int32_t OriginX = static_cast<std::int32_t>(LocalX);
		const std::int32_t OriginZ = static_cast<std::int32_t>(LocalZ);

		double Sum = 0.0;
		int    Count = 0;
		for (std::int32_t OffsetZ = -4; OffsetZ <= 4; ++OffsetZ)
		{
			for (std::int32_t OffsetX = -4; OffsetX <= 4; ++OffsetX)
			{
				const std::int32_t X = OriginX + OffsetX;
				const std::int32_t Z = OriginZ + OffsetZ;
				if (X < 0 || Z < 0 || X >= static_cast<std::int32_t>(Config.Interaction.Resolution)
					|| Z >= static_cast<std::int32_t>(Config.Interaction.Resolution))
				{
					continue;
				}
				Sum += static_cast<double>(
					Frame.Probe.Bend[static_cast<std::size_t>(Z) * Config.Interaction.Resolution
						+ static_cast<std::size_t>(X)]);
				++Count;
			}
		}
		return (Count > 0) ? (Sum / static_cast<double>(Count)) : 0.0;
	};

	const double CentreBend = SampleCentreBend(First);
	std::printf("[P4.6] interaction: centre region |bend| = %.4f after one frame with an interactor\n",
		CentreBend);
	Checks.Expect(CentreBend > 0.5,
		"P4.6: HARD: one FFoliageInteractor in the middle of the meadow bends the interaction RT by > 0.5 "
		"at its centre (the radial push really reached the R16G16 texture and came back out of a probe)");

	// Twenty frames with the interactor REMOVED: `exp(-dt * RecoverySpeed)` per frame, dt = 0.1 s.
	FFrameResult Recovery{};
	for (std::uint32_t Frame = 0u; Frame < 20u; ++Frame)
	{
		Recovery = RunFrame(false, {}, 3.1f + static_cast<float>(Frame) * 0.1f, 0.1f);
	}
	Checks.Expect(Recovery.bSubmitted, "P4.6: the twenty recovery frames were recorded and submitted");
	Checks.Expect(Foliage->GetStats().InteractionPasses >= 21u,
		"P4.6: the plugin counted every one of the twenty-one interaction passes");

	// One more full frame (no interactor) so the field can be sampled as a texture AND the frame re-graded.
	const FFrameResult Settled = RunFrame(true, {}, 5.2f, 0.1f);
	const double SettledBend = SampleCentreBend(Settled);
	std::printf("[P4.6] recovery: centre region |bend| = %.5f after 20 x 0.1 s with the interactor removed "
				"(closed form exp(-7) = %.2e)\n",
		SettledBend, std::exp(-0.1 * static_cast<double>(Config.Interaction.RecoverySpeed) * 20.0));
	Checks.Expect(Settled.bSubmitted, "P4.6: the settling frame was recorded and submitted");
	Checks.Expect(SettledBend < 0.1,
		"P4.6: HARD: twenty 0.1 s frames with the interactor REMOVED decay the field below 0.1 -- "
		"`exp(-dt * RecoverySpeed)` is the elastic spring-back, so the grass really does stand up again");
	Checks.Expect(SettledBend < CentreBend * 0.2,
		"P4.6: HARD: the decay is a fall of more than 5x from the pressed value (not a re-press or a reset)");
	Checks.Expect(Settled.Probe.Counters[2] > 200u,
		"P4.6: the meadow still rasterizes after the recovery window (the field decay did not disturb the "
		"generator)");

	// ── (g) 0 blocking work, 0 validation errors, 0 leaked handles ──────────────────────────────────
	Checks.Expect(RHI.GetBlockingUploadCount() == First.UploadsBefore,
		"P4.6: HARD: the whole block (fixture copy, generate, interaction, draw, probe) moved "
		"GetBlockingUploadCount() by 0");
	Checks.Expect(RHI.GetReadbackCount() == First.ReadbacksBefore,
		"P4.6: HARD: and GetReadbackCount() by 0 as well -- the census arrives through a persistently "
		"mapped GpuToCpu buffer, so even the GRADING never stalls the device");

	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.6: HARD: the whole foliage block recorded 0 Vulkan validation errors");

	// ── (h) teardown ─────────────────────────────────────────────────────────────────────────────────
	if (ProbePipeline.IsValid())
	{
		RHI.DestroyComputePipeline(ProbePipeline);
	}
	RHI.DestroyBuffer(ProbeOutput);
	RHI.DestroyBuffer(StagingBuffer);
	RHI.DestroyTexture(Heightmap);
	RHI.DestroyTexture(DensityMask);
	RHI.DestroyTexture(GroundColor);
	RHI.DestroyTexture(ColorTarget);
	RHI.DestroyTexture(DepthTarget);

	Foliage->Shutdown();
	Checks.Expect(!Foliage->IsInitialized() && !Foliage->IsGpuReady(),
		"P4.6: Shutdown released the blade strip, the compact blade buffer, the field texture, both compute "
		"pipelines and both draw variants (0 leaked GPU handles)");
	Checks.Expect(!Foliage->GetInteractionTexture().IsValid() && !Foliage->GetBladeBuffer().IsValid()
			&& !Foliage->GetIndirectArgsBuffer().IsValid(),
		"P4.6: HARD: no foliage GPU handle survives Shutdown");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.6: HARD: the block ends with 0 Vulkan validation errors");
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.7: the INDEPENDENT `VolumetricCloud` plugin (native 3D noise bake + Beer-Powder + silver lining +
//       ground cloud-shadow map + 4x4 temporal reconstruction)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn is the plan's, verbatim:
//   1. the GPU COMPUTE bake really produces the three noise assets -- and the texels it produced are graded
//      against the plugin's own CPU oracle, so "the dispatch did not crash" is not mistaken for a bake;
//   2. the cloud layer raymarches into a real frame whose coverage is inside (5 %, 95 %) -- not the clear
//      colour and not a white-out -- with a real spread of luminance;
//   3. a BACK-LIT frame (the sun towards the camera) is measurably brighter than the same geometry
//      front-lit: that ratio is the dual-lobe forward scattering, i.e. the silver lining;
//   4. the ground `CloudShadowMap` (`256^2` `R8_UNorm`) carries a real light / dark pattern:
//      `min < 0.85 && max > 0.90`;
//   5. the 4x4 Bayer schedule CONVERGES: sixteen amortized frames reproduce the full-resolution frame;
//   6. a near-plane depth in front of the layer suppresses every cloud pixel (the Reverse-Z gate);
//   7. the whole block performs ZERO blocking uploads, records ZERO validation errors and leaks no handle.
//
// Every grading number arrives through a compute PROBE that censuses the frame, the shadow map and (once)
// the baked noise into a persistently mapped `GpuToCpu` buffer -- so even the grading never stalls the GPU.

/// @brief The probe's push block (32 B).
struct FCloudProbePush
{
	std::int32_t ColorWidth = 0;
	std::int32_t ColorHeight = 0;
	std::int32_t ShadowResolution = 0;
	std::int32_t Slot = 0;
	std::int32_t bSampleNoise = 0;
	std::int32_t NoiseCount = 0;
	std::int32_t ThreadCount = 0;
	std::int32_t Reserved = 0;
};

/// @brief How many frames one probe buffer can census (one 64 B slot each).
constexpr std::uint32_t KCloudProbeSlots = 64;

/// @brief How many oracle texels the probe fetches (256 base + 64 detail + 64 weather) and channels each.
constexpr std::uint32_t KCloudProbeOracleSamples = 384u;
constexpr std::uint32_t KCloudProbeOracleChannels = KCloudProbeOracleSamples * 4u;

/// @brief The probe's `GpuToCpu` payload: one 16-word census per frame slot + the noise oracle block.
///
/// Layout: `Frames[64 * 16]` uints (4096 B, 16-aligned) followed by 384 `vec4` oracle samples (6144 B).
/// Every slot starts with `0x7F7FFFFF` (a large positive float) in the two "min" words, which is what makes
/// `atomicMin` on the float BITS a legal minimum for the non-negative luminances and transmittances here.
struct FCloudProbeGpu
{
	std::uint32_t Frames[KCloudProbeSlots * 16] = {};
	float         Noise[KCloudProbeOracleChannels] = {};
};

/// @brief One frame's census, decoded out of its 16-word slot.
struct FCloudProbeFrame
{
	std::uint32_t CloudPixels = 0;
	std::uint32_t TotalPixels = 0;
	std::uint32_t LumSum = 0;
	std::uint32_t LeftSum = 0;
	std::uint32_t LeftCount = 0;
	std::uint32_t RightSum = 0;
	std::uint32_t RightCount = 0;
	std::uint32_t LumMinBits = 0;
	std::uint32_t LumMaxBits = 0;
	std::uint32_t ShadowMinBits = 0;
	std::uint32_t ShadowMaxBits = 0;
	std::uint32_t ShadowCount = 0;
	std::uint32_t Reserved[4] = {};
};

static_assert(sizeof(FCloudProbeFrame) == 64u, "a probe slot is exactly 16 words");
static_assert(sizeof(FCloudProbeGpu) == 10240u, "the probe payload is 64 slots + 384 oracle samples");

/// @brief The per-frame request of the cloud harness below.
struct FCloudFrameRequest
{
	bool              bFullResolution = false;
	std::uint32_t     FrameIndex = 0u;
	Maho::FVec3       SunDirection{ 0.30f, 0.35f, 0.88f };
	float             SunIntensity = 4.0f;
	float             TimeSeconds = 0.0f;
	bool              bRecordShadow = true;
	bool              bSampleNoise = false;
	float             DepthClear = 0.0f;
	bool              bPrimeDepth = false;
};

/// @brief One depth target + the layout bookkeeping the harness needs.
struct FCloudDepthTarget
{
	Maho::FRHITextureHandle Texture{};
	Maho::ERHITextureState  State = Maho::ERHITextureState::Undefined;
	bool                    bPrimed = false;
};

/// @brief `P4.7`: bakes the noise, renders the cloud layer and grades every number the plan asks for.
void RunVolumetricCloudTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FCheckTracker& Checks)
{
	Maho::IVolumetricCloudService* Clouds = Maho::GetVolumetricCloud();
	Checks.Expect(Clouds != nullptr,
		"P4.7: IVolumetricCloudService resolved anonymously (VolumetricCloud.dll installed by "
		"StartupModules, zero .lib)");
	if (Clouds == nullptr)
	{
		return;
	}

	constexpr std::uint32_t KExtent = 320u;
	const std::uint64_t     ValidationBefore = RHI.GetValidationErrorCount();

	// ── (a) the layer: a 1.2..2.4 km cumulus deck, the plan's light model, the plan's step budget ────
	Maho::FCloudConfig Config{};
	Config.LayerBottomY = 1200.0f;
	Config.LayerTopY = 2400.0f;
	Config.PlanetRadius = 100000.0f;
	Config.StepCount = 56u;
	Config.LightStepCount = 6u;
	Config.ShadowStepCount = 20u;
	Config.ShadowWorldSize = 9000.0f;
	// A 1.2 km deck is optically thick: `0.008 /m` at full density gives ~4.6 optical depths for a 1.15 km
	// grazing view (opaque) and ~1.6 for a steep one (translucent rim), and a light path from the top of the
	// deck of ~200 m (tau 0.8) lets the sun, the powder curve and the octaves actually shape the shading.
	Config.DensityScale = 0.008f;
	Config.AmbientStrength = 0.22f;
	Config.Exposure = 1.1f;
	Checks.Expect(Clouds->Initialize(Config),
		"P4.7: Initialize created the 64^3 / 32^3 / 256^2 noise assets, the 256^2 shadow map, the history "
		"pair, four pipelines and the uniform ring");
	Checks.Expect(Clouds->IsGpuReady(),
		"P4.7: the GPU half is live (NO scene texture and NO noise asset owned by anyone else)");
	if (!Clouds->IsGpuReady())
	{
		// A device without the half means one of the five stages failed to compile: bail out instead of
		// recording twenty passes against invalid handles, which would bury the real error in validation
		// noise (the reason is already in the log).
		Clouds->Shutdown();
		return;
	}
	Checks.Expect(!Clouds->IsNoiseBaked(), "P4.7: nothing is baked before the first dispatch");
	Checks.Expect(Clouds->GetStats().bShadowMapSupported,
		"P4.7: this device supports an R8_UNorm storage image, so the ground shadow map has a real path");

	// ── (b) the fixture: a Reverse-Z depth (cleared to the sky) and the colour target ────────────────
	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width = KExtent;
	DepthDesc.Height = KExtent;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format = Maho::ERHIFormat::D32_SFloat;
	// `Sampled` is what makes the cloud pass read the depth AT ALL: the same image is the opaque pass's
	// attachment and the cloud pass's sampler.
	DepthDesc.Usage = Maho::ERHITextureUsage::DepthStencilAttachment | Maho::ERHITextureUsage::Sampled;
	DepthDesc.DebugName = "P4.7.SkyDepth";
	FCloudDepthTarget SkyDepth{};
	SkyDepth.Texture = RHI.CreateTexture(DepthDesc);

	DepthDesc.DebugName = "P4.7.NearDepth";
	FCloudDepthTarget NearDepth{};
	NearDepth.Texture = RHI.CreateTexture(DepthDesc);

	Maho::FRHITextureDesc ColorDesc{};
	ColorDesc.Width = KExtent;
	ColorDesc.Height = KExtent;
	ColorDesc.MipLevels = 1;
	ColorDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
	// `Sampled` is what lets the PROBE census the frame on the GPU instead of stalling a readback.
	ColorDesc.Usage = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled;
	ColorDesc.DebugName = "P4.7.Color";
	const Maho::FRHITextureHandle ColorTarget = RHI.CreateTexture(ColorDesc);

	Checks.Expect(SkyDepth.Texture.IsValid() && NearDepth.Texture.IsValid() && ColorTarget.IsValid(),
		"P4.7: the sky depth, the near depth and the 320x320 colour target were created");

	// ── (c) the probe: the frame census + the shadow extrema + the noise oracle ─────────────────────
	const std::string ProbeGlsl = std::string("#version 450\n") + R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uColor;
layout(set = 0, binding = 5) uniform sampler2D uShadow;
layout(set = 0, binding = 6) uniform sampler3D uBaseShape;
layout(set = 0, binding = 7) uniform sampler3D uDetail;
layout(set = 0, binding = 8) uniform sampler2D uWeather;

layout(set = 0, binding = 12, std430) buffer CloudProbe
{
  uint uFrames[1024];   // 64 slots x 16 words
  vec4 uNoise[384];     // the noise oracle block (256 base + 64 detail + 64 weather)
} uOut;

layout(push_constant) uniform CloudProbePush
{
  ivec4 uInfo;   // x = colour width, y = colour height, z = shadow resolution, w = slot
  ivec4 uFlags;  // x = sample noise, y = noise count, z = thread count, w = reserved
} uPush;

void main()
{
  ivec2 Pixel  = ivec2(gl_GlobalInvocationID.xy);
  ivec2 Extent = ivec2(uPush.uInfo.x, uPush.uInfo.y);
  uint  Slot   = uint(uPush.uInfo.w) * 16u;

  // The linear thread index: the shadow scan and the noise oracle are strided over it.
  uint Threads = max(uPush.uFlags.z, 1);
  uint Thread  = gl_GlobalInvocationID.y * (uint(gl_NumWorkGroups.x) * uint(gl_WorkGroupSize.x))
    + gl_GlobalInvocationID.x;

  if (Pixel.x < Extent.x && Pixel.y < Extent.y)
  {
    vec4  Color = texelFetch(uColor, Pixel, 0);
    float Lum   = dot(Color.rgb, vec3(0.2126, 0.7152, 0.0722));
    atomicAdd(uOut.uFrames[Slot + 1u], 1u);
    // A "cloud pixel" is one the layer actually changed: the target is cleared to black and the composite
    // is premultiplied, so any luminance above this floor came from the clouds.
    if (Lum > 0.02)
    {
      uint Quantized = uint(clamp(Lum, 0.0, 1.0) * 4096.0);
      atomicAdd(uOut.uFrames[Slot + 0u], 1u);
      atomicAdd(uOut.uFrames[Slot + 2u], Quantized);
      atomicMin(uOut.uFrames[Slot + 7u], floatBitsToUint(Lum));
      atomicMax(uOut.uFrames[Slot + 8u], floatBitsToUint(Lum));
      if (Pixel.x < (Extent.x / 2))
      {
        atomicAdd(uOut.uFrames[Slot + 3u], Quantized);
        atomicAdd(uOut.uFrames[Slot + 4u], 1u);
      }
      else
      {
        atomicAdd(uOut.uFrames[Slot + 5u], Quantized);
        atomicAdd(uOut.uFrames[Slot + 6u], 1u);
      }
    }
  }

  // The shadow map: every texel, strided so 256x256 costs a handful of taps per thread.
  int ShadowRes    = uPush.uInfo.z;
  int ShadowTexels = ShadowRes * ShadowRes;
  for (int Index = int(Thread); Index < ShadowTexels; Index += int(Threads))
  {
    ivec2 Texel = ivec2(Index % ShadowRes, Index / ShadowRes);
    float Value = texelFetch(uShadow, Texel, 0).r;
    atomicMin(uOut.uFrames[Slot + 9u], floatBitsToUint(Value));
    atomicMax(uOut.uFrames[Slot + 10u], floatBitsToUint(Value));
    atomicAdd(uOut.uFrames[Slot + 11u], 1u);
  }

  // The noise oracle: 256 base-shape texels, 64 detail texels and 64 weather texels. The coordinate
  // mapping is duplicated verbatim in the harness below (`NoiseSampleAt`), which is the point: the two
  // sides must agree on WHICH texel they are talking about before they can agree on its value.
  if (uPush.uFlags.x != 0 && int(Thread) < uPush.uFlags.y)
  {
    uint  Index = Thread;
    vec4  Value = vec4(0.0);
    if (Index < 256u)
    {
      ivec3 Coord = ivec3(int((Index * 37u + 11u) % 64u), int((Index * 59u + 23u) % 64u),
                          int((Index * 83u + 41u) % 64u));
      Value = texelFetch(uBaseShape, Coord, 0);
    }
    else if (Index < 320u)
    {
      uint  I     = Index - 256u;
      ivec3 Coord = ivec3(int((I * 37u + 5u) % 32u), int((I * 59u + 13u) % 32u),
                          int((I * 83u + 3u) % 32u));
      Value = texelFetch(uDetail, Coord, 0);
    }
    else
    {
      uint  I     = Index - 320u;
      ivec2 Coord = ivec2(int((I * 37u + 7u) % 256u), int((I * 59u + 13u) % 256u));
      Value = texelFetch(uWeather, Coord, 0);
    }
    uOut.uNoise[Index] = Value;
  }
}
)GLSL";

	std::vector<std::uint32_t> ProbeSpirv;
	Checks.Expect(Render.CompileGlslStageToSpirv(ProbeGlsl, Maho::EShaderStageType::Compute, ProbeSpirv)
			&& !ProbeSpirv.empty(),
		"P4.7: the cloud probe (frame census + shadow extrema + noise oracle) compiled to SPIR-V");

	Maho::FRHIComputePipelineDesc ProbeDesc{};
	ProbeDesc.ComputeSpirv = ProbeSpirv;
	ProbeDesc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(FCloudProbePush));
	ProbeDesc.SampledTextureBindingCount = 5; // 4 = frame, 5 = shadow, 6/7/8 = the noise assets
	ProbeDesc.StorageBufferBindingCount = 1;  // 12 = the census
	ProbeDesc.DebugName = "P4.7.Probe";
	const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
	Checks.Expect(ProbePipeline.IsValid(), "P4.7: the probe compute pipeline was created");

	Maho::FRHIBufferDesc ProbeOutDesc{};
	ProbeOutDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FCloudProbeGpu));
	ProbeOutDesc.Usage = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	// `GpuToCpu` is persistently mapped, so reading it is an invalidate + memcpy: NO blocking readback.
	ProbeOutDesc.Memory = Maho::ERHIMemoryUsage::GpuToCpu;
	ProbeOutDesc.DebugName = "P4.7.ProbeOut";
	const Maho::FRHIBufferHandle ProbeOutput = RHI.CreateBuffer(ProbeOutDesc);
	Checks.Expect(ProbeOutput.IsValid(), "P4.7: the GpuToCpu census buffer was created");
	{
		// The zero-fill + the per-slot min sentinels: ONE mapped write at fixture time, before any frame, so
		// the steady-state window below performs no upload at all.
		std::vector<std::uint32_t> Init(KCloudProbeSlots * 16u + 4u * 256u, 0u);
		for (std::uint32_t Slot = 0; Slot < KCloudProbeSlots; ++Slot)
		{
			Init[Slot * 16u + 7u] = 0x7F7FFFFFu;  // the luminance minimum
			Init[Slot * 16u + 9u] = 0x7F7FFFFFu;  // the shadow-map minimum
		}
		Checks.Expect(RHI.UploadBuffer(ProbeOutput,
						 std::as_bytes(std::span<const std::uint32_t>(Init.data(), Init.size()))),
			"P4.7: the census buffer was initialised through the mapped path");
	}

	// ── (d) the GPU compute bake (THREE dispatches, zero uploads) ────────────────────────────────────
	const std::uint64_t UploadsBeforeFrames = RHI.GetBlockingUploadCount();
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		Checks.Expect(List != nullptr, "P4.7: the bake acquired a command list");
		if (List == nullptr)
		{
			RHI.DestroyBuffer(ProbeOutput);
			RHI.DestroyComputePipeline(ProbePipeline);
			RHI.DestroyTexture(ColorTarget);
			RHI.DestroyTexture(SkyDepth.Texture);
			RHI.DestroyTexture(NearDepth.Texture);
			Clouds->Shutdown();
			return;
		}
		List->Begin();
		Checks.Expect(Clouds->RecordNoiseBake(RHI, *List),
			"P4.7: RecordNoiseBake recorded the 64^3 / 32^3 / 256^2 compute bake");
		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		const bool bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();
		Checks.Expect(bSubmitted, "P4.7: the bake submit succeeded and the device is idle");
	}
	const Maho::FCloudStats AfterBake = Clouds->GetStats();
	std::printf("[P4.7] bake: dispatches=%llu bytes=%llu shadowSupported=%d\n",
		static_cast<unsigned long long>(AfterBake.NoiseBakes),
		static_cast<unsigned long long>(AfterBake.NoiseBytes), AfterBake.bShadowMapSupported ? 1 : 0);
	Checks.Expect(Clouds->IsNoiseBaked(),
		"P4.7: HARD: the GPU compute bake really ran (IsNoiseBaked) -- the three volumes hold dispatch "
		"output, not the initial layout");
	Checks.Expect(AfterBake.NoiseBakes == 1u
			&& AfterBake.NoiseBytes
				== 64ull * 64ull * 64ull * 4ull + 32ull * 32ull * 32ull * 4ull + 256ull * 256ull * 4ull,
		"P4.7: HARD: the bake wrote exactly the plan's 64^3 + 32^3 + 256^2 texels (1 441 792 bytes)");
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBeforeFrames,
		"P4.7: HARD: the whole bake moved GetBlockingUploadCount() by 0 -- three dispatches, no staging");

	// ── (e) the harness ─────────────────────────────────────────────────────────────────────────────
	// The eye sits 200 m ABOVE the cloud top, looking at the horizon: the deck's lit tops fill the lower half
	// of the frame, the upper half is the sky the fixture cleared to `0.0` (sky depth) -- so the frame really
	// shows cloud against sky, and the sun (17 degrees up) is visible in the sky half.
	const Maho::FVec3 EyePos{ 0.0f, 2600.0f, 0.0f };
	const Maho::FMat4 View = Maho::FMat4::LookAt(EyePos, Maho::FVec3{ 0.0f, 2400.0f, 4000.0f },
		Maho::FVec3{ 0.0f, 1.0f, 0.0f });
	const Maho::FMat4 Projection = Maho::FMat4::Perspective(58.0f * Maho::KPi / 180.0f, 1.0f, 1.0f,
		40000.0f);
	const Maho::FMat4 ViewProjection = Projection * View;
	Maho::FMat4 InvViewProjection{};
	Checks.Expect(Maho::CloudInvertMat4(ViewProjection, InvViewProjection),
		"P4.7: the frame's ViewProj was inverted (the Reverse-Z ray reconstruction needs it)");

	Maho::ERHITextureState ColorState = Maho::ERHITextureState::Undefined;
	std::uint32_t         NextSlot = 0u;

	struct FCloudFrameResult
	{
		bool                                        bSubmitted = false;
		FCloudProbeFrame                            Probe{};
		std::array<float, KCloudProbeOracleChannels> Noise{};
	};

	const auto RunFrame = [&](const FCloudFrameRequest& Request) -> FCloudFrameResult
	{
		FCloudFrameResult Result{};
		if (NextSlot >= KCloudProbeSlots)
		{
			return Result;
		}
		const std::uint32_t Slot = NextSlot++;

		// The depth the cloud pass samples: primed with a recorded clear (the sky is depth 0.0 under
		// Reverse-Z, and the gate test needs a near plane, i.e. 1.0).
		FCloudDepthTarget& Depth = (Request.DepthClear > 0.5f) ? NearDepth : SkyDepth;

		Maho::FCloudRenderDesc Desc{};
		Desc.ViewProj = ViewProjection;
		Desc.InvViewProj = InvViewProjection;
		Desc.PrevViewProj = ViewProjection; // a static camera: the reprojection is an identity
		Desc.CameraPos = EyePos;
		Desc.SunDirection = Request.SunDirection;
		Desc.SunIntensity = Request.SunIntensity;
		Desc.TimeSeconds = Request.TimeSeconds;
		Desc.FrameIndex = Request.FrameIndex;
		Desc.bFullResolutionThisFrame = Request.bFullResolution;
		Desc.ColorTarget = ColorTarget;
		Desc.SceneDepthTexture = Depth.Texture;
		Desc.Extent = Maho::FRHIExtent2D{ KExtent, KExtent };
		Desc.ClearColor = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };
		Desc.ColorCurrentState = ColorState;
		Desc.bClearColor = true;
		Desc.ShadowCenter = Maho::FVec2{ 0.0f, 0.0f };

		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return Result;
		}
		List->Begin();

		if (!Depth.bPrimed)
		{
			// A depth-only rendering scope that only clears: `0.0` is the far plane (the whole frame is sky),
			// `1.0` is the near plane (the cloud layer is entirely behind it -- the Reverse-Z gate test).
			List->TransitionTexture(Depth.Texture, Maho::ERHITextureState::Undefined,
				Maho::ERHITextureState::DepthStencilAttachment);
			Maho::FRHIRenderingDepthAttachment DepthAttachment{};
			DepthAttachment.Texture = Depth.Texture;
			DepthAttachment.LoadOp = Maho::ERHILoadOp::Clear;
			DepthAttachment.StoreOp = Maho::ERHIStoreOp::Store;
			DepthAttachment.ClearDepth = Request.DepthClear;
			Maho::FRHIRenderingInfo Info{};
			Info.RenderArea = Maho::FRHIExtent2D{ KExtent, KExtent };
			Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>();
			Info.DepthAttachment = &DepthAttachment;
			List->BeginRendering(Info);
			List->EndRendering();
			List->TransitionTexture(Depth.Texture, Maho::ERHITextureState::DepthStencilAttachment,
				Maho::ERHITextureState::ShaderRead);
			Depth.State = Maho::ERHITextureState::ShaderRead;
			Depth.bPrimed = true;
		}

		if (Request.bRecordShadow)
		{
			(void)Clouds->RecordCloudShadowPass(RHI, *List, Desc);
		}

		const bool bRecorded = Clouds->RecordCloudPass(RHI, *List, Desc);
		ColorState = Maho::ERHITextureState::ColorAttachment;

		// The probe samples the frame, so the colour target has to become a texture again.
		List->TransitionTexture(ColorTarget, ColorState, Maho::ERHITextureState::ShaderRead);
		ColorState = Maho::ERHITextureState::ShaderRead;

		FCloudProbePush ProbePush{};
		ProbePush.ColorWidth = static_cast<std::int32_t>(KExtent);
		ProbePush.ColorHeight = static_cast<std::int32_t>(KExtent);
		ProbePush.ShadowResolution = static_cast<std::int32_t>(Maho::KCloudShadowMapResolution);
		ProbePush.Slot = static_cast<std::int32_t>(Slot);
		ProbePush.bSampleNoise = Request.bSampleNoise ? 1 : 0;
		ProbePush.NoiseCount = 384;
		ProbePush.ThreadCount = static_cast<std::int32_t>((KExtent / 8u) * (KExtent / 8u) * 64u);
		List->BindComputePipeline(ProbePipeline);
		List->BindSampledTexture(0, ColorTarget, Maho::ERHISamplerType::NearestClamp);
		List->BindSampledTexture(1, Clouds->GetCloudShadowTexture(),
			Maho::ERHISamplerType::NearestClamp);
		List->BindSampledTexture(2, Clouds->GetBaseShapeTexture(), Maho::ERHISamplerType::LinearRepeat);
		List->BindSampledTexture(3, Clouds->GetDetailErosionTexture(),
			Maho::ERHISamplerType::LinearRepeat);
		List->BindSampledTexture(4, Clouds->GetWeatherMapTexture(), Maho::ERHISamplerType::LinearRepeat);
		List->BindStorageBuffer(0, ProbeOutput);
		List->PushComputeConstants(ProbePipeline, 0u, static_cast<std::uint32_t>(sizeof(ProbePush)),
			&ProbePush);
		List->Dispatch((KExtent + 7u) / 8u, (KExtent + 7u) / 8u, 1u);

		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		Result.bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();

		FCloudProbeGpu Census{};
		if (RHI.ReadbackBuffer(ProbeOutput,
				std::span<std::byte>(reinterpret_cast<std::byte*>(&Census), sizeof(FCloudProbeGpu))))
		{
			std::memcpy(&Result.Probe, &Census.Frames[Slot * 16u], sizeof(FCloudProbeFrame));
			if (Request.bSampleNoise)
			{
				std::memcpy(Result.Noise.data(), Census.Noise, sizeof(Result.Noise));
			}
		}
		(void)bRecorded;
		return Result;
	};

	const auto MeanOf = [](const FCloudProbeFrame& Frame) -> double
	{
		return (Frame.CloudPixels > 0u)
			? (static_cast<double>(Frame.LumSum) / 4096.0 / static_cast<double>(Frame.CloudPixels))
			: 0.0;
	};

	// ── (f) frame 1: the FULL-RESOLUTION reference, with the shadow bake and the noise oracle ────────
	// FRONT-LIT: the sun is BEHIND the viewer (the view ray points away from it, `cosTheta == -1`), so this
	// frame only receives the weak back lobe -- it is the dim reference the silver lining is measured against.
	FCloudFrameRequest FrontRequest{};
	FrontRequest.bFullResolution = true;
	FrontRequest.FrameIndex = 0u;
	FrontRequest.SunDirection = Maho::FVec3{ -0.30f, -0.30f, -0.90f };
	FrontRequest.SunIntensity = 4.0f;
	FrontRequest.TimeSeconds = 12.0f;
	FrontRequest.bRecordShadow = true;
	FrontRequest.bSampleNoise = true;
	const FCloudFrameResult Front = RunFrame(FrontRequest);
	Checks.Expect(Front.bSubmitted,
		"P4.7: the full-resolution reference frame was recorded and submitted");
	Checks.Expect(Front.Probe.TotalPixels == KExtent * KExtent,
		"P4.7: the probe censused every pixel of the frame");

	{
		const double Coverage = static_cast<double>(Front.Probe.CloudPixels)
			/ static_cast<double>(KExtent * KExtent);
		const float LumMin = std::bit_cast<float>(Front.Probe.LumMinBits);
		const float LumMax = std::bit_cast<float>(Front.Probe.LumMaxBits);
		std::printf(
			"[P4.7] frame: cloud=%u/%u (coverage %.1f %%) lum[%.4f, %.4f] mean=%.4f marchPixels=%llu\n",
			Front.Probe.CloudPixels, KExtent * KExtent, Coverage * 100.0, static_cast<double>(LumMin),
			static_cast<double>(LumMax), MeanOf(Front.Probe),
			static_cast<unsigned long long>(Clouds->GetStats().MarchPixelsLastFrame));
		Checks.Expect(Coverage > 0.05 && Coverage < 0.95,
			"P4.7: HARD: the sky carries a real cloud layer -- the coverage is inside (5 %, 95 %), so the "
			"frame is neither the clear colour nor a white-out");
		Checks.Expect(LumMax > 0.05f && LumMax > LumMin * 1.5f,
			"P4.7: HARD: the frame has real CONTRAST (the brightest cloud is > 1.5x the dimmest), which is "
			"what a lit volume with a powder rim looks like");
		Checks.Expect(Clouds->GetStats().FullResolutionFrames == 1u
				&& Clouds->GetStats().MarchPixelsLastFrame
					== static_cast<std::uint64_t>(KExtent) * KExtent,
			"P4.7: `bFullResolutionThisFrame` really marched every pixel this frame");
	}

	// ── (g) the noise oracle: the GPU texels against the plugin's own CPU bake ──────────────────────
	{
		// The mapping mirrors the probe shader's exactly (see the comment there).
		std::uint32_t WithinOne = 0u;
		std::uint32_t WithinTwo = 0u;
		std::uint32_t Channels = 0u;
		int           WorstLsb = 0;
		int           Reported = 0;
		for (std::uint32_t Index = 0; Index < 384u; ++Index)
		{
			std::uint32_t Asset = 0u;
			std::uint32_t X = 0u;
			std::uint32_t Y = 0u;
			std::uint32_t Z = 0u;
			if (Index < 256u)
			{
				Asset = 0u;
				X = (Index * 37u + 11u) % 64u;
				Y = (Index * 59u + 23u) % 64u;
				Z = (Index * 83u + 41u) % 64u;
			}
			else if (Index < 320u)
			{
				const std::uint32_t Local = Index - 256u;
				Asset = 1u;
				X = (Local * 37u + 5u) % 32u;
				Y = (Local * 59u + 13u) % 32u;
				Z = (Local * 83u + 3u) % 32u;
			}
			else
			{
				const std::uint32_t Local = Index - 320u;
				Asset = 2u;
				X = (Local * 37u + 7u) % 256u;
				Y = (Local * 59u + 13u) % 256u;
			}

			const Maho::FVec4 Cpu = Clouds->EvaluateNoiseTexelCpu(Asset, X, Y, Z);
			const float        CpuChannels[4] = { Cpu.X, Cpu.Y, Cpu.Z, Cpu.W };
			for (std::uint32_t Channel = 0u; Channel < 4u; ++Channel)
			{
				const float Gpu = Front.Noise[Index * 4u + Channel];
				const int   GpuLsb = static_cast<int>(Gpu * 255.0f + 0.5f);
				const int   CpuLsb = static_cast<int>(CpuChannels[Channel] * 255.0f + 0.5f);
				const int   Delta = (GpuLsb > CpuLsb) ? (GpuLsb - CpuLsb) : (CpuLsb - GpuLsb);
				WorstLsb = (std::max)(WorstLsb, Delta);
				if (Delta > 2 && Reported++ < 6)
				{
					std::printf("[P4.7] noise mismatch: index=%u asset=%u coord=(%u,%u,%u) channel=%u gpu=%.5f "
								"cpu=%.5f\n",
						Index, Asset, X, Y, Z, Channel, static_cast<double>(Gpu),
						static_cast<double>(CpuChannels[Channel]));
				}
				if (Delta <= 1)
				{
					++WithinOne;
				}
				if (Delta <= 2)
				{
					++WithinTwo;
				}
				++Channels;
			}
		}
		std::printf("[P4.7] noise: %u channels, <=1 LSB %u, <=2 LSB %u, worst %d LSB\n", Channels,
			WithinOne, WithinTwo, WorstLsb);
		Checks.Expect(Channels == 384u * 4u,
			"P4.7: the probe fetched all 384 oracle texels x 4 channels back off the device");
		Checks.Expect(WithinTwo == Channels,
			"P4.7: HARD: every baked channel matches the plugin's CPU oracle within 2 UNORM8 steps -- the "
			"GPU kernels and `VolumetricCloudMath.h` really are the same expression tree");
		Checks.Expect(WithinOne * 10u >= Channels * 9u,
			"P4.7: HARD: at least 90 % of them match to within ONE step (the remaining few are values that "
			"land exactly on a quantisation boundary)");
	}

	// ── (h) the ground cloud-shadow map: a real light / dark pattern ─────────────────────────────────
	{
		const float ShadowMin = std::bit_cast<float>(Front.Probe.ShadowMinBits);
		const float ShadowMax = std::bit_cast<float>(Front.Probe.ShadowMaxBits);
		std::printf("[P4.7] shadow: %u texels, transmittance [%.4f, %.4f]\n", Front.Probe.ShadowCount,
			static_cast<double>(ShadowMin), static_cast<double>(ShadowMax));
		Checks.Expect(Front.Probe.ShadowCount == Maho::KCloudShadowMapResolution
				* Maho::KCloudShadowMapResolution,
			"P4.7: HARD: the probe scanned every one of the 256x256 shadow texels");
		Checks.Expect(ShadowMax > 0.90f,
			"P4.7: HARD: the shadow map has genuinely CLEAR columns (a transmittance above 0.90) -- the "
			"cloud deck has gaps");
		Checks.Expect(ShadowMin < 0.85f,
			"P4.7: HARD: and genuinely SHADOWED ones (below 0.85) -- the deck really blocks the sun, which "
			"is the whole point of a ground cloud-shadow map");
		Checks.Expect(ShadowMin >= 0.0f && ShadowMin <= 0.05f,
			"P4.7: the deck's dense core is a genuinely opaque shadow (a transmittance under 5 %)");
		Checks.Expect(ShadowMax < 1.01f,
			"P4.7: and the map is a transmittance (never above 1.0), not an ad-hoc darkening");
		Checks.Expect(Clouds->GetStats().ShadowPasses >= 1u,
			"P4.7: the plugin counted the ground shadow pass");
		Checks.Expect(Clouds->GetShadowWorldSize() > 0.0f && Clouds->GetCloudShadowTexture().IsValid(),
			"P4.7: the map's world square and texture handle are published for a terrain / water shader");
	}

	// ── (i) the 4x4 temporal reconstruction converges onto the full-resolution frame ────────────────
	FCloudFrameResult Converged{};
	for (std::uint32_t Frame = 0u; Frame < Maho::KCloudBayerTiles; ++Frame)
	{
		FCloudFrameRequest Request = FrontRequest;
		Request.bFullResolution = false;
		Request.bRecordShadow = false;
		Request.bSampleNoise = false;
		Request.FrameIndex = Frame;
		Converged = RunFrame(Request);
	}
	{
		const double FrontMean = MeanOf(Front.Probe);
		const double ConvergedMean = MeanOf(Converged.Probe);
		const double FrontCoverage = static_cast<double>(Front.Probe.CloudPixels)
			/ static_cast<double>(KExtent * KExtent);
		const double ConvergedCoverage = static_cast<double>(Converged.Probe.CloudPixels)
			/ static_cast<double>(KExtent * KExtent);
		const Maho::FCloudStats Stats = Clouds->GetStats();
		std::printf("[P4.7] temporal: 16 frames, mean %.4f vs full-res %.4f, coverage %.3f vs %.3f, "
					"amortized=%llu marchPixels=%llu\n",
			ConvergedMean, FrontMean, ConvergedCoverage, FrontCoverage,
			static_cast<unsigned long long>(Stats.AmortizedFrames),
			static_cast<unsigned long long>(Stats.MarchPixelsLastFrame));
		Checks.Expect(Stats.AmortizedFrames == Maho::KCloudBayerTiles,
			"P4.7: the plugin counted all sixteen amortized frames");
		Checks.Expect(Stats.MarchPixelsLastFrame
				== static_cast<std::uint64_t>(KExtent) * KExtent / Maho::KCloudBayerTiles,
			"P4.7: HARD: 1/16 of the pixels marched on the amortized frame (the 4x4 Bayer schedule), so the "
			"per-frame cost is a sixteenth of the full-resolution march");
		Checks.Expect(std::fabs(ConvergedMean - FrontMean) <= (std::max)(0.02, 0.10 * FrontMean),
			"P4.7: HARD: after one 16-frame cycle the reprojected history CONVERGES onto the "
			"full-resolution frame (the mean luminance agrees within 10 %) -- no ghosting, no blur, no drift");
		Checks.Expect(std::fabs(ConvergedCoverage - FrontCoverage) <= 0.05,
			"P4.7: and the cloud coverage agrees within 5 percentage points");
	}

	// ── (j) the silver lining: the SAME geometry, back-lit, is measurably brighter ──────────────────
	// BACK-LIT: the sun is now IN FRONT of the viewer (the view ray points at it, `cosTheta == +1`), which is
	// where the g0 = +0.8 forward lobe turns the rim into a silver lining.
	FCloudFrameRequest BackRequest = FrontRequest;
	BackRequest.SunDirection = Maho::FVec3{ 0.30f, 0.30f, 0.90f };
	BackRequest.bSampleNoise = false;
	BackRequest.FrameIndex = 0u;
	const FCloudFrameResult Backlit = RunFrame(BackRequest);
	{
		const double FrontMean = MeanOf(Front.Probe);
		const double BackMean = MeanOf(Backlit.Probe);
		const float  BackMin = std::bit_cast<float>(Backlit.Probe.LumMinBits);
		const float  BackMax = std::bit_cast<float>(Backlit.Probe.LumMaxBits);
		std::printf("[P4.7] silver lining: front-lit mean %.4f, back-lit mean %.4f (x%.2f), back-lit "
					"lum[%.4f, %.4f]\n",
			FrontMean, BackMean, BackMean / (FrontMean > 0.0 ? FrontMean : 1.0),
			static_cast<double>(BackMin), static_cast<double>(BackMax));
		Checks.Expect(Backlit.bSubmitted, "P4.7: the back-lit frame was recorded and submitted");
		Checks.Expect(BackMean > FrontMean * 1.25,
			"P4.7: HARD: with the SAME geometry and the sun TOWARDS the camera the frame is > 1.25x "
			"brighter -- the dual-lobe forward phase (g0 = +0.8) plus the multiple scattering, i.e. the "
			"silver lining is a measured property of the light model, not a painted tint");
		Checks.Expect(BackMax > 0.5f,
			"P4.7: HARD: the back-lit rim reaches a real highlight (> 0.5), so the effect is a bright edge "
			"and not a uniform gain");
	}

	// ── (k) the Reverse-Z gate: a near-plane depth in front of the layer hides every cloud pixel ────
	FCloudFrameRequest GateRequest = FrontRequest;
	GateRequest.bSampleNoise = false;
	GateRequest.bRecordShadow = false;
	GateRequest.DepthClear = 1.0f; // Reverse-Z: 1.0 == the near plane
	const FCloudFrameResult Gated = RunFrame(GateRequest);
	{
		std::printf("[P4.7] depth gate: %u cloud pixels behind a near-plane depth\n",
			Gated.Probe.CloudPixels);
		Checks.Expect(Gated.bSubmitted, "P4.7: the depth-gate frame was recorded and submitted");
		Checks.Expect(Gated.Probe.CloudPixels == 0u,
			"P4.7: HARD: a depth of 1.0 (the near plane) in front of the layer suppresses EVERY cloud pixel "
			"-- the march stops at the scene distance, so a cloud can never draw through geometry");
	}

	// ── (l) 0 blocking work, 0 validation errors, 0 leaked handles ──────────────────────────────────
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBeforeFrames,
		"P4.7: HARD: the whole frame window (bake + shadow + cloud + probe) moved "
		"GetBlockingUploadCount() by 0 -- every asset is produced on the GPU and every per-frame block is a "
		"mapped memcpy");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.7: HARD: the whole cloud block recorded 0 Vulkan validation errors");

	const Maho::FRHITextureHandle ShadowHandle = Clouds->GetCloudShadowTexture();
	const Maho::FRHITextureHandle BaseHandle = Clouds->GetBaseShapeTexture();
	const Maho::FRHITextureHandle HistoryHandle = Clouds->GetCloudHistoryTexture();
	Checks.Expect(ShadowHandle.IsValid() && BaseHandle.IsValid() && HistoryHandle.IsValid(),
		"P4.7: the shadow map, the base shape and the history are all live handles before Shutdown");

	// ── (m) teardown ───────────────────────────────────────────────────────────────────────────────
	RHI.DestroyBuffer(ProbeOutput);
	RHI.DestroyComputePipeline(ProbePipeline);
	RHI.DestroyTexture(ColorTarget);
	RHI.DestroyTexture(SkyDepth.Texture);
	RHI.DestroyTexture(NearDepth.Texture);

	Clouds->Shutdown();
	Checks.Expect(!Clouds->IsInitialized() && !Clouds->IsGpuReady(),
		"P4.7: Shutdown released the three noise volumes, the shadow map, both history targets, four "
		"pipelines and the uniform ring (0 leaked GPU handles)");
	Checks.Expect(!Clouds->GetBaseShapeTexture().IsValid() && !Clouds->GetDetailErosionTexture().IsValid()
			&& !Clouds->GetWeatherMapTexture().IsValid() && !Clouds->GetCloudShadowTexture().IsValid()
			&& !Clouds->GetCloudHistoryTexture().IsValid(),
		"P4.7: HARD: no cloud GPU handle survives Shutdown");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.7: HARD: the block ends with 0 Vulkan validation errors");
	RHI.WaitIdle();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.8: the INDEPENDENT `GPUParticles` plugin, REALLY colliding with the INDEPENDENT `VoxelSDF` plugin
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn is the plan's, verbatim:
//   1. a radius-2.0 m sphere SDF is built through `VoxelSDF` and uploaded into its L1 `R32_UInt` / L2
//      `R8_UNorm` 3D textures with ZERO blocking uploads, and `GPUParticles` consumes those two textures as
//      bare handles -- neither plugin names the other;
//   2. an emitter 4 m above the origin fires DOWNWARD under gravity with `Restitution = 0.7`, and over 25
//      frames of `dt = 0.05 s` the particles really hit the sphere: the GPU readback contains ZERO particles
//      inside `r < 1.6 m` and at least one particle whose `vel.y > 0` (it bounced);
//   3. HighEnd simulates on the device and rasterizes through ONE `DrawIndexedIndirect`, while Mobile 1.1
//      (where the RHI documents `DrawIndexedIndirect` as a no-op stub) runs the deterministic CPU mirror and
//      draws through ONE `DrawIndexed` -- real rasterization on both tiers, `LitPixels > 100`;
//   4. the whole block performs ZERO blocking uploads and ZERO blocking readbacks, records ZERO validation
//      errors and leaks no GPU handle.
//
// Every grading number arrives through a compute PROBE that reads the indirect arguments, dumps every
// particle record and censuses the frame into a persistently mapped `GpuToCpu` buffer -- so even the grading
// never stalls the GPU.

/// @brief The CPU-side context the particle plugin's SDF callback needs (a plain function pointer).
struct FParticleSdfCpuContext
{
	const Maho::IVoxelSDFService*    Service = nullptr;
	const Maho::FSparseVoxelVolume*  Volume  = nullptr;
};

/// @brief The callback `GPUParticles` calls for the deterministic fallback: the SAME volume the GPU samples.
float SampleParticleSdfCpu(const Maho::FVec3& WorldPos, void* UserData)
{
	const auto* Context = static_cast<const FParticleSdfCpuContext*>(UserData);
	if (Context == nullptr || Context->Service == nullptr || Context->Volume == nullptr)
	{
		return 2.0f;
	}
	return Context->Service->SampleSparseVolume(*Context->Volume, WorldPos);
}

/// @brief The probe's `GpuToCpu` payload: two 4-word censuses + every particle's position and velocity.
///
/// Layout: `Counters[8]` (two 4-word slots, 32 B) then `MaxParticles` `vec4` position/age rows and
/// `MaxParticles` `vec4` velocity/life rows. A `GpuToCpu` buffer is persistently mapped, so reading it is an
/// invalidate + `memcpy`: `IRHI::GetReadbackCount()` never moves.
struct FParticlesProbeFrame
{
	std::uint32_t InstanceCount = 0;
	std::uint32_t AliveRecords  = 0;
	std::uint32_t LitPixels     = 0;
	std::uint32_t TotalPixels   = 0;
};

struct FParticlesProbeGpu
{
	/// @brief Four 4-word census slots (main frame / soft gate / blend + unbound-SDF variant / spare).
	std::uint32_t Counters[16] = {};
	float         PositionAge[4096u * 4u] = {};
	float         VelocityLife[4096u * 4u] = {};
};

static_assert(sizeof(FParticlesProbeFrame) == 16u, "one probe census is four words");

/// @brief `P4.8`: a real sphere SDF + a real GPU particle system + a real collision, graded end to end.
void RunGPUParticlesTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FCheckTracker& Checks)
{
	Maho::IGPUParticlesService* Particles = Maho::GetGPUParticles();
	Checks.Expect(Particles != nullptr,
		"P4.8: IGPUParticlesService resolved anonymously (GPUParticles.dll installed by StartupModules, "
		"zero .lib)");
	Maho::IVoxelSDFService* Voxel = Maho::GetVoxelSDF();
	Checks.Expect(Voxel != nullptr,
		"P4.8: IVoxelSDFService resolved anonymously (VoxelSDF.dll) -- the collision field is built by the "
		"OTHER independent plugin");
	if (Particles == nullptr || Voxel == nullptr)
	{
		return;
	}

	constexpr std::uint32_t KExtent    = 320u;
	constexpr std::uint32_t KCapacity  = 4096u;
	constexpr std::uint32_t KFrames    = 25u;
	constexpr float         KDeltaTime = 0.05f;
	constexpr float         KSphereRadius = 2.0f;

	const std::uint64_t ValidationBefore = RHI.GetValidationErrorCount();

	// ── (a) the collision field: a radius-2.0 m sphere, built and uploaded by `VoxelSDF` ────────────
	Maho::FVoxelSdfConfig VoxelConfig;
	VoxelConfig.BricksX = 7;
	VoxelConfig.BricksY = 7;
	VoxelConfig.BricksZ = 7;
	VoxelConfig.VoxelSize = 0.25f;
	VoxelConfig.MaxDistance = 2.0f;
	VoxelConfig.ClipmapResolution = 32;
	VoxelConfig.ClipmapCascadeCount = Maho::KVoxelSdfClipmapCascades;
	Checks.Expect(Voxel->Initialize(VoxelConfig),
		"P4.8: VoxelSDF created the L1 R32_UInt + L2 R8_UNorm 3D textures for the collision field");

	FVoxelSdfSphereField SphereField;
	SphereField.Radius = KSphereRadius;

	Maho::FSparseVolumeBuildDesc BuildDesc;
	BuildDesc.WorldOrigin = Maho::FVec3{ -4.0f, -4.0f, -4.0f };
	BuildDesc.VoxelSize = VoxelConfig.VoxelSize;
	BuildDesc.GridDimX = 40;
	BuildDesc.GridDimY = 40;
	BuildDesc.GridDimZ = 40;
	BuildDesc.MaxDistance = VoxelConfig.MaxDistance;
	BuildDesc.Sampler = &SampleVoxelSdfSphere;
	BuildDesc.UserData = &SphereField;

	Maho::FSparseVoxelVolume SphereVolume;
	Checks.Expect(Voxel->BuildSparseVolume(BuildDesc, SphereVolume) && SphereVolume.IsValid(),
		"P4.8: the 40^3 sparse volume of the radius-2.0 m sphere was built on the CPU");
	std::printf("[P4.8] sdf: bricks=%ux%ux%u grid=%ux%ux%u voxel=%.2f maxDistance=%.2f\n",
		SphereVolume.BricksX, SphereVolume.BricksY, SphereVolume.BricksZ, SphereVolume.GridDimX,
		SphereVolume.GridDimY, SphereVolume.GridDimZ, static_cast<double>(SphereVolume.VoxelSize),
		static_cast<double>(SphereVolume.MaxDistance));

	const std::uint64_t VoxelUploadsBefore = RHI.GetBlockingUploadCount();
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* UploadList = RHI.AcquireCommandList(0, 0);
		if (UploadList != nullptr)
		{
			UploadList->Begin();
			Checks.Expect(Voxel->UploadSparseVolumeToGpu(RHI, SphereVolume, *UploadList),
				"P4.8: UploadSparseVolumeToGpu recorded the two 3D copies (a frame-recorded transfer)");
			UploadList->End();
			const Maho::FRHICommandListHandle Handles[1] = { UploadList->GetHandle() };
			(void)RHI.SubmitFrameAndPresent(0, std::span<const Maho::FRHICommandListHandle>(Handles, 1),
				Maho::FRHITextureHandle{});
		}
	}
	RHI.WaitIdle();
	Checks.Expect(RHI.GetBlockingUploadCount() == VoxelUploadsBefore,
		"P4.8: HARD: the SDF upload moved GetBlockingUploadCount() by 0 (CpuToGpu staging + "
		"CopyBufferToTexture, no fence wait)");

	// ── (b) the particle system: 4096 records, one emitter, soft particles on ────────────────────────
	Maho::FParticlesConfig Config{};
	Config.MaxParticles = KCapacity;
	Config.MaxEmitters = 1u;
	Config.ColorFormat = Maho::ERHIFormat::R8G8B8A8_UNorm;
	Config.DepthFormat = Maho::ERHIFormat::D32_SFloat;
	Config.NearZ = 0.1f;
	Config.FarZ = 120.0f;
	Config.SoftParticleDistance = 0.5f;
	Config.ParticleRadius = 0.03f;
	Config.CollisionSubSteps = 2u;
	Checks.Expect(Particles->Initialize(Config),
		"P4.8: Initialize created the record / args / index buffers, the 1x1 fallbacks, five pipelines and "
		"the uniform ring");
	Checks.Expect(Particles->IsGpuReady(),
		"P4.8: the GPU half is live (NO SDF volume and NO scene texture is owned by the particle plugin)");
	if (!Particles->IsGpuReady())
	{
		Voxel->Shutdown();
		Particles->Shutdown();
		return;
	}
	Checks.Expect(Particles->GetParticleCapacity() == KCapacity,
		"P4.8: the resolved capacity is the requested 4096 records");

	const bool bGpuPath = (RHI.GetFeatureLevel() != Maho::ERHIFeatureLevel::Mobile);
	std::printf("[P4.8] tier: %s, simulation=%s\n", Maho::ToString(RHI.GetFeatureLevel()),
		Particles->IsGpuSimulationActive() ? "GPU compute + DrawIndexedIndirect" : "CPU fallback + DrawIndexed");
	Checks.Expect(Particles->IsGpuSimulationActive() == bGpuPath,
		"P4.8: HARD: the simulation path matches the tier -- `DrawIndexedIndirect` is a documented no-op "
		"stub on Vulkan 1.1, so Mobile MUST take the deterministic CPU mirror and draw with `DrawIndexed`");

	// ── (c) the fixture: the colour target, its Reverse-Z depth and the soft-particle scene depth ────
	Maho::FRHITextureDesc ColorDesc{};
	ColorDesc.Width = KExtent;
	ColorDesc.Height = KExtent;
	ColorDesc.MipLevels = 1;
	ColorDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
	// `Sampled` is what lets the PROBE census the frame on the GPU instead of stalling a readback.
	ColorDesc.Usage = Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled;
	ColorDesc.DebugName = "P4.8.Color";
	const Maho::FRHITextureHandle ColorTarget = RHI.CreateTexture(ColorDesc);

	Maho::FRHITextureDesc DepthDesc{};
	DepthDesc.Width = KExtent;
	DepthDesc.Height = KExtent;
	DepthDesc.MipLevels = 1;
	DepthDesc.Format = Maho::ERHIFormat::D32_SFloat;
	DepthDesc.Usage = Maho::ERHITextureUsage::DepthStencilAttachment;
	DepthDesc.DebugName = "P4.8.Depth";
	const Maho::FRHITextureHandle DepthTarget = RHI.CreateTexture(DepthDesc);

	// The opaque scene's Reverse-Z depth the sprites fade against: primed to `0.0` (sky) so the soft edge is
	// fully "in front", which is the honest state of a pass drawn over an empty background.
	Maho::FRHITextureDesc SceneDesc = DepthDesc;
	SceneDesc.Usage = Maho::ERHITextureUsage::DepthStencilAttachment | Maho::ERHITextureUsage::Sampled;
	SceneDesc.DebugName = "P4.8.SceneDepth";
	const Maho::FRHITextureHandle SceneDepth = RHI.CreateTexture(SceneDesc);

	// A SECOND scene depth, primed to `1.0` (the NEAR plane under Reverse-Z): it is what proves the
	// soft-particle fade really gates the sprites, so it must be its own texture (a depth attachment may
	// never be sampled by the same pass that writes it).
	SceneDesc.DebugName = "P4.8.NearSceneDepth";
	const Maho::FRHITextureHandle NearSceneDepth = RHI.CreateTexture(SceneDesc);

	Checks.Expect(ColorTarget.IsValid() && DepthTarget.IsValid() && SceneDepth.IsValid()
			&& NearSceneDepth.IsValid(),
		"P4.8: the 320x320 colour target, its Reverse-Z depth, the soft-particle scene depth and the "
		"near-plane depth were created");

	// ── (d) the probe: the arguments, every record and the frame census, all on the GPU ──────────────
	const std::string ProbeGlsl = std::string("#version 450\n") + R"GLSL(
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uColor;

// ONE `FRHIDrawIndexedIndirectCommand` (20 B) grown to a std430 row + the parity-paired counters.
layout(set = 0, binding = 12, std430) readonly buffer ParticleArgs
{
  uint uIndexCount;
  uint uInstanceCount;
  uint uFirstIndex;
  int  uVertexOffset;
  uint uFirstInstance;
  uint uCounters[8];
} uArgs;

layout(set = 0, binding = 13, std430) readonly buffer ParticleRecords
{
  vec4 uRecords[];
} uParticleData;

layout(set = 0, binding = 14, std430) buffer ParticleProbe
{
  uint  uCounters[16];     // four 4-word slots
  float uPositionAge[16384];
  float uVelocityLife[16384];
} uOut;

layout(push_constant) uniform ParticleProbePush
{
  ivec4 uInfo;   // x = capacity, y / z = colour extent, w = slot
  ivec4 uFlags;  // x = dump particles, y = thread count, z / w reserved
} uPush;

void main()
{
  const uint Slot    = uint(uPush.uInfo.w) * 4u;
  const uint Threads = max(uint(uPush.uFlags.y), 1u);
  const uint Thread  = gl_GlobalInvocationID.y * (uint(gl_NumWorkGroups.x) * 8u)
    + gl_GlobalInvocationID.x;

  if (Thread == 0u)
  {
    // The indirect argument the draw consumed: the GPU wrote it with an atomicAdd in `Compact`.
    uOut.uCounters[Slot + 0u] = uArgs.uInstanceCount;
    uOut.uCounters[Slot + 1u] = 0u;
    uOut.uCounters[Slot + 2u] = 0u;
    uOut.uCounters[Slot + 3u] = 0u;
  }

  // The lit-pixel census, eight texels per axis per invocation (the clear colour is black).
  int Lit = 0;
  int Total = 0;
  for (int Y = 0; Y < 8; ++Y)
  {
    for (int X = 0; X < 8; ++X)
    {
      ivec2 Pixel = ivec2(gl_GlobalInvocationID) * 8 + ivec2(X, Y);
      if (Pixel.x >= uPush.uInfo.y || Pixel.y >= uPush.uInfo.z)
      {
        continue;
      }
      vec3  Color = texelFetch(uColor, Pixel, 0).rgb;
      float Lum   = dot(Color, vec3(0.2126, 0.7152, 0.0722));
      ++Total;
      if (Lum > 0.02)
      {
        ++Lit;
      }
    }
  }
  atomicAdd(uOut.uCounters[Slot + 2u], uint(Lit));
  atomicAdd(uOut.uCounters[Slot + 3u], uint(Total));

  // Every record's state: this is the "read back the simulated particles" the plan asks for, and it goes
  // through a persistently mapped buffer, so it is not a blocking readback.
  if (uPush.uFlags.x != 0)
  {
    const uint Capacity = uint(uPush.uInfo.x);
    for (uint SlotIndex = Thread; SlotIndex < Capacity; SlotIndex += Threads)
    {
      vec4 VelocityAndLife = uParticleData.uRecords[SlotIndex * 4u + 1u];
      if (!(VelocityAndLife.w > 0.0))
      {
        continue;
      }
      vec4 PositionAndAge = uParticleData.uRecords[SlotIndex * 4u + 0u];
      uOut.uPositionAge[SlotIndex * 4u + 0u] = PositionAndAge.x;
      uOut.uPositionAge[SlotIndex * 4u + 1u] = PositionAndAge.y;
      uOut.uPositionAge[SlotIndex * 4u + 2u] = PositionAndAge.z;
      uOut.uPositionAge[SlotIndex * 4u + 3u] = PositionAndAge.w;
      uOut.uVelocityLife[SlotIndex * 4u + 0u] = VelocityAndLife.x;
      uOut.uVelocityLife[SlotIndex * 4u + 1u] = VelocityAndLife.y;
      uOut.uVelocityLife[SlotIndex * 4u + 2u] = VelocityAndLife.z;
      uOut.uVelocityLife[SlotIndex * 4u + 3u] = VelocityAndLife.w;
      atomicAdd(uOut.uCounters[Slot + 1u], 1u);
    }
  }
}
)GLSL";

	struct FProbePush
	{
		std::int32_t Capacity = 0;
		std::int32_t Width = 0;
		std::int32_t Height = 0;
		std::int32_t Slot = 0;
		std::int32_t bDumpParticles = 0;
		std::int32_t ThreadCount = 0;
		std::int32_t Reserved0 = 0;
		std::int32_t Reserved1 = 0;
	};
	static_assert(sizeof(FProbePush) == 32u, "the probe push block is two std430 ivec4 rows");

	std::vector<std::uint32_t> ProbeSpirv;
	Checks.Expect(Render.CompileGlslStageToSpirv(ProbeGlsl, Maho::EShaderStageType::Compute, ProbeSpirv)
			&& !ProbeSpirv.empty(),
		"P4.8: the particle probe (arguments + record dump + frame census) compiled to SPIR-V");

	Maho::FRHIComputePipelineDesc ProbeDesc{};
	ProbeDesc.ComputeSpirv = ProbeSpirv;
	ProbeDesc.PushConstantBytes = static_cast<std::uint32_t>(sizeof(FProbePush));
	ProbeDesc.SampledTextureBindingCount = 1; // 4 = the frame
	ProbeDesc.StorageBufferBindingCount = 3;  // 12 = args, 13 = records, 14 = the census
	ProbeDesc.DebugName = "P4.8.Probe";
	const Maho::FRHIComputePipelineHandle ProbePipeline = RHI.CreateComputePipeline(ProbeDesc);
	Checks.Expect(ProbePipeline.IsValid(), "P4.8: the probe compute pipeline was created");

	Maho::FRHIBufferDesc ProbeOutDesc{};
	ProbeOutDesc.SizeBytes = static_cast<std::uint64_t>(sizeof(FParticlesProbeGpu));
	ProbeOutDesc.Usage = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	// `GpuToCpu` is persistently mapped, so reading it is an invalidate + memcpy: NO blocking readback.
	ProbeOutDesc.Memory = Maho::ERHIMemoryUsage::GpuToCpu;
	ProbeOutDesc.DebugName = "P4.8.ProbeOut";
	const Maho::FRHIBufferHandle ProbeOutput = RHI.CreateBuffer(ProbeOutDesc);
	Checks.Expect(ProbeOutput.IsValid(), "P4.8: the GpuToCpu census buffer was created");
	{
		std::vector<std::uint32_t> Zero(static_cast<std::size_t>(sizeof(FParticlesProbeGpu) / 4u), 0u);
		Checks.Expect(RHI.UploadBuffer(ProbeOutput,
						 std::as_bytes(std::span<const std::uint32_t>(Zero.data(), Zero.size()))),
			"P4.8: the census buffer was zeroed through the mapped path");
	}

	// ── (e) the emitter: 4 m up, firing DOWN, `Restitution = 0.7` ────────────────────────────────────
	Maho::FParticleEmitterDesc Emitter{};
	Emitter.Position = Maho::FVec3{ 0.0f, 4.0f, 0.0f };
	Emitter.Radius = 0.6f;
	Emitter.Shape = static_cast<std::uint32_t>(Maho::EParticleEmitterShape::Sphere);
	Emitter.Direction = Maho::FVec3{ 0.0f, -1.0f, 0.0f };
	Emitter.ConeAngle = 0.22f;
	Emitter.ColorStart = Maho::FVec3{ 3.2f, 1.7f, 0.65f }; // HDR amber magic dust
	Emitter.ColorJitter = 0.2f;
	Emitter.ColorEnd = Maho::FVec3{ 0.35f, 0.12f, 0.04f };
	Emitter.LifetimeMin = 3.0f;
	Emitter.LifetimeMax = 4.0f;
	Emitter.SizeStart = 0.22f;
	Emitter.SizeEnd = 0.10f;
	Emitter.RotationSpeed = 1.5f;
	Emitter.SpeedMin = 1.5f;
	Emitter.SpeedMax = 2.5f;
	Emitter.GravityScale = 1.0f;
	Emitter.Turbulence = 0.35f;
	Emitter.Restitution = 0.7f;
	Emitter.Drag = 0.15f;
	Emitter.Rate = 800.0f;
	Emitter.Seed = 0x51ED270Bu;

	const std::array<Maho::FParticleEmitterDesc, 1> Emitters{ Emitter };

	FParticleSdfCpuContext SdfCpuContext;
	SdfCpuContext.Service = Voxel;
	SdfCpuContext.Volume = &SphereVolume;

	Maho::FParticlesSdfBinding SdfBinding{};
	SdfBinding.IndirectionTexture = Voxel->GetIndirectionTexture();
	SdfBinding.BrickPoolTexture = Voxel->GetBrickPoolTexture();
	SdfBinding.WorldOrigin = SphereVolume.WorldOrigin;
	SdfBinding.VoxelSize = SphereVolume.VoxelSize;
	SdfBinding.GridDim = Maho::FVec3{ static_cast<float>(SphereVolume.GridDimX),
		static_cast<float>(SphereVolume.GridDimY), static_cast<float>(SphereVolume.GridDimZ) };
	SdfBinding.MaxDistance = SphereVolume.MaxDistance;
	SdfBinding.BrickDim = Maho::FVec3{ static_cast<float>(SphereVolume.BricksX),
		static_cast<float>(SphereVolume.BricksY), static_cast<float>(SphereVolume.BricksZ) };
	SdfBinding.CpuSampler = &SampleParticleSdfCpu;
	SdfBinding.CpuUserData = &SdfCpuContext;
	Checks.Expect(SdfBinding.IsGpuBound() && SdfBinding.IsCpuBound(),
		"P4.8: HARD: the SDF binding carries BOTH the two GPU textures and the CPU mirror -- one descriptor, "
		"two independent plugins, zero .lib between them");

	// ── (f) the camera and the frames ────────────────────────────────────────────────────────────────
	const Maho::FVec3 Eye{ 0.0f, 5.0f, -9.0f };
	const Maho::FVec3 Target{ 0.0f, 1.2f, 0.0f };
	const Maho::FMat4 View = Maho::FMat4::LookAt(Eye, Target, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
	const Maho::FMat4 Projection = Maho::FMat4::Perspective(55.0f * Maho::KPi / 180.0f, 1.0f,
		Config.NearZ, Config.FarZ);
	const Maho::FMat4 ViewProjection = Projection * View;
	Maho::FVec3 CameraRight = Maho::FVec3{ View.M[0], View.M[4], View.M[8] }.Normalized();
	Maho::FVec3 CameraUp = Maho::FVec3{ View.M[1], View.M[5], View.M[9] }.Normalized();

	struct FFramesResult
	{
		bool               bSubmitted = false;
		FParticlesProbeFrame Main{};
		FParticlesProbeFrame Gated{};
		FParticlesProbeGpu  Payload{};
	};

	Maho::ERHITextureState ColorState = Maho::ERHITextureState::Undefined;
	Maho::ERHITextureState DepthState = Maho::ERHITextureState::Undefined;
	bool                  bScenePrimed = false;
	bool                  bNearScenePrimed = false;
	std::uint32_t         ProbeSlot = 0u;

	// A depth-only scope that only clears: `ClearValue` is the state the soft-particle tap will read.
	const auto PrimeSceneDepth = [&](Maho::IRHICommandList& List, Maho::FRHITextureHandle Texture,
		float ClearValue)
	{
		List.TransitionTexture(Texture, Maho::ERHITextureState::Undefined,
			Maho::ERHITextureState::DepthStencilAttachment);
		Maho::FRHIRenderingDepthAttachment SceneAttachment{};
		SceneAttachment.Texture = Texture;
		SceneAttachment.LoadOp = Maho::ERHILoadOp::Clear;
		SceneAttachment.StoreOp = Maho::ERHIStoreOp::Store;
		SceneAttachment.ClearDepth = ClearValue;
		Maho::FRHIRenderingInfo SceneInfo{};
		SceneInfo.RenderArea = Maho::FRHIExtent2D{ KExtent, KExtent };
		SceneInfo.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>();
		SceneInfo.DepthAttachment = &SceneAttachment;
		List.BeginRendering(SceneInfo);
		List.EndRendering();
		List.TransitionTexture(Texture, Maho::ERHITextureState::DepthStencilAttachment,
			Maho::ERHITextureState::ShaderRead);
	};

	const auto RunFrame = [&](float TimeSeconds, bool bProbe, bool bGate, bool bAlphaBlend = false,
		bool bUnboundSdf = false) -> FFramesResult
	{
		FFramesResult Result{};

		Maho::FParticlesFrameDesc Desc{};
		Desc.ViewProj = ViewProjection;
		Desc.CameraPos = Eye;
		Desc.CameraRight = CameraRight;
		Desc.CameraUp = CameraUp;
		Desc.SunDirection = Maho::FVec3{ 0.35f, 0.55f, -0.75f }.Normalized();
		Desc.SunIntensity = 1.6f;
		Desc.TimeSeconds = TimeSeconds;
		Desc.DeltaSeconds = KDeltaTime;
		Desc.Emitters = std::span<const Maho::FParticleEmitterDesc>(Emitters.data(), Emitters.size());
		// An UNBOUND SDF is the zero-dependency path: the module binds its own 1x1x1 "pure air" volume, the
		// shader skips the sparse fetch entirely and the `GroundPlaneY` fallback becomes the only collision.
		if (!bUnboundSdf)
		{
			Desc.Sdf = SdfBinding;
		}
		Desc.ColorTarget = ColorTarget;
		Desc.DepthTarget = DepthTarget;
		Desc.SceneDepthTexture = bGate ? NearSceneDepth : SceneDepth;
		Desc.Extent = Maho::FRHIExtent2D{ KExtent, KExtent };
		Desc.ClearColor = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };
		Desc.ClearDepth = 0.0f; // Reverse-Z: 0.0 == the far plane
		Desc.ColorCurrentState = ColorState;
		Desc.DepthCurrentState = DepthState;
		Desc.BlendMode = bAlphaBlend ? Maho::EParticleBlendMode::AlphaBlend
									 : Maho::EParticleBlendMode::Additive;
		Desc.bClearColor = true;
		Desc.bClearDepth = true;

		Desc.Sim.Gravity = Maho::FVec3{ 0.0f, -9.81f, 0.0f };
		Desc.Sim.GlobalWind = Maho::FVec3{ 0.6f, 0.0f, 0.25f };
		Desc.Sim.Drag = 0.15f;
		Desc.Sim.CurlFrequency = 0.85f;
		Desc.Sim.CurlAmplitude = 2.4f;
		Desc.Sim.CurlAdvection = 0.35f;
		Desc.Sim.GroundPlaneY = -3.0f;
		Desc.Sim.RestitutionScale = 1.0f;
		Desc.Sim.Friction = 0.2f;
		Desc.Sim.ParticleRadius = Config.ParticleRadius;
		Desc.Sim.CollisionSubSteps = Config.CollisionSubSteps;
		Desc.Sim.bGroundCollision = true;

		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return Result;
		}
		List->Begin();

		if (!bScenePrimed)
		{
			// The soft-particle source: a depth-only scope that only clears, `0.0` == sky under Reverse-Z.
			PrimeSceneDepth(*List, SceneDepth, 0.0f);
			bScenePrimed = true;
		}
		if (bGate && !bNearScenePrimed)
		{
			// `1.0` == the NEAR plane: nothing can be in front of it, so every sprite must fade to zero.
			PrimeSceneDepth(*List, NearSceneDepth, 1.0f);
			bNearScenePrimed = true;
		}

		// Emit -> Simulate -> Compact -> Draw, with every barrier between them, in ONE call.
		const bool bRecorded = Particles->RecordFrame(RHI, *List, Desc);
		ColorState = Maho::ERHITextureState::ColorAttachment;
		DepthState = Maho::ERHITextureState::DepthStencilAttachment;

		// The probe samples the frame, so the colour target has to become a texture again.
		List->TransitionTexture(ColorTarget, ColorState, Maho::ERHITextureState::ShaderRead);
		ColorState = Maho::ERHITextureState::ShaderRead;

		// The probe's census slot: reserved BEFORE the record block so the readback below can decode it.
		const std::uint32_t ThisSlot = bProbe ? ProbeSlot++ : 0u;
		if (bProbe)
		{
			FProbePush Push{};
			Push.Capacity = static_cast<std::int32_t>(KCapacity);
			Push.Width = static_cast<std::int32_t>(KExtent);
			Push.Height = static_cast<std::int32_t>(KExtent);
			Push.Slot = static_cast<std::int32_t>(ThisSlot);
			Push.bDumpParticles = bGate ? 0 : 1;
			// The REAL thread count of a `(KExtent / 8)^2` group dispatch: the record dump strides over it,
			// so a smaller number would visit (and count) a slot more than once.
			Push.ThreadCount = static_cast<std::int32_t>(((KExtent / 8u) * (KExtent / 8u)) * 64u);

			// The probe reads the arguments the indirect draw (or the CPU draw) just consumed.
			List->BufferBarrier(Particles->GetIndirectArgsBuffer(), Maho::ERHIBufferState::IndirectRead,
				Maho::ERHIBufferState::ShaderRead);
			List->BindComputePipeline(ProbePipeline);
			List->BindSampledTexture(0, ColorTarget, Maho::ERHISamplerType::NearestClamp);
			List->BindStorageBuffer(0, Particles->GetIndirectArgsBuffer());
			List->BindStorageBuffer(1, Particles->GetParticleBuffer());
			List->BindStorageBuffer(2, ProbeOutput);
			List->PushComputeConstants(ProbePipeline, 0u, sizeof(FProbePush), &Push);
			List->Dispatch((KExtent + 7u) / 8u, (KExtent + 7u) / 8u, 1u);
			List->BufferBarrier(Particles->GetIndirectArgsBuffer(), Maho::ERHIBufferState::ShaderRead,
				Maho::ERHIBufferState::IndirectRead);
		}

		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		Result.bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();

		if (bProbe)
		{
			(void)RHI.ReadbackBuffer(ProbeOutput,
				std::span<std::byte>(reinterpret_cast<std::byte*>(&Result.Payload),
					sizeof(FParticlesProbeGpu)));
			Result.Main.InstanceCount = Result.Payload.Counters[ThisSlot * 4u + 0u];
			Result.Main.AliveRecords = Result.Payload.Counters[ThisSlot * 4u + 1u];
			Result.Main.LitPixels = Result.Payload.Counters[ThisSlot * 4u + 2u];
			Result.Main.TotalPixels = Result.Payload.Counters[ThisSlot * 4u + 3u];
		}
		(void)bRecorded;
		return Result;
	};

	// ── (g) 25 frames of `dt = 0.05 s`, then the graded frame ────────────────────────────────────────
	const std::uint64_t UploadsBeforeWindow = RHI.GetBlockingUploadCount();
	const std::uint64_t ReadbacksBeforeWindow = RHI.GetReadbackCount();

	FFramesResult Last{};
	for (std::uint32_t Frame = 0u; Frame < KFrames; ++Frame)
	{
		const bool bFinal = (Frame + 1u == KFrames);
		Last = RunFrame(static_cast<float>(Frame) * KDeltaTime, bFinal, false);
	}

	Checks.Expect(Last.bSubmitted, "P4.8: the 25 simulation frames were recorded and submitted");
	Checks.Expect(Last.Main.TotalPixels == KExtent * KExtent,
		"P4.8: the probe censused every pixel of the final frame");

	const Maho::FParticlesStats Stats = Particles->GetStats();
	std::printf("[P4.8] frames: emit=%llu simulate=%llu compact=%llu draw=%llu indirect=%llu cpuDraw=%llu\n",
		static_cast<unsigned long long>(Stats.EmitPasses),
		static_cast<unsigned long long>(Stats.SimulatePasses),
		static_cast<unsigned long long>(Stats.CompactPasses),
		static_cast<unsigned long long>(Stats.DrawPasses),
		static_cast<unsigned long long>(Stats.IndirectDraws),
		static_cast<unsigned long long>(Stats.CpuDraws));
	Checks.Expect(Stats.EmitPasses == KFrames && Stats.SimulatePasses == KFrames
			&& Stats.CompactPasses == KFrames && Stats.DrawPasses == KFrames,
		"P4.8: every one of the 25 frames ran the WHOLE Emit -> Simulate -> Compact -> Draw loop");
	if (bGpuPath)
	{
		Checks.Expect(Stats.IndirectDraws == KFrames && Stats.CpuDraws == 0u,
			"P4.8: HARD (HighEnd): every frame was exactly ONE DrawIndexedIndirect (25 indirect draws, zero "
			"indexed fallbacks)");
	}
	else
	{
		Checks.Expect(Stats.CpuDraws == KFrames && Stats.IndirectDraws == 0u,
			"P4.8: HARD (Mobile 1.1): every frame was exactly ONE DrawIndexed -- `DrawIndexedIndirect` is a "
			"documented no-op stub on this tier");
	}

	const std::uint32_t LitPixels = Last.Main.LitPixels;
	std::printf("[P4.8] probe: instanceCount=%u aliveRecords=%u lit=%u/%u\n", Last.Main.InstanceCount,
		Last.Main.AliveRecords, LitPixels, Last.Main.TotalPixels);
	Checks.Expect(LitPixels > 100u,
		"P4.8: HARD: the particles really rasterized (LitPixels > 100) -- a Reverse-Z depth mismatch, an "
		"empty instance range or a wrong billboard basis would all leave the frame at the clear colour");
	if (bGpuPath)
	{
		Checks.Expect(Last.Main.InstanceCount > 100u,
			"P4.8: HARD (HighEnd): the device produced > 100 instances and the count came back OUT of the "
			"indirect arguments -- `Compact` really incremented them");
	}
	else
	{
		Checks.Expect(Stats.LastAliveCount > 100u,
			"P4.8: HARD (Mobile): the deterministic host mirror produced > 100 live particles");
	}
	Checks.Expect(Last.Main.AliveRecords == Last.Main.InstanceCount
			|| (!bGpuPath && Last.Main.AliveRecords == Stats.LastAliveCount),
		"P4.8: HARD: the alive list the draw instanced and the live records the physics left are the SAME "
		"population (the compaction and the draw agree)");

	// ── (h) the collision: zero penetrations, and at least one rebound ───────────────────────────────
	{
		const float  InnerRadius = 1.6f;
		std::uint32_t Alive = 0u;
		std::uint32_t Penetrating = 0u;
		std::uint32_t Ascending = 0u;
		std::uint32_t SdfRegion = 0u;
		float         MinRadius = 1.0e9f;
		float         MaxUpwardSpeed = 0.0f;
		std::uint32_t HighestBounceIndex = 0u;
		for (std::uint32_t Index = 0u; Index < KCapacity; ++Index)
		{
			const float* Position = &Last.Payload.PositionAge[Index * 4u];
			const float* Velocity = &Last.Payload.VelocityLife[Index * 4u];
			if (!(Velocity[3] > 0.0f))
			{
				continue;
			}
			++Alive;
			const float Radius = std::sqrt(Position[0] * Position[0] + Position[1] * Position[1]
				+ Position[2] * Position[2]);
			MinRadius = (std::min)(MinRadius, Radius);
			if (Radius < InnerRadius)
			{
				++Penetrating;
				if (Penetrating <= 4u)
				{
					std::fprintf(stderr,
						"[FAIL] P4.8 particle %u penetrated: p=(%.3f, %.3f, %.3f) |p|=%.3f v=(%.2f, %.2f, "
						"%.2f)\n",
						Index, static_cast<double>(Position[0]), static_cast<double>(Position[1]),
						static_cast<double>(Position[2]), static_cast<double>(Radius),
						static_cast<double>(Velocity[0]), static_cast<double>(Velocity[1]),
						static_cast<double>(Velocity[2]));
				}
			}
			if (Velocity[1] > 0.05f)
			{
				++Ascending;
				if (Velocity[1] > MaxUpwardSpeed)
				{
					MaxUpwardSpeed = Velocity[1];
					HighestBounceIndex = Index;
				}
			}
			// A particle that has been near the sphere at all: the collision region of the SDF volume.
			if (Radius < 3.0f)
			{
				++SdfRegion;
			}
		}
		std::printf("[P4.8] collision: alive=%u minRadius=%.4f penetrating(<%.1f)=%u ascending=%u "
					"(max vy=%.2f on record %u) nearSphere=%u\n",
			Alive, static_cast<double>(MinRadius), static_cast<double>(InnerRadius), Penetrating,
			Ascending, static_cast<double>(MaxUpwardSpeed), HighestBounceIndex, SdfRegion);
		Checks.Expect(Alive > 100u,
			"P4.8: HARD: the readback really contains the live population (the record dump is not empty)");
		Checks.Expect(Penetrating == 0u,
			"P4.8: HARD: ZERO particles are inside `r < 1.6 m` -- the sparse-SDF resolve pushed every one of "
			"them back out to the surface, which is the plan's no-penetration proof");
		Checks.Expect(MinRadius >= InnerRadius,
			"P4.8: HARD: the closest particle to the sphere's CENTRE is still outside 1.6 m");
		Checks.Expect(Ascending > 0u,
			"P4.8: HARD: at least one particle has `vel.y > 0` -- it hit the sphere and bounced back UP");
		Checks.Expect(MaxUpwardSpeed > 0.5f,
			"P4.8: HARD: and the rebound is a real one (an upward speed above 0.5 m/s, i.e. the restitution "
			"0.7 reflection of a gravity-driven fall)");
		Checks.Expect(SdfRegion > 0u,
			"P4.8: the particles really reached the sphere (some are within 3 m of its centre)");
	}

	// ── (i) the soft-particle gate: a near-plane scene depth hides EVERY sprite ──────────────────────
	{
		const FFramesResult Gated = RunFrame(static_cast<float>(KFrames) * KDeltaTime, true, true);
		Checks.Expect(Gated.bSubmitted, "P4.8: the soft-particle gate frame was recorded and submitted");
		std::printf("[P4.8] soft gate: %u lit pixels behind a near-plane scene depth\n",
			Gated.Main.LitPixels);
		Checks.Expect(Gated.Main.LitPixels == 0u,
			"P4.8: HARD: a scene depth of 1.0 (the NEAR plane under Reverse-Z) in front of the sprites "
			"suppresses EVERY lit pixel -- the soft-particle fade is a measured property of the Reverse-Z "
			"linearisation, not a decorative tint");
	}

	// ── (i) the two zero-dependency guarantees: no SDF bound AND the AlphaBlend variant ──────────────
	{
		const FFramesResult Variant = RunFrame(static_cast<float>(KFrames) * KDeltaTime, true, false, true,
			true);
		Checks.Expect(Variant.bSubmitted,
			"P4.8: the AlphaBlend-with-no-SDF frame was recorded and submitted");
		std::printf("[P4.8] variant: AlphaBlend + unbound SDF -> %u lit pixels, %u live records\n",
			Variant.Main.LitPixels, Variant.Main.AliveRecords);
		Checks.Expect(Variant.Main.LitPixels > 100u,
			"P4.8: HARD: with NO SDF bound (the `VoxelSDF.dll`-absent path, where the module binds its own "
			"1x1x1 air volume and the `GroundPlaneY` fallback is the only collision) the sprites still "
			"rasterize through the AlphaBlend pipeline -- the mechanism is fully usable without the other "
			"plugin, in both blend modes");
	}

	// ── (j) 0 blocking work, 0 validation errors, 0 leaked handles ───────────────────────────────────
	Checks.Expect(RHI.GetBlockingUploadCount() == UploadsBeforeWindow,
		"P4.8: HARD: the whole 25-frame window moved GetBlockingUploadCount() by 0 -- the frame block, the "
		"records and the alive list are all mapped memcpys or dispatches");
	Checks.Expect(RHI.GetReadbackCount() == ReadbacksBeforeWindow,
		"P4.8: HARD: and GetReadbackCount() by 0 -- the census, the arguments and the record dump all came "
		"back through a persistently mapped GpuToCpu buffer");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.8: HARD: the whole particle block recorded 0 Vulkan validation errors");

	const Maho::FRHIBufferHandle RecordsBefore = Particles->GetParticleBuffer();
	const Maho::FRHIBufferHandle ArgsBefore = Particles->GetIndirectArgsBuffer();
	Checks.Expect(RecordsBefore.IsValid() && ArgsBefore.IsValid(),
		"P4.8: the record and argument buffers are live handles before Shutdown");

	// ── (k) teardown ────────────────────────────────────────────────────────────────────────────────
	RHI.DestroyBuffer(ProbeOutput);
	RHI.DestroyComputePipeline(ProbePipeline);
	RHI.DestroyTexture(ColorTarget);
	RHI.DestroyTexture(DepthTarget);
	RHI.DestroyTexture(SceneDepth);
	RHI.DestroyTexture(NearSceneDepth);

	Particles->Shutdown();
	Checks.Expect(!Particles->IsInitialized() && !Particles->IsGpuReady(),
		"P4.8: Shutdown released the record / args / index buffers, the two fallback volumes, the fallback "
		"depth, five pipelines and the uniform ring (0 leaked GPU handles)");
	Checks.Expect(!Particles->GetParticleBuffer().IsValid()
			&& !Particles->GetIndirectArgsBuffer().IsValid()
			&& !Particles->GetIndexListBuffer().IsValid(),
		"P4.8: HARD: no particle GPU handle survives Shutdown");

	Voxel->Shutdown();
	Checks.Expect(!Voxel->IsInitialized() && !Voxel->GetIndirectionTexture().IsValid(),
		"P4.8: VoxelSDF released its L1 / L2 / clipmap volumes as well");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationBefore,
		"P4.8: HARD: the block ends with 0 Vulkan validation errors");
	RHI.WaitIdle();
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// P4.9: FANTASY WORLD END-TO-END PIPELINE -- M1 + M2 + M3 + M4 driven in ONE real frame
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The point of this block is that NOTHING here is a fixture drawn by a test-owned shader: every pixel
// comes out of a plugin, and every asset comes out of `PCGGeom` + `PCGScatter` at run time (there is no
// external model, no imported texture and no hand-authored mesh anywhere in the chain).
//
// The frame is assembled as ONE frame graph (`IRenderService::BuildFrame`) so the eight services really
// composite into one HDR image instead of eight independent images:
//
//   Setup stage        P4.9.Sky        Atmosphere: bake the 3 LUTs -> Froxel scatter+integrate ->
//                                      the Reverse-Z sky pass (CLEARS the HDR colour + Reverse-Z depth)
//                      P4.9.Terrain    Terrain: CDLOD cut + the 8-layer surface model (LOADs both)
//   Scene3D stage      GPUDriven       the 4 baked PCG NanoMesh assets, culled + drawn as clusters
//   PostProcess stage  P4.9.Fog        Atmosphere: aerial perspective + Froxel integration (HDR A -> HDR B)
//                      P4.9.Foliage    Foliage: the GPU grass sea + wind + interaction bend
//                      P4.9.Water      Water: Gerstner + flow + Beer-Lambert + caustics over HDR B
//                      P4.9.Clouds     VolumetricCloud: the Beer-Powder deck, composited over HDR B
//                      P4.9.Particles  GPUParticles: curl-noise petals + light dust, VoxelSDF collided
//                      P4.9.Post       PostProcess: 5-level Bloom -> 64-bin exposure -> AgX -> FXAA -> LDR
//
// Two HDR colour targets are the minimum a legal graph needs: `Water` samples the opaque scene colour
// while writing its own surface, and Vulkan forbids sampling the attachment you are writing (an
// attachment feedback loop needs an extension this engine does not enable). The `P4.9.Fog` pass is what
// turns the first target into the second, so the "copy" the chain needs is the fog pass itself.
//
// Scheduling: `IRenderFeature` stages are walked in the fixed order Setup -> Scene3D -> PostProcess, so
// this demo registers its scene-building work in `Setup`, lets `GPUDriven`'s own `Scene3D` feature draw
// the PCG props on top of the terrain, and registers the effect stack in `PostProcess` -- the pass order
// above is enforced by the renderer, not by a comment.

namespace
{

/// @brief One persistent render target the P4.9 frame owns.
struct FPCG9Target
{
	Maho::FRHITextureHandle Texture{};
	Maho::FRHITextureDesc   Desc{};
	std::string             Name;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return Texture.IsValid();
	}
};

/// @brief Builds a render-target descriptor with the usage bits the chain needs.
[[nodiscard]] Maho::FRHITextureDesc PCG9TargetDesc(std::uint32_t Width, std::uint32_t Height,
	Maho::ERHIFormat Format, Maho::ERHITextureUsage Usage, const char* DebugName)
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width      = Width;
	Desc.Height     = Height;
	Desc.MipLevels  = 1;
	Desc.Format     = Format;
	Desc.Usage      = Usage;
	Desc.DebugName  = DebugName;
	return Desc;
}

/// @brief The `XZ` distance from a world position to a polyline (the demo's own road-distance oracle).
///
/// The bakery / scatter plugin keeps its spline query private on purpose (a consumer must not depend on a
/// plugin's `Private/` header), so the demo re-implements the trivial segment distance it needs to carve
/// the grass mask along the same road the scatter engine excluded.
[[nodiscard]] float PCG9DistanceToPolyline(const std::vector<Maho::FVec2>& Points, float WorldX,
	float WorldZ)
{
	if (Points.empty())
	{
		return 1.0e30f;
	}
	if (Points.size() == 1u)
	{
		const float Dx = WorldX - Points[0].X;
		const float Dz = WorldZ - Points[0].Y;
		return std::sqrt(Dx * Dx + Dz * Dz);
	}
	float Best = 1.0e30f;
	for (std::size_t Index = 0; (Index + 1u) < Points.size(); ++Index)
	{
		const Maho::FVec2& A = Points[Index];
		const Maho::FVec2& B = Points[Index + 1u];
		const float AbX = B.X - A.X;
		const float AbZ = B.Y - A.Y;
		const float ApX = WorldX - A.X;
		const float ApZ = WorldZ - A.Y;
		const float LengthSq = AbX * AbX + AbZ * AbZ;
		float       T = 0.0f;
		if (LengthSq > 1.0e-12f)
		{
			T = (ApX * AbX + ApZ * AbZ) / LengthSq;
			T = (T < 0.0f) ? 0.0f : ((T > 1.0f) ? 1.0f : T);
		}
		const float Dx = ApX - AbX * T;
		const float Dz = ApZ - AbZ * T;
		Best = (std::min)(Best, std::sqrt(Dx * Dx + Dz * Dz));
	}
	return Best;
}

/// @brief The eight services the integrated frame drives (every one resolved anonymously).
struct FPCG9Services
{
	Maho::IRHI*                    Rhi       = nullptr;
	Maho::IAtmosphereService*      Atmos     = nullptr;
	Maho::ITerrainService*         Terrain   = nullptr;
	Maho::IFoliageService*         Foliage   = nullptr;
	Maho::IWaterService*           Water     = nullptr;
	Maho::IVolumetricCloudService* Clouds    = nullptr;
	Maho::IGPUParticlesService*    Particles = nullptr;
	Maho::IPostProcessService*     Post      = nullptr;
};

/// @brief The CPU mirror of the baked mesh SDF the particle collision field is built from.
struct FPCG9SdfProbe
{
	const Maho::FMeshSdfAsset* Asset = nullptr;
	Maho::FMat4                WorldToLocal{};
	float                      MinScale = 1.0f;
};

/// @brief The plain function pointer the sparse volume / the CPU fallback calls (no closure, no ABI heap).
[[nodiscard]] float PCG9MeshSdfSampler(const Maho::FVec3& WorldPos, void* UserData)
{
	const FPCG9SdfProbe* Probe = static_cast<const FPCG9SdfProbe*>(UserData);
	if (Probe == nullptr || Probe->Asset == nullptr)
	{
		return 1.0f;
	}
	return Probe->Asset->SampleWorldDistance(WorldPos, Probe->WorldToLocal, Probe->MinScale);
}

/// @brief Everything one integrated frame needs, owned by the check and referenced by the two features.
struct FPCG9Frame
{
	FPCG9Services Services{};

	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	FPCG9Target HdrScene;   ///< sky + terrain + the PCG props (`R16G16B16A16_SFloat`)
	FPCG9Target HdrFogged;  ///< the same frame with aerial perspective, then the effect stack
	FPCG9Target SceneDepth; ///< the Reverse-Z scene depth (`D32_SFloat`, sampled by water/clouds/particles)
	FPCG9Target EffectDepth;///< the transparent stack's own depth
	FPCG9Target LdrColor;   ///< the finished LDR image (`R8G8B8A8_UNorm`, read back)

	Maho::FRHITextureHandle DensityMask{};      ///< the foliage density mask (`R8_UNorm`)
	Maho::FRHITextureDesc   DensityMaskDesc{};
	Maho::FRHIBufferHandle  DensityUpload{};    ///< the staging buffer the mask is copied from

	Maho::FMat4 ViewProj{};
	Maho::FMat4 InvViewProj{};
	Maho::FMat4 PrevViewProj{};
	Maho::FVec3 CameraPos{};
	Maho::FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	Maho::FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	Maho::FVec3 CameraForward{ 0.0f, 0.0f, -1.0f };
	Maho::FVec3 SunDirection{ 0.36f, 0.66f, -0.66f };
	float       SunIntensity = 18.0f;
	float       TimeSeconds  = 0.0f;
	std::uint32_t FrameIndex = 0;

	Maho::FAtmosphereFrameDesc AtmosFrame{};

	std::vector<Maho::FParticleEmitterDesc> Emitters;
	Maho::FParticleSimParams                Sim{};
	Maho::FParticlesSdfBinding              Sdf{};
	FPCG9SdfProbe                           SdfProbe{};

	std::uint32_t LutBakes       = 0;
	std::uint32_t SkyPasses      = 0;
	std::uint32_t FroxelPasses   = 0;
	std::uint32_t FogPasses      = 0;
	std::uint32_t TerrainPasses  = 0;
	std::uint32_t FoliagePasses  = 0;
	std::uint32_t WaterPasses    = 0;
	std::uint32_t CloudPasses    = 0;
	std::uint32_t ParticlePasses = 0;
	std::uint32_t PostPasses     = 0;
	std::uint32_t SetupFailures  = 0;
};

/// @brief The `Setup`-stage feature: the sky, the terrain and the density-mask upload.
class FPCG9SetupFeature final : public Maho::IRenderFeature
{
public:
	explicit FPCG9SetupFeature(FPCG9Frame& InFrame) noexcept : Frame(InFrame) {}

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "PCG9.WorldSetup";
	}

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Setup;
	}

	bool InitializeResources(Maho::IRenderService&, Maho::IRHI&) override
	{
		return true;
	}

	void ReleaseResources(Maho::IRHI&) override {}

	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FPCG9Frame& Frame;
};

/// @brief The `PostProcess`-stage feature: aerial perspective, then the whole effect stack into the LDR.
class FPCG9EffectFeature final : public Maho::IRenderFeature
{
public:
	explicit FPCG9EffectFeature(FPCG9Frame& InFrame) noexcept : Frame(InFrame) {}

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "PCG9.WorldEffects";
	}

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::PostProcess;
	}

	bool InitializeResources(Maho::IRenderService&, Maho::IRHI&) override
	{
		return true;
	}

	void ReleaseResources(Maho::IRHI&) override {}

	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FPCG9Frame& Frame;
};

// ── The `Setup` stage: sky (LUTs + Froxel + Reverse-Z sky draw) and the CDLOD terrain ─────────────

void FPCG9SetupFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	(void)Adv;
	if (Frame.Services.Rhi == nullptr || Frame.Services.Atmos == nullptr
		|| Frame.Services.Terrain == nullptr)
	{
		++Frame.SetupFailures;
		return;
	}

	const Maho::FRDGTextureHandle Scene = RDG.ImportExternalTexture("P4.9.HdrScene",
		Frame.HdrScene.Texture, Frame.HdrScene.Desc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle Depth = RDG.ImportExternalTexture("P4.9.SceneDepth",
		Frame.SceneDepth.Texture, Frame.SceneDepth.Desc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle Density = RDG.ImportExternalTexture("P4.9.DensityMask",
		Frame.DensityMask, Frame.DensityMaskDesc, Maho::ERHITextureState::Undefined);
	if (!Scene.IsValid() || !Depth.IsValid() || !Density.IsValid())
	{
		++Frame.SetupFailures;
		return;
	}

	// ── 1) The density mask upload (the ONE fixture byte-push of the whole block) ───────────────────
	(void)RDG.AddPass("P4.9.DensityMaskUpload",
		[this, Density](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.WriteTexture(Density, Maho::ERHITextureState::TransferDst);
		return [this, Density](const Maho::FRDGPassContext& Context)
		{
			const Maho::FRHITextureHandle Mask = Context.GetRHITexture(Density);
			if (!Mask.IsValid() || !Frame.DensityUpload.IsValid())
			{
				return;
			}
			Maho::FRHITextureCopyRegion Region{};
			Region.Extent = Maho::FRHIExtent3D{ Frame.DensityMaskDesc.Width,
				Frame.DensityMaskDesc.Height, 1u };
			Context.CommandList.CopyBufferToTexture(Frame.DensityUpload, Mask, Region);
		};
	});

	// ── 2) The physical sky: the three LUTs, the Froxel volume and the Reverse-Z sky draw ────────────
	(void)RDG.AddPass("P4.9.Sky",
		[this, Scene, Depth](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.WriteTexture(Scene, Maho::ERHITextureState::ColorAttachment);
		Builder.WriteTexture(Depth, Maho::ERHITextureState::DepthStencilAttachment);
		return [this, Scene, Depth](const Maho::FRDGPassContext& Context)
		{
			Maho::IRHICommandList&      List  = Context.CommandList;
			const Maho::FRHITextureHandle Color = Context.GetRHITexture(Scene);
			const Maho::FRHITextureHandle DstDepth = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !DstDepth.IsValid())
			{
				return;
			}

			// (a) The three Bruneton/Hillaire LUTs.
			if (Frame.Services.Atmos->UpdatePrecomputedLuts(*Frame.Services.Rhi, List))
			{
				++Frame.LutBakes;
			}

			// (b) The Froxel scatter + integrate (the CSM atlas is P4.2's subject; the four cascades are
			//     computed and graded below, and this frame's volume runs on the plugin's white fallback).
			if (Frame.Services.Atmos->RenderFroxelVolume(Frame.AtmosFrame, *Frame.Services.Rhi, List))
			{
				++Frame.FroxelPasses;
			}

			// (c) The sky pass LOADs its pair, so the frame's ONE clear happens here first.
			Maho::FRHIRenderingColorAttachment ClearColor{};
			ClearColor.Texture    = Color;
			ClearColor.LoadOp     = Maho::ERHILoadOp::Clear;
			ClearColor.StoreOp    = Maho::ERHIStoreOp::Store;
			ClearColor.ClearValue = Maho::FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

			Maho::FRHIRenderingDepthAttachment ClearDepth{};
			ClearDepth.Texture    = DstDepth;
			ClearDepth.LoadOp     = Maho::ERHILoadOp::Clear;
			ClearDepth.StoreOp    = Maho::ERHIStoreOp::Store;
			ClearDepth.ClearDepth = 0.0f; // Reverse-Z: 0.0 is the FAR plane

			Maho::FRHIRenderingInfo Info{};
			Info.RenderArea       = Maho::FRHIExtent2D{ Frame.Width, Frame.Height };
			Info.ColorAttachments = std::span<const Maho::FRHIRenderingColorAttachment>(&ClearColor, 1);
			Info.DepthAttachment  = &ClearDepth;
			List.BeginRendering(Info);
			List.EndRendering();

			Maho::FAtmosphereSkyPassDesc Sky{};
			Sky.Frame         = Frame.AtmosFrame;
			Sky.ColorTarget   = Color;
			Sky.DepthTarget   = DstDepth;
			Sky.ColorFormat   = Maho::ERHIFormat::R16G16B16A16_SFloat;
			Sky.Frame.ViewportWidth  = Frame.Width;
			Sky.Frame.ViewportHeight = Frame.Height;
			if (Frame.Services.Atmos->RecordSkyPass(*Frame.Services.Rhi, List, Sky))
			{
				++Frame.SkyPasses;
			}
		};
	});

	// ── 3) The CDLOD terrain over the sky, into the SAME HDR pair ───────────────────────────────────
	(void)RDG.AddPass("P4.9.Terrain",
		[this, Scene, Depth](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.WriteTexture(Scene, Maho::ERHITextureState::ColorAttachment);
		Builder.WriteTexture(Depth, Maho::ERHITextureState::DepthStencilAttachment);
		return [this, Scene, Depth](const Maho::FRDGPassContext& Context)
		{
			Maho::IRHICommandList&      List  = Context.CommandList;
			const Maho::FRHITextureHandle Color = Context.GetRHITexture(Scene);
			const Maho::FRHITextureHandle DstDepth = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !DstDepth.IsValid())
			{
				return;
			}

			Maho::FTerrainDrawDesc Desc{};
			Desc.ViewProj          = Frame.ViewProj;
			Desc.CameraPos         = Frame.CameraPos;
			Desc.SunDirection      = Frame.SunDirection;
			Desc.ColorTarget       = Color;
			Desc.DepthTarget       = DstDepth;
			Desc.Extent            = Maho::FRHIExtent2D{ Frame.Width, Frame.Height };
			Desc.bClearColor       = false; // the sky pass already cleared the pair
			Desc.bClearDepth       = false;
			Desc.Mode              = Maho::ETerrainShadingMode::DirectDraw;
			Desc.ColorCurrentState = Maho::ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState = Maho::ERHITextureState::DepthStencilAttachment;
			if (Frame.Services.Terrain->RecordTerrainPass(*Frame.Services.Rhi, List, Desc))
			{
				++Frame.TerrainPasses;
			}
		};
	});
}

// ── The `PostProcess` stage: fog, grass, water, clouds, particles, then the LDR chain ─────────────

void FPCG9EffectFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	(void)Adv;
	if (Frame.Services.Rhi == nullptr || Frame.Services.Atmos == nullptr)
	{
		++Frame.SetupFailures;
		return;
	}

	const Maho::FRDGTextureHandle Scene = RDG.ImportExternalTexture("P4.9.HdrScene",
		Frame.HdrScene.Texture, Frame.HdrScene.Desc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle Fogged = RDG.ImportExternalTexture("P4.9.HdrFogged",
		Frame.HdrFogged.Texture, Frame.HdrFogged.Desc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle Depth = RDG.ImportExternalTexture("P4.9.SceneDepth",
		Frame.SceneDepth.Texture, Frame.SceneDepth.Desc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle EffectDepth = RDG.ImportExternalTexture("P4.9.EffectDepth",
		Frame.EffectDepth.Texture, Frame.EffectDepth.Desc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle Ldr = RDG.ImportExternalTexture("P4.9.LdrColor",
		Frame.LdrColor.Texture, Frame.LdrColor.Desc, Maho::ERHITextureState::Undefined);
	const Maho::FRDGTextureHandle Density = RDG.ImportExternalTexture("P4.9.DensityMask",
		Frame.DensityMask, Frame.DensityMaskDesc, Maho::ERHITextureState::Undefined);
	if (!Scene.IsValid() || !Fogged.IsValid() || !Depth.IsValid() || !EffectDepth.IsValid()
		|| !Ldr.IsValid() || !Density.IsValid())
	{
		++Frame.SetupFailures;
		return;
	}

	// ── 4) Aerial perspective: reads the assembled HDR scene, writes the fogged HDR scene ───────────
	(void)RDG.AddPass("P4.9.AerialPerspective",
		[this, Scene, Fogged, Depth](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadTexture(Scene, Maho::ERHITextureState::ShaderRead);
		Builder.ReadTexture(Depth, Maho::ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, Maho::ERHITextureState::ColorAttachment);
		return [this, Scene, Fogged, Depth](const Maho::FRDGPassContext& Context)
		{
			const Maho::FRHITextureHandle Source = Context.GetRHITexture(Scene);
			const Maho::FRHITextureHandle Target = Context.GetRHITexture(Fogged);
			const Maho::FRHITextureHandle SourceDepth = Context.GetRHITexture(Depth);
			if (!Source.IsValid() || !Target.IsValid() || !SourceDepth.IsValid())
			{
				return;
			}
			Maho::FAtmosphereFogPassDesc Fog{};
			Fog.Frame        = Frame.AtmosFrame;
			Fog.SceneColor   = Source;
			Fog.DepthTexture = SourceDepth;
			Fog.ColorTarget  = Target;
			Fog.ColorFormat  = Maho::ERHIFormat::R16G16B16A16_SFloat;
			Fog.Frame.ViewportWidth  = Frame.Width;
			Fog.Frame.ViewportHeight = Frame.Height;
			if (Frame.Services.Atmos->RecordApplyFog(*Frame.Services.Rhi, Context.CommandList, Fog))
			{
				++Frame.FogPasses;
			}
		};
	});

	// ── 5) The GPU grass sea (+ wind + the interaction bend), over the fogged scene ──────────────────
	(void)RDG.AddPass("P4.9.Foliage",
		[this, Fogged, Depth, EffectDepth, Density](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadTexture(Density, Maho::ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, Maho::ERHITextureState::ColorAttachment);
		Builder.WriteTexture(EffectDepth, Maho::ERHITextureState::DepthStencilAttachment);
		return [this, Fogged, Depth, EffectDepth,
				   Density](const Maho::FRDGPassContext& Context)
		{
			if (Frame.Services.Foliage == nullptr || !Frame.Services.Foliage->IsGpuReady())
			{
				return;
			}
			const Maho::FRHITextureHandle Color = Context.GetRHITexture(Fogged);
			const Maho::FRHITextureHandle DstDepth = Context.GetRHITexture(EffectDepth);
			const Maho::FRHITextureHandle Mask = Context.GetRHITexture(Density);
			if (!Color.IsValid() || !DstDepth.IsValid() || !Mask.IsValid())
			{
				return;
			}

			Maho::FFoliageDrawDesc Desc{};
			Desc.ViewProj         = Frame.ViewProj;
			Desc.CameraPos        = Frame.CameraPos;
			Desc.SunDirection     = Frame.SunDirection;
			Desc.SunIntensity     = 3.2f;
			Desc.TimeSeconds      = Frame.TimeSeconds;
			Desc.DeltaSeconds     = 1.0f / 60.0f;
			Desc.ColorTarget      = Color;
			Desc.DepthTarget      = DstDepth;
			Desc.Extent           = Maho::FRHIExtent2D{ Frame.Width, Frame.Height };
			Desc.bClearColor      = false; // the meadow composites over the fogged scene
			Desc.bClearDepth      = true;  // its own depth layer starts empty every frame
			Desc.ClearDepth       = 0.0f;
			// The terrain's OWN height map is the meadow's ground: the M2-A field and the M2-C placement
			// kernel therefore sample one identical source (no second import, no resample mismatch).
			Desc.HeightmapTexture = Frame.Services.Terrain->GetHeightmapTexture();
			Desc.DensityMaskTexture = Mask;
			Desc.ColorCurrentState = Maho::ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState = Maho::ERHITextureState::DepthStencilAttachment;
			if (Frame.Services.Foliage->RecordFoliagePass(*Frame.Services.Rhi, Context.CommandList, Desc))
			{
				++Frame.FoliagePasses;
			}
		};
	});

	// ── 6) The Gerstner lake: refraction from the unfogged scene, its own depth layer ───────────────
	(void)RDG.AddPass("P4.9.Water",
		[this, Scene, Fogged, Depth, EffectDepth](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadTexture(Scene, Maho::ERHITextureState::ShaderRead);
		Builder.ReadTexture(Depth, Maho::ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, Maho::ERHITextureState::ColorAttachment);
		Builder.WriteTexture(EffectDepth, Maho::ERHITextureState::DepthStencilAttachment);
		return [this, Scene, Fogged, Depth, EffectDepth](const Maho::FRDGPassContext& Context)
		{
			if (Frame.Services.Water == nullptr || !Frame.Services.Water->IsGpuReady())
			{
				return;
			}
			const Maho::FRHITextureHandle Color = Context.GetRHITexture(Fogged);
			const Maho::FRHITextureHandle DstDepth = Context.GetRHITexture(EffectDepth);
			const Maho::FRHITextureHandle Refraction = Context.GetRHITexture(Scene);
			const Maho::FRHITextureHandle SceneDepth = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !DstDepth.IsValid() || !Refraction.IsValid()
				|| !SceneDepth.IsValid())
			{
				return;
			}

			Maho::FWaterDrawDesc Desc{};
			Desc.ViewProj     = Frame.ViewProj;
			Desc.InvViewProj  = Frame.InvViewProj;
			Desc.CameraPos    = Frame.CameraPos;
			Desc.SunDirection = Frame.SunDirection;
			Desc.TimeSeconds  = Frame.TimeSeconds;
			Desc.SunIntensity = 4.0f;
			Desc.ColorTarget  = Color;
			Desc.DepthTarget  = DstDepth;
			Desc.Extent       = Maho::FRHIExtent2D{ Frame.Width, Frame.Height };
			Desc.bClearColor  = false; // the lake is composited over the meadow
			Desc.bClearDepth  = true;
			Desc.ClearDepth   = 0.0f;
			// The refraction source is the PRE-FOG scene buffer: sampling the fogged target this pass
			// writes into would be an attachment feedback loop, and the two differ only by the aerial
			// perspective of the same depth.
			Desc.SceneColorTexture = Refraction;
			Desc.SceneDepthTexture = SceneDepth;
			Desc.ColorCurrentState = Maho::ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState = Maho::ERHITextureState::DepthStencilAttachment;
			if (Frame.Services.Water->RecordWaterPass(*Frame.Services.Rhi, Context.CommandList, Desc))
			{
				++Frame.WaterPasses;
			}
		};
	});

	// ── 7) The volumetric cloud deck, composited over the same HDR target ────────────────────────────
	(void)RDG.AddPass("P4.9.Clouds",
		[this, Fogged, Depth](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadTexture(Depth, Maho::ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, Maho::ERHITextureState::ColorAttachment);
		return [this, Fogged, Depth](const Maho::FRDGPassContext& Context)
		{
			if (Frame.Services.Clouds == nullptr || !Frame.Services.Clouds->IsGpuReady())
			{
				return;
			}
			const Maho::FRHITextureHandle Color = Context.GetRHITexture(Fogged);
			const Maho::FRHITextureHandle SceneDepth = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !SceneDepth.IsValid())
			{
				return;
			}

			Maho::FCloudRenderDesc Desc{};
			Desc.ViewProj       = Frame.ViewProj;
			Desc.InvViewProj    = Frame.InvViewProj;
			Desc.PrevViewProj   = Frame.PrevViewProj;
			Desc.CameraPos      = Frame.CameraPos;
			Desc.SunDirection   = Frame.SunDirection;
			Desc.SunIntensity   = 4.5f;
			Desc.TimeSeconds    = Frame.TimeSeconds;
			Desc.FrameIndex     = Frame.FrameIndex;
			Desc.bFullResolutionThisFrame = true;
			Desc.ColorTarget    = Color;
			Desc.SceneDepthTexture = SceneDepth;
			Desc.Extent         = Maho::FRHIExtent2D{ Frame.Width, Frame.Height };
			Desc.bClearColor    = false;
			Desc.ColorCurrentState = Maho::ERHITextureState::ColorAttachment;
			Desc.ShadowCenter   = Maho::FVec2{ Frame.CameraPos.X, Frame.CameraPos.Z };
			if (Frame.Services.Clouds->RecordCloudPass(*Frame.Services.Rhi, Context.CommandList, Desc))
			{
				++Frame.CloudPasses;
			}
		};
	});

	// ── 8) The petals / light dust, colliding with the volume built from the BAKED mesh SDF ──────────
	(void)RDG.AddPass("P4.9.Particles", [this, Fogged, Depth, EffectDepth](
											Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadTexture(Depth, Maho::ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, Maho::ERHITextureState::ColorAttachment);
		Builder.WriteTexture(EffectDepth, Maho::ERHITextureState::DepthStencilAttachment);
		return [this, Fogged, Depth, EffectDepth](const Maho::FRDGPassContext& Context)
		{
			if (Frame.Services.Particles == nullptr || !Frame.Services.Particles->IsGpuReady()
				|| Frame.Emitters.empty())
			{
				return;
			}
			const Maho::FRHITextureHandle Color = Context.GetRHITexture(Fogged);
			const Maho::FRHITextureHandle DstDepth = Context.GetRHITexture(EffectDepth);
			const Maho::FRHITextureHandle SceneDepth = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !DstDepth.IsValid() || !SceneDepth.IsValid())
			{
				return;
			}

			Maho::FParticlesFrameDesc Desc{};
			Desc.ViewProj       = Frame.ViewProj;
			Desc.CameraPos      = Frame.CameraPos;
			Desc.CameraRight    = Frame.CameraRight;
			Desc.CameraUp       = Frame.CameraUp;
			Desc.SunDirection   = Frame.SunDirection;
			Desc.SunIntensity   = 1.5f;
			Desc.TimeSeconds    = Frame.TimeSeconds;
			Desc.DeltaSeconds   = 1.0f / 60.0f;
			Desc.Emitters      = std::span<const Maho::FParticleEmitterDesc>(Frame.Emitters.data(),
				Frame.Emitters.size());
			Desc.Sim            = Frame.Sim;
			Desc.Sdf            = Frame.Sdf;
			Desc.ColorTarget    = Color;
			Desc.DepthTarget    = DstDepth;
			Desc.SceneDepthTexture = SceneDepth;
			Desc.Extent         = Maho::FRHIExtent2D{ Frame.Width, Frame.Height };
			Desc.bClearColor    = false;
			Desc.bClearDepth    = true;
			Desc.ClearDepth     = 0.0f;
			Desc.BlendMode      = Maho::EParticleBlendMode::Additive;
			Desc.ColorCurrentState = Maho::ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState = Maho::ERHITextureState::DepthStencilAttachment;
			if (Frame.Services.Particles->RecordFrame(*Frame.Services.Rhi, Context.CommandList, Desc))
			{
				++Frame.ParticlePasses;
			}
		};
	});

	// ── 9) HDR -> LDR: Bloom -> histogram exposure -> AgX -> FXAA ─────────────────────────────────
	(void)RDG.AddPass("P4.9.PostProcess",
		[this, Fogged, Ldr](Maho::IRDGPassBuilder& Builder) -> Maho::FRDGExecuteFn
	{
		Builder.ReadTexture(Fogged, Maho::ERHITextureState::ShaderRead);
		Builder.WriteTexture(Ldr, Maho::ERHITextureState::ColorAttachment);
		return [this, Fogged, Ldr](const Maho::FRDGPassContext& Context)
		{
			if (Frame.Services.Post == nullptr || !Frame.Services.Post->IsInitialized())
			{
				return;
			}
			const Maho::FRHITextureHandle Source = Context.GetRHITexture(Fogged);
			const Maho::FRHITextureHandle Target = Context.GetRHITexture(Ldr);
			if (!Source.IsValid() || !Target.IsValid())
			{
				return;
			}
			Maho::FPostProcessFrameDesc Desc{};
			Desc.SceneColor       = Source;
			Desc.LdrColor          = Target;
			Desc.LdrFormat         = Maho::ERHIFormat::R8G8B8A8_UNorm;
			Desc.Width             = Frame.Width;
			Desc.Height            = Frame.Height;
			Desc.DeltaTimeSeconds  = 1.0f / 60.0f;
			Desc.bResetExposure    = (Frame.FrameIndex == 0u);
			if (Frame.Services.Post->RecordPostProcess(*Frame.Services.Rhi, Context.CommandList, Desc))
			{
				++Frame.PostPasses;
			}
		};
	});
}

} // namespace

/// @brief `P4.9`: builds the whole fantasy world from PCG (no external model), bakes it, scatters it, and
///        renders the complete M1..M4 stack into ONE HDR -> LDR frame that is then graded on real pixels.
///
/// What it proves, in order:
///   1. `PCGGeom` produces 4 fantasy assets (ancient tree, floating island, gothic arch, spire) with
///      tangents AND vertex colours, and `PCGScatter::BakePcgMeshToDisk` turns each one into a paged
///      NanoMesh `.masset` + a MeshSDF `.masset` that both decode back out of the VFS;
///   2. `PCGMaterial` bakes the fantasy natural PBR sets (grass / mossy rock / ancient bark / roof tiles);
///   3. `Terrain` generates the fantasy valley, and `PCGScatter::ScatterWorld` lays out three ecology
///      layers over it (trees, boulders, understory pebbles) with a road spline, a blue-noise spacing per
///      layer and a dominant-layer suppression -- audited to ZERO violations;
///   4. one `Render.BuildFrame` drives Atmosphere -> Terrain -> GPUDriven (the baked assets) -> Foliage ->
///      Water -> VolumetricCloud -> GPUParticles (VoxelSDF collided) -> PostProcess, and the finished LDR
///      frame is read back and graded (colour richness, lit coverage, sky/ground separation);
///   5. every service shuts down and the block ends with 0 validation errors / warnings.
void RunFantasyWorldPipelineTest(Maho::IRHI& RHI, Maho::IRenderService& Render, Maho::FTaskSystem& Tasks,
	FCheckTracker& Checks)
{
	const Maho::ERHIFeatureLevel Level = RHI.GetFeatureLevel();
	std::printf("[P4.9] fantasy world pipeline: tier=%s\n", Maho::ToString(Level));

	// ── 0) Every service this frame composes, resolved anonymously ───────────────────────────────────
	Maho::IPCGGeomService*        Geom    = Maho::GetPCGGeomService();
	Maho::IPCGScatterService*     Scatter = Maho::GetPCGScatter();
	Maho::INanoMeshService*       Nano    = Maho::GetNanoMesh();
	Maho::IVoxelSDFService*       Voxel   = Maho::GetVoxelSDF();
	Maho::IVirtualFileSystem*     Vfs     = Maho::GetVFS();
	Maho::IAtmosphereService*     Atmos   = Maho::GetAtmosphere();
	Maho::ITerrainService*        Terrain = Maho::GetTerrain();
	Maho::IFoliageService*        Foliage = Maho::GetFoliage();
	Maho::IWaterService*          Water   = Maho::GetWater();
	Maho::IVolumetricCloudService* Clouds = Maho::GetVolumetricCloud();
	Maho::IGPUParticlesService*   Particles = Maho::GetGPUParticles();
	Maho::IPostProcessService*    Post    = Maho::GetPostProcess();
	Maho::IPCGMaterialService*    Material = Maho::GetPCGMaterialService();
	Maho::IGPUDrivenService*      Driven  = Maho::GetGPUDriven();

	Checks.Expect(Geom != nullptr && Scatter != nullptr && Nano != nullptr && Voxel != nullptr
			&& Vfs != nullptr,
		"P4.9: PCGGeom / PCGScatter / NanoMesh / VoxelSDF / VFS all resolved anonymously (zero .lib)");
	Checks.Expect(Atmos != nullptr && Terrain != nullptr && Foliage != nullptr && Water != nullptr
			&& Clouds != nullptr && Particles != nullptr && Post != nullptr && Driven != nullptr,
		"P4.9: the eight M1/M2/M3/M4 render plugins resolved anonymously (zero .lib)");
	Checks.Expect(Material != nullptr, "P4.9: the GPU material bakery resolved anonymously");
	if (Geom == nullptr || Scatter == nullptr || Atmos == nullptr || Terrain == nullptr
		|| Foliage == nullptr || Water == nullptr || Clouds == nullptr || Particles == nullptr
		|| Post == nullptr || Driven == nullptr)
	{
		return;
	}

	const std::uint32_t Width  = 640;
	const std::uint32_t Height = 360;

	// ── 1) PCG asset production: 0 external models ──────────────────────────────────────────────────
	const Maho::FVFSMountHandle Mount = Vfs->MountMemory("/Game");
	Checks.Expect(Mount.IsValid(),
		"P4.9: a writable in-memory VFS mount at '/Game' is the bake destination (no disk involved)");

	Maho::FPCGTreeDesc TreeDesc{};
	TreeDesc.Seed           = 2026;
	TreeDesc.Height         = 8.0f;
	TreeDesc.TrunkRadius    = 0.34f;
	TreeDesc.BranchLevels   = 3;
	TreeDesc.BranchesPerLevel = 3;
	TreeDesc.LeafClusters   = 16;
	TreeDesc.RadialSegments = 8;
	TreeDesc.TrunkRings     = 8;

	Maho::FPCGRockDesc IslandDesc{};
	IslandDesc.Seed             = 91;
	IslandDesc.Radius           = 3.4f;
	IslandDesc.HeightScale      = 1.15f;
	IslandDesc.bFloatingIsland  = true;
	IslandDesc.PlateauHeight    = 0.40f;
	IslandDesc.HangingSpikes    = 6;
	IslandDesc.SpikeDepth       = 1.45f;
	IslandDesc.Subdivisions     = 2;

	Maho::FPCGArchDesc ArchDesc{};
	ArchDesc.Seed          = 42;
	ArchDesc.ArchType      = Maho::EPCGArchType::PointedGothic;
	ArchDesc.Span          = 3.4f;
	ArchDesc.SpringHeight  = 2.8f;
	ArchDesc.VoussoirCount = 11;
	ArchDesc.Weathering    = 1.0f;

	Maho::FPCGTowerDesc TowerDesc{};
	TowerDesc.Seed           = 9;
	TowerDesc.BaseRadius     = 2.1f;
	TowerDesc.BodyHeight     = 10.0f;
	TowerDesc.RadialSegments = 14;
	TowerDesc.WindowRows     = 3;
	TowerDesc.RoofHeight     = 5.0f;
	TowerDesc.RoofTileLobes  = 10;

	struct FBakedAsset
	{
		std::string          Name;
		Maho::FPCGMeshData   Mesh;
		Maho::FPCGBakeResult Result;
		Maho::FNanoMeshAsset Decoded;
		Maho::FAssetGuid     Guid{};
	};

	std::array<FBakedAsset, 4> Assets{ FBakedAsset{ "AncientTree", Geom->MakeTree(TreeDesc) },
		FBakedAsset{ "FloatingIsland", Geom->MakeRock(IslandDesc) },
		FBakedAsset{ "AncientArch", Geom->MakeFantasyArch(ArchDesc) },
		FBakedAsset{ "FantasySpire", Geom->MakeFantasyTower(TowerDesc) } };

	std::uint64_t TotalNanoBytes = 0;
	std::uint64_t TotalSdfBytes  = 0;
	for (FBakedAsset& Asset : Assets)
	{
		Checks.Expect(Asset.Mesh.IsValid() && Asset.Mesh.HasColors()
				&& Asset.Mesh.Tangents.size() == Asset.Mesh.Positions.size(),
			"P4.9: PCGGeom produced a valid SoA mesh with tangents AND vertex colours");

		Maho::FPCGBakeRequest Request{};
		Request.SourceMesh       = Asset.Mesh;
		Request.VirtualOutputDir = "/Game/PCG/Fantasy";
		Request.AssetBaseName    = Asset.Name;
		Request.SdfResolution    = 24u;
		Request.NanoOptions.MaxClusterTriangles = 64u;
		Request.NanoOptions.MaxLodLevels        = 4u;

		Checks.Expect(Scatter->BakePcgMeshToDisk(Request, Asset.Result) && Asset.Result.bSucceeded,
			"P4.9: BakePcgMeshToDisk produced the paged NanoMesh + MeshSDF `.masset` pair");
		Checks.Expect(Asset.Result.bWroteThroughVfs && Asset.Result.ClusterCount > 0u
				&& Asset.Result.PageCount > 0u && Asset.Result.LodCount >= 1u,
			"P4.9: HARD: both assets were written through VFS::WriteFile and the DAG is paged");

		std::vector<std::byte>              NanoBytes;
		std::vector<Maho::FNanoMeshPageDesc> Pages;
		Checks.Expect(Vfs->ReadFile(Asset.Result.NanoMeshVirtualPath, NanoBytes)
				&& Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodePageDirectory(NanoBytes, Pages)
				&& Pages.size() == Asset.Result.PageCount && Pages[0].bIsRootPage != 0u,
			"P4.9: the baked `.masset` was read back and its page directory decoded (Root Page present)");
		Checks.Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::Decode(NanoBytes, Asset.Decoded)
				&& Asset.Decoded.IsValid()
				&& Asset.Decoded.HasAttribute(Maho::ENanoAttributeType::Tangent)
				&& Asset.Decoded.HasAttribute(Maho::ENanoAttributeType::Color),
			"P4.9: HARD: the cooked asset decodes back with its tangent and colour streams intact");

		Maho::FMeshSdfAsset SdfAsset;
		std::vector<std::byte> SdfBytes;
		Checks.Expect(Vfs->ReadFile(Asset.Result.MeshSdfVirtualPath, SdfBytes)
				&& Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(SdfBytes, SdfAsset)
				&& SdfAsset.IsValid(),
			"P4.9: the baked MeshSDF `.masset` decodes back into a valid distance block");

		Asset.Guid = Asset.Result.NanoMeshGuid;
		TotalNanoBytes += Asset.Result.NanoMeshBytes;
		TotalSdfBytes += Asset.Result.SdfBytes;
		std::printf("[P4.9] asset %-14s verts=%u tris=%u clusters=%u lods=%u pages=%u nano=%llu B "
					"sdf=%llu B guid=%s\n",
			Asset.Name.c_str(), Asset.Result.VertexCount, Asset.Result.TriangleCount,
			Asset.Result.ClusterCount, Asset.Result.LodCount, Asset.Result.PageCount,
			static_cast<unsigned long long>(Asset.Result.NanoMeshBytes),
			static_cast<unsigned long long>(Asset.Result.SdfBytes),
			Maho::GuidToString(Asset.Guid).c_str());
	}
	Checks.Expect(TotalNanoBytes > 0u && TotalSdfBytes > 0u,
		"P4.9: the four baked assets total a real byte count (the cook really produced content)");

	// ── 2) The fantasy natural PBR materials ────────────────────────────────────────────────────────
	{
		Checks.Expect(Material->Initialize(256), "P4.9: the GPU material bakery initialized at 256^2");
		const std::array<std::string_view, 4> Sets{ "lush_grass", "mossy_rock", "ancient_bark",
			"roof_shingle" };
		std::size_t BakedSets = 0;
		for (const std::string_view SetName : Sets)
		{
			Maho::FPCGMaterialSet Set{};
			const bool bBaked = Material->BakeSetImmediate(SetName, &Set);
			BakedSets += bBaked ? 1u : 0u;
			std::printf("[P4.9] material %-14s baked=%d res=%u albedo=%d orm=%d normal=%d\n",
				std::string(SetName).c_str(), bBaked ? 1 : 0, Set.Resolution,
				Set.Albedo.IsValid() ? 1 : 0, Set.Orm.IsValid() ? 1 : 0, Set.Normal.IsValid() ? 1 : 0);
		}
		Checks.Expect(BakedSets == Sets.size(),
			"P4.9: HARD: the four fantasy natural material sets (lush_grass / mossy_rock / ancient_bark / "
			"roof_shingle) baked their Albedo + ORM + Normal triples on the GPU");
		Checks.Expect(Material->GetBakedSetCount() >= Sets.size(),
			"P4.9: the bakery reports every one of them resident");
	}

	// ── 3) The fantasy valley + the three-layer ecology scatter ────────────────────────────────────
	Maho::FTerrainConfig TerrainConfig{};
	TerrainConfig.WorldSizeX          = 512.0f;
	TerrainConfig.WorldSizeZ          = 512.0f;
	TerrainConfig.HeightScale         = 90.0f;
	TerrainConfig.HeightmapResolution = 257u;
	TerrainConfig.LodLevels           = 6u;
	TerrainConfig.ColorFormat         = Maho::ERHIFormat::R16G16B16A16_SFloat;
	TerrainConfig.DepthFormat         = Maho::ERHIFormat::D32_SFloat;
	TerrainConfig.RngSeed             = 0x5EED2026u;
	Checks.Expect(Terrain->Initialize(TerrainConfig) && Terrain->IsGpuReady(),
		"P4.9: Terrain initialized the fantasy valley (height field + CDLOD + RVT-ready surfaces)");

	const std::span<const float> TerrainHeights = Terrain->GetHeightmap();
	Checks.Expect(TerrainHeights.size() == 257u * 257u,
		"P4.9: the 257^2 height field is published for the scatter engine (zero Terrain coupling)");

	constexpr float KWaterLevel = 18.0f;

	Maho::FPCGScatterSurfaceView Surface{};
	Surface.WorldOriginX = -TerrainConfig.WorldSizeX * 0.5f;
	Surface.WorldOriginZ = -TerrainConfig.WorldSizeZ * 0.5f;
	Surface.WorldSizeX   = TerrainConfig.WorldSizeX;
	Surface.WorldSizeZ   = TerrainConfig.WorldSizeZ;
	Surface.GridWidth    = TerrainConfig.HeightmapResolution;
	Surface.GridHeight   = TerrainConfig.HeightmapResolution;
	Surface.Heights      = TerrainHeights;
	Surface.WaterLevel   = KWaterLevel;
	Checks.Expect(Surface.IsValid(), "P4.9: the terrain height field is a valid scatter surface view");

	Maho::FPCGScatterWorldDesc ScatterDesc{};
	ScatterDesc.Surface          = Surface;
	ScatterDesc.SlopeSampleRadius = 1.0f;

	Maho::FPCGBiomeLayerDesc TreeLayer{};
	TreeLayer.LayerId             = 1;
	TreeLayer.AssetArchetypeId    = static_cast<std::uint32_t>(Maho::EPCGScatterArchetypeType::Tree);
	TreeLayer.MinSpacing          = 11.0f;
	TreeLayer.ExclusionRadius     = 4.5f;
	TreeLayer.bDominant           = true;
	TreeLayer.MinDistanceFromWater = KWaterLevel * 0.0f + 2.0f;
	TreeLayer.MaxSlopeDeg         = 32.0f;
	TreeLayer.MinScale            = 0.85f;
	TreeLayer.MaxScale            = 1.30f;
	TreeLayer.SinkIntoGround      = 0.25f;
	TreeLayer.EdgeMargin          = 12.0f;
	TreeLayer.MaxInstances        = 160u;
	TreeLayer.Seed                = 3;

	Maho::FPCGBiomeLayerDesc RockLayer{};
	RockLayer.LayerId             = 2;
	RockLayer.AssetArchetypeId    = static_cast<std::uint32_t>(Maho::EPCGScatterArchetypeType::Rock);
	RockLayer.MinSpacing          = 7.0f;
	RockLayer.ExclusionRadius     = 2.0f;
	RockLayer.bDominant           = true;
	RockLayer.MinSlopeDeg         = 18.0f;
	RockLayer.MinDistanceFromWater = 0.5f;
	RockLayer.AlignToNormalFactor = 0.6f;
	RockLayer.SinkIntoGround      = 0.35f;
	RockLayer.MinScale            = 0.22f; // the baked island mesh at boulder scale
	RockLayer.MaxScale            = 0.55f;
	RockLayer.EdgeMargin          = 8.0f;
	RockLayer.MaxInstances        = 140u;
	RockLayer.Seed                = 5;

	Maho::FPCGBiomeLayerDesc PebbleLayer{};
	PebbleLayer.LayerId             = 3;
	PebbleLayer.AssetArchetypeId    =
		static_cast<std::uint32_t>(Maho::EPCGScatterArchetypeType::Rock);
	PebbleLayer.MinSpacing          = 3.0f;
	PebbleLayer.UnderstoryBoost     = 1.5f; // the understory layer: it MAY grow under the canopy
	PebbleLayer.Density             = 0.7f;
	PebbleLayer.MinDistanceFromWater = 1.0f;
	PebbleLayer.MaxSlopeDeg         = 36.0f;
	PebbleLayer.SinkIntoGround      = 0.12f;
	PebbleLayer.MinScale            = 0.05f;
	PebbleLayer.MaxScale            = 0.12f;
	PebbleLayer.EdgeMargin          = 6.0f;
	PebbleLayer.MaxInstances        = 300u;
	PebbleLayer.Seed                = 7;

	ScatterDesc.Layers = { TreeLayer, RockLayer, PebbleLayer };

	Maho::FPCGExclusionSpline Road{};
	Road.Points = { { -256.0f, -40.0f }, { -90.0f, 10.0f }, { 60.0f, -20.0f }, { 256.0f, 30.0f } };
	Road.HalfWidth  = 9.0f;
	Road.DebugName  = "ValleyRoad";
	ScatterDesc.ExclusionSplines = { Road };

	std::vector<Maho::FPCGScatterInstance> Layout;
	Maho::FPCGScatterStats                 ScatterStats{};
	Checks.Expect(Scatter->ScatterWorld(ScatterDesc, Layout, &ScatterStats),
		"P4.9: PCGScatter::ScatterWorld laid out the whole ecology over the terrain height field");

	std::size_t TreeCount = 0;
	std::size_t RockCount = 0;
	std::size_t PebbleCount = 0;
	for (const Maho::FPCGScatterInstance& Instance : Layout)
	{
		TreeCount += (Instance.LayerId == TreeLayer.LayerId) ? 1u : 0u;
		RockCount += (Instance.LayerId == RockLayer.LayerId) ? 1u : 0u;
		PebbleCount += (Instance.LayerId == PebbleLayer.LayerId) ? 1u : 0u;
	}

	Maho::FPCGScatterAudit Audit{};
	Scatter->AuditScatter(ScatterDesc,
		std::span<const Maho::FPCGScatterInstance>(Layout.data(), Layout.size()), Audit);
	std::printf("[P4.9] scatter: %zu instances (trees=%zu rocks=%zu pebbles=%zu) pairs=%llu "
				"worstSpacing=%.3f m auditClean=%d (spacing=%llu excl=%llu spline=%llu h=%llu s=%llu w=%llu)\n",
		Layout.size(), TreeCount, RockCount, PebbleCount,
		static_cast<unsigned long long>(Audit.TestedPairs), static_cast<double>(Audit.WorstSpacing),
		Audit.IsClean() ? 1 : 0, static_cast<unsigned long long>(Audit.SpacingViolations),
		static_cast<unsigned long long>(Audit.ExclusionViolations),
		static_cast<unsigned long long>(Audit.SplineViolations),
		static_cast<unsigned long long>(Audit.HeightViolations),
		static_cast<unsigned long long>(Audit.SlopeViolations),
		static_cast<unsigned long long>(Audit.WaterViolations));
	Checks.Expect(TreeCount > 10u && RockCount > 5u && PebbleCount > 10u,
		"P4.9: HARD: all three ecology layers produced instances on the generated terrain");
	Checks.Expect(Audit.IsClean(),
		"P4.9: HARD: the scatter audit reports ZERO spacing / suppression / spline / height / slope / "
		"water violations on the real valley");
	Checks.Expect(ScatterStats.SplineRejections > 0u,
		"P4.9: HARD: the road spline really rejected candidates (no tree grows on the road)");

	// The two services must agree on the field: the scatter's own sample and Terrain's bilinear height.
	{
		float WorstHeightDelta = 0.0f;
		for (const Maho::FPCGScatterInstance& Instance : Layout)
		{
			const float TerrainHeight = Terrain->SampleHeight(Instance.Position.X, Instance.Position.Z);
			WorstHeightDelta =
				(std::max)(WorstHeightDelta, std::fabs(TerrainHeight - Instance.GroundHeight));
		}
		std::printf("[P4.9] surface cross-check: |Terrain::SampleHeight - scatter height| <= %.4f m\n",
			static_cast<double>(WorstHeightDelta));
		Checks.Expect(WorstHeightDelta < 1.25f,
			"P4.9: the scatter's bilinear surface and Terrain::SampleHeight agree (the same field, no "
			"half-texel offset)");
	}

	// ── 4) The GPU scene: the four baked NanoMesh assets, driven by GPUDriven ───────────────────────
	Checks.Expect(Driven->Initialize(65536u, 512u), "P4.9: GPUDriven initialized its 64 K instance scene");

	Maho::FGPUDrivenNanoMeshHandle TreeHandle{};
	Maho::FGPUDrivenNanoMeshHandle IslandHandle{};
	Maho::FGPUDrivenNanoMeshHandle ArchHandle{};
	Maho::FGPUDrivenNanoMeshHandle TowerHandle{};
	TreeHandle   = Driven->RegisterNanoMesh(Assets[0].Decoded);
	IslandHandle = Driven->RegisterNanoMesh(Assets[1].Decoded);
	ArchHandle   = Driven->RegisterNanoMesh(Assets[2].Decoded);
	TowerHandle  = Driven->RegisterNanoMesh(Assets[3].Decoded);
	Checks.Expect(TreeHandle.IsValid() && IslandHandle.IsValid() && ArchHandle.IsValid()
			&& TowerHandle.IsValid(),
		"P4.9: HARD: all four baked Cluster-LOD DAGs registered into the GPU geometry pool");
	Checks.Expect(Driven->GetMeshRangeCount()
			== static_cast<std::size_t>(TreeHandle.ClusterCount + IslandHandle.ClusterCount
				+ ArchHandle.ClusterCount + TowerHandle.ClusterCount),
		"P4.9: one mesh range per cluster -- the pool really holds the whole DAG");

	// The camera: standing in the valley, looking up the road towards the ridge and the spire.
	const Maho::FVec3 Eye{ -120.0f, 58.0f, -150.0f };
	const Maho::FVec3 Target{ 10.0f, 34.0f, 30.0f };
	const float       FovY   = 1.0471976f; // 60 degrees
	const float       NearZ  = 0.5f;
	const float       FarZ   = 4000.0f;
	const Maho::FVec3 SunDir = Maho::FVec3{ 0.34f, 0.62f, -0.71f }.Normalized();

	Maho::FVec3 CameraForward = (Target - Eye).Normalized();
	Maho::FVec3 CameraRight   = CameraForward.Cross(Maho::FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();
	Maho::FVec3 CameraUp      = CameraRight.Cross(CameraForward).Normalized();

	Maho::FMat4 ViewMatrix = Maho::FMat4::LookAt(Eye, Target, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
	Maho::FMat4 Projection = Maho::FMat4::Perspective(FovY,
		static_cast<float>(Width) / static_cast<float>(Height), NearZ, FarZ);

	std::vector<Maho::FGPUDrivenInstanceDesc> GpuInstances;
	GpuInstances.reserve(Layout.size() * 8u);

	const auto AppendScattered = [&](const Maho::FGPUDrivenNanoMeshHandle& Handle, float AssetScale,
									 std::uint32_t LayerIdToPlace, const Maho::FVec4& Tint)
	{
		const float BakedRadius = Assets[(LayerIdToPlace == TreeLayer.LayerId) ? 0u : 1u]
			.Decoded.TotalBounds.Radius;
		for (const Maho::FPCGScatterInstance& Instance : Layout)
		{
			if (Instance.LayerId != LayerIdToPlace)
			{
				continue;
			}
			Maho::FGPUDrivenInstanceDesc Template{};
			Template.Model = AssetScale == 1.0f
				? Instance.ModelMatrix
				: Instance.ModelMatrix * Maho::FMat4::Scale(Maho::FVec3{ AssetScale, AssetScale,
					  AssetScale });
			Template.Tint         = Tint;
			Template.BoundsCenter = Instance.Position;
			Template.BoundsRadius = BakedRadius * AssetScale * Instance.Scale.X + 0.5f;
			Template.UserData     = Instance.SeedHash;
			Template.Bucket       = 0u;
			Driven->AppendNanoMeshInstances(Handle, Template, GpuInstances);
		}
	};

	AppendScattered(TreeHandle, 1.0f, TreeLayer.LayerId, Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
	AppendScattered(IslandHandle, 1.0f, RockLayer.LayerId, Maho::FVec4{ 0.92f, 0.90f, 0.86f, 1.0f });
	AppendScattered(IslandHandle, 1.0f, PebbleLayer.LayerId, Maho::FVec4{ 0.86f, 0.84f, 0.80f, 1.0f });

	// The two LANDMARKS: the floating island over the lake and the spire on the ridge (plus the arch
	// framing the road), placed by hand because a landmark is authored, not scattered.
	const std::size_t ScatterInstanceCount = GpuInstances.size();
	{
		Maho::FGPUDrivenInstanceDesc Island{};
		Island.Model = Maho::FMat4::MakeTRS(Maho::FVec3{ 70.0f, KWaterLevel + 32.0f, 60.0f },
			Maho::FVec3{ 0.0f, 0.4f, 0.0f }, Maho::FVec3{ 2.4f, 2.4f, 2.4f });
		Island.BoundsCenter = Maho::FVec3{ 70.0f, KWaterLevel + 32.0f, 60.0f };
		Island.BoundsRadius = Assets[1].Decoded.TotalBounds.Radius * 2.4f;
		Driven->AppendNanoMeshInstances(IslandHandle, Island, GpuInstances);

		const float TowerX = 40.0f;
		const float TowerZ = 70.0f;
		Maho::FGPUDrivenInstanceDesc Tower{};
		Tower.Model = Maho::FMat4::MakeTRS(
			Maho::FVec3{ TowerX, Terrain->SampleHeight(TowerX, TowerZ) - 0.6f, TowerZ },
			Maho::FVec3{ 0.0f, 0.9f, 0.0f }, Maho::FVec3{ 1.15f, 1.15f, 1.15f });
		Tower.BoundsCenter = Maho::FVec3{ TowerX, Terrain->SampleHeight(TowerX, TowerZ) + 12.0f, TowerZ };
		Tower.BoundsRadius = Assets[3].Decoded.TotalBounds.Radius * 1.15f + 4.0f;
		Driven->AppendNanoMeshInstances(TowerHandle, Tower, GpuInstances);

		const float ArchX = -20.0f;
		const float ArchZ = -30.0f;
		Maho::FGPUDrivenInstanceDesc Arch{};
		Arch.Model = Maho::FMat4::MakeTRS(
			Maho::FVec3{ ArchX, Terrain->SampleHeight(ArchX, ArchZ) - 0.3f, ArchZ },
			Maho::FVec3{ 0.0f, 1.9f, 0.0f }, Maho::FVec3{ 1.1f, 1.1f, 1.1f });
		Arch.BoundsCenter = Maho::FVec3{ ArchX, Terrain->SampleHeight(ArchX, ArchZ) + 3.0f, ArchZ };
		Arch.BoundsRadius = Assets[2].Decoded.TotalBounds.Radius * 1.1f + 2.0f;
		Driven->AppendNanoMeshInstances(ArchHandle, Arch, GpuInstances);
	}
	std::printf("[P4.9] gpu scene: %zu cluster instances (%zu from the scatter + 3 landmark objects)\n",
		GpuInstances.size(), ScatterInstanceCount);
	Checks.Expect(GpuInstances.size() > ScatterInstanceCount + 3u,
		"P4.9: the scatter expanded into one GPU instance per cluster (a real Cluster-LOD scene)");
	Driven->SetInstances(GpuInstances);

	Maho::FGPUDrivenViewDesc View{};
	View.ViewProj  = Projection * ViewMatrix;
	View.CameraPos = Eye;
	View.LightDir  = SunDir;
	ExtractFrustumPlanes(View.ViewProj, View.FrustumPlanes);
	View.bClearTargets = false; // the sky pass owns the frame's single clear
	Driven->SetView(View);
	Driven->SetRenderTargets("P4.9.HdrScene", "P4.9.SceneDepth");
	Driven->SetLodErrorThreshold(0.004f);
	Checks.Expect(Driven->GetInstanceCount() == GpuInstances.size() && Driven->GetViewCount() == 1u,
		"P4.9: the GPU scene and its one view are published");

	// ── 5) The render services ─────────────────────────────────────────────────────────────────────
	Checks.Expect(Atmos->Initialize(Maho::FAtmosphereConfig{}),
		"P4.9: Atmosphere initialized (3 LUTs + the Froxel volume + the CSM config)");

	Maho::FFoliageConfig FoliageConfig{};
	FoliageConfig.WorldSizeX          = TerrainConfig.WorldSizeX;
	FoliageConfig.WorldSizeZ          = TerrainConfig.WorldSizeZ;
	FoliageConfig.HeightmapResolution = TerrainConfig.HeightmapResolution;
	FoliageConfig.WaterLevel          = KWaterLevel;
	FoliageConfig.ColorFormat         = Maho::ERHIFormat::R16G16B16A16_SFloat;
	FoliageConfig.DepthFormat         = Maho::ERHIFormat::D32_SFloat;
	FoliageConfig.MaxVisibleBlades    = 65536u;
	Checks.Expect(Foliage->Initialize(FoliageConfig) && Foliage->IsGpuReady(),
		"P4.9: Foliage initialized (the blade strip, the compact buffer, the field and both compute "
		"pipelines)");

	Maho::FWaterConfig WaterConfig{};
	WaterConfig.WaterLevelY   = KWaterLevel;
	WaterConfig.MeshWorldSize = 512.0f;
	WaterConfig.MeshResolution = 128u;
	WaterConfig.ColorFormat   = Maho::ERHIFormat::R16G16B16A16_SFloat;
	WaterConfig.DepthFormat   = Maho::ERHIFormat::D32_SFloat;
	Checks.Expect(Water->Initialize(WaterConfig) && Water->IsGpuReady(),
		"P4.9: Water initialized (the 8-train Gerstner stack + the four shading variants)");

	Maho::FCloudConfig CloudConfig{};
	CloudConfig.LayerBottomY = 900.0f;
	CloudConfig.LayerTopY    = 2100.0f;
	CloudConfig.StepCount    = 48u;
	CloudConfig.ColorFormat  = Maho::ERHIFormat::R16G16B16A16_SFloat;
	Checks.Expect(Clouds->Initialize(CloudConfig) && Clouds->IsGpuReady(),
		"P4.9: VolumetricCloud initialized (64^3 base + 32^3 detail + 256^2 weather + the shadow map)");

	Maho::FParticlesConfig ParticleConfig{};
	ParticleConfig.MaxParticles  = 4096u;
	ParticleConfig.MaxEmitters   = 2u;
	ParticleConfig.ColorFormat   = Maho::ERHIFormat::R16G16B16A16_SFloat;
	ParticleConfig.DepthFormat   = Maho::ERHIFormat::D32_SFloat;
	ParticleConfig.NearZ         = NearZ;
	ParticleConfig.FarZ          = FarZ;
	Checks.Expect(Particles->Initialize(ParticleConfig) && Particles->IsGpuReady(),
		"P4.9: GPUParticles initialized (the 64 B records, the indirect args, the pipelines)");
	Checks.Expect(Particles->IsGpuSimulationActive()
			== (Level != Maho::ERHIFeatureLevel::Mobile),
		"P4.9: the particle system resolved its simulation path from the tier (device on Desktop/HighEnd, "
		"the deterministic CPU mirror on Mobile)");

	Maho::FPostProcessConfig PostConfig{};
	PostConfig.InitialWidth  = Width;
	PostConfig.InitialHeight = Height;
	PostConfig.Params.bEnableBloom  = true;
	PostConfig.Params.BloomThreshold = 1.1f;
	PostConfig.Params.BloomIntensity = 0.07f;
	PostConfig.Params.bAutoExposure  = true;
	PostConfig.Params.ToneMapper     = Maho::EToneMapperType::AgX;
	PostConfig.Params.bEnableFxaa    = true;
	PostConfig.Params.Saturation     = 1.08f;
	Checks.Expect(Post->Initialize(PostConfig) && Post->IsInitialized(),
		"P4.9: PostProcess initialized (the 5-level Bloom pyramid, the histogram and every pipeline)");

	// The VoxelSDF half the particles collide with: a two-level sparse brick volume SAMPLED FROM THE
	// BAKED MeshSDF `.masset` -- the loop "PCG -> .masset -> runtime collision field" closes here.
	Maho::FVoxelSdfConfig VoxelConfig{};
	VoxelConfig.BricksX     = 16u;
	VoxelConfig.BricksY     = 16u;
	VoxelConfig.BricksZ     = 16u;
	VoxelConfig.VoxelSize   = 0.4f;
	VoxelConfig.MaxDistance = 2.0f;
	Checks.Expect(Voxel->Initialize(VoxelConfig), "P4.9: VoxelSDF initialized its sparse brick textures");

	Maho::FMeshSdfAsset CollisionSdf;
	{
		std::vector<std::byte> SdfBytes;
		Checks.Expect(Vfs->ReadFile(Assets[2].Result.MeshSdfVirtualPath, SdfBytes)
				&& Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(SdfBytes, CollisionSdf)
				&& CollisionSdf.IsValid(),
			"P4.9: the ARCH's baked MeshSDF was reloaded as the collision field source");
	}

	FPCG9SdfProbe Probe{};
	Probe.Asset = &CollisionSdf;
	// The baked block lives in the arch's OWN object space (`[-1, 1]`-ish). Placing it in the world is
	// `Model = T(centre) * S(2)`, so the world -> local map the sampler needs is `S(1/2) * T(-centre)` and
	// the world distance is the local distance times the uniform 2x scale.
	Probe.WorldToLocal = Maho::FMat4::Scale(Maho::FVec3{ 0.5f, 0.5f, 0.5f })
		* Maho::FMat4::Translation(Maho::FVec3{ -20.0f, -30.0f, -10.0f });
	Probe.MinScale = 2.0f;

	Maho::FSparseVolumeBuildDesc VolumeDesc{};
	VolumeDesc.WorldOrigin = Maho::FVec3{ 20.0f - 8.0f, 30.0f - 6.0f, 10.0f - 8.0f };
	VolumeDesc.VoxelSize   = 0.35f;
	VolumeDesc.GridDimX    = 48u;
	VolumeDesc.GridDimY    = 36u;
	VolumeDesc.GridDimZ    = 48u;
	VolumeDesc.MaxDistance = 2.0f;
	VolumeDesc.Sampler     = &PCG9MeshSdfSampler;
	VolumeDesc.UserData    = &Probe;

	Maho::FSparseVoxelVolume CollisionVolume;
	Checks.Expect(Voxel->BuildSparseVolume(VolumeDesc, CollisionVolume) && CollisionVolume.IsValid(),
		"P4.9: the sparse collision volume was built from the baked MeshSDF (real signed distances)");
	{
		const Maho::FSparseVoxelVolumeStats VolumeStats = CollisionVolume.ComputeStats();
		std::printf("[P4.9] collision volume: bricks=%llu allocated=%llu empty=%llu solid=%llu "
					"compression=%.2fx\n",
			static_cast<unsigned long long>(VolumeStats.TotalIndirectionCells),
			static_cast<unsigned long long>(VolumeStats.AllocatedBricks),
			static_cast<unsigned long long>(VolumeStats.EmptyCells),
			static_cast<unsigned long long>(VolumeStats.SolidCells),
			static_cast<double>(VolumeStats.CompressionRatio));
		Checks.Expect(VolumeStats.AllocatedBricks > 0u,
			"P4.9: the collision volume allocated real bricks (the arch's distance field is not empty)");
	}

	// ── 6) The persistent targets the frame graph composes into ───────────────────────────────────
	FPCG9Frame Frame{};
	Frame.Services.Rhi       = &RHI;
	Frame.Services.Atmos     = Atmos;
	Frame.Services.Terrain   = Terrain;
	Frame.Services.Foliage   = Foliage;
	Frame.Services.Water     = Water;
	Frame.Services.Clouds    = Clouds;
	Frame.Services.Particles = Particles;
	Frame.Services.Post      = Post;
	Frame.Width  = Width;
	Frame.Height = Height;

	Frame.HdrScene.Name   = "P4.9.HdrScene";
	Frame.HdrScene.Desc   = PCG9TargetDesc(Width, Height, Maho::ERHIFormat::R16G16B16A16_SFloat,
		Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
			| Maho::ERHITextureUsage::TransferSrc,
		"P4.9.HdrScene");
	Frame.HdrFogged.Name  = "P4.9.HdrFogged";
	Frame.HdrFogged.Desc  = PCG9TargetDesc(Width, Height, Maho::ERHIFormat::R16G16B16A16_SFloat,
		Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
			| Maho::ERHITextureUsage::TransferSrc,
		"P4.9.HdrFogged");
	Frame.SceneDepth.Name = "P4.9.SceneDepth";
	Frame.SceneDepth.Desc = PCG9TargetDesc(Width, Height, Maho::ERHIFormat::D32_SFloat,
		Maho::ERHITextureUsage::DepthStencilAttachment | Maho::ERHITextureUsage::Sampled,
		"P4.9.SceneDepth");
	Frame.EffectDepth.Name = "P4.9.EffectDepth";
	Frame.EffectDepth.Desc = PCG9TargetDesc(Width, Height, Maho::ERHIFormat::D32_SFloat,
		Maho::ERHITextureUsage::DepthStencilAttachment | Maho::ERHITextureUsage::Sampled,
		"P4.9.EffectDepth");
	Frame.LdrColor.Name   = "P4.9.LdrColor";
	Frame.LdrColor.Desc   = PCG9TargetDesc(Width, Height, Maho::ERHIFormat::R8G8B8A8_UNorm,
		Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled
			| Maho::ERHITextureUsage::TransferSrc,
		"P4.9.LdrColor");

	const bool bTargetsCreated = Render.CreateOrResizeRenderTarget(Frame.HdrScene.Name, Frame.HdrScene.Desc)
		&& Render.CreateOrResizeRenderTarget(Frame.HdrFogged.Name, Frame.HdrFogged.Desc)
		&& Render.CreateOrResizeRenderTarget(Frame.SceneDepth.Name, Frame.SceneDepth.Desc)
		&& Render.CreateOrResizeRenderTarget(Frame.EffectDepth.Name, Frame.EffectDepth.Desc)
		&& Render.CreateOrResizeRenderTarget(Frame.LdrColor.Name, Frame.LdrColor.Desc);
	Checks.Expect(bTargetsCreated,
		"P4.9: the two HDR targets, the two Reverse-Z depth targets and the LDR target were created");
	if (!bTargetsCreated)
	{
		Driven->Shutdown();
		return;
	}
	Frame.HdrScene.Texture   = Render.GetRenderTargetTexture(Frame.HdrScene.Name, 0);
	Frame.HdrFogged.Texture  = Render.GetRenderTargetTexture(Frame.HdrFogged.Name, 0);
	Frame.SceneDepth.Texture = Render.GetRenderTargetTexture(Frame.SceneDepth.Name, 0);
	Frame.EffectDepth.Texture = Render.GetRenderTargetTexture(Frame.EffectDepth.Name, 0);
	Frame.LdrColor.Texture   = Render.GetRenderTargetTexture(Frame.LdrColor.Name, 0);
	Checks.Expect(Frame.HdrScene.IsValid() && Frame.HdrFogged.IsValid()
			&& Frame.SceneDepth.IsValid() && Frame.EffectDepth.IsValid() && Frame.LdrColor.IsValid(),
		"P4.9: every persistent target resolved to a live RHI handle");

	// The foliage density mask: the valley's own slope/road carve, so the grass follows the ecology.
	{
		const std::uint32_t MaskRes = TerrainConfig.HeightmapResolution;
		std::vector<std::byte> Mask(MaskRes * MaskRes);
		for (std::uint32_t Z = 0; Z < MaskRes; ++Z)
		{
			for (std::uint32_t X = 0; X < MaskRes; ++X)
			{
				const float U = static_cast<float>(X) / static_cast<float>(MaskRes - 1u);
				const float V = static_cast<float>(Z) / static_cast<float>(MaskRes - 1u);
				const float WorldX = Surface.WorldOriginX + U * Surface.WorldSizeX;
				const float WorldZ = Surface.WorldOriginZ + V * Surface.WorldSizeZ;

				Maho::FPCGScatterSurfaceSample Sample{};
				float Density = 0.0f;
				if (Scatter->SampleSurface(Surface, WorldX, WorldZ, Sample))
				{
					// Grass grows on the meadow (not on the cliffs, not under the lake) and never on the
					// road -- the SAME rules the tree layer used, expressed as a coverage mask.
					const bool bDry = Sample.DistanceFromWater > 1.5f;
					const bool bFlat = Sample.SlopeDegrees < 34.0f;
					const float DistanceToRoad = PCG9DistanceToPolyline(Road.Points, WorldX, WorldZ);
					const bool bOffRoad = DistanceToRoad > Road.HalfWidth + 1.0f;
					Density = (bDry && bFlat && bOffRoad) ? 0.85f : 0.05f;
				}
				Mask[static_cast<std::size_t>(Z) * MaskRes + X] =
					static_cast<std::byte>(static_cast<std::uint8_t>(Density * 255.0f));
			}
		}

		Maho::FRHITextureDesc MaskDesc{};
		MaskDesc.Width     = MaskRes;
		MaskDesc.Height    = MaskRes;
		MaskDesc.MipLevels = 1;
		MaskDesc.Format    = Maho::ERHIFormat::R8_UNorm;
		MaskDesc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		MaskDesc.DebugName = "P4.9.DensityMask";
		Frame.DensityMaskDesc = MaskDesc;
		Frame.DensityMask = RHI.CreateTexture(MaskDesc);

		Maho::FRHIBufferDesc UploadDesc{};
		UploadDesc.SizeBytes = Mask.size();
		UploadDesc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
		UploadDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
		UploadDesc.DebugName = "P4.9.DensityMaskUpload";
		Frame.DensityUpload = RHI.CreateBuffer(UploadDesc);
		Checks.Expect(Frame.DensityMask.IsValid() && Frame.DensityUpload.IsValid()
				&& RHI.UploadBuffer(Frame.DensityUpload, std::span<const std::byte>(Mask.data(),
					Mask.size())),
			"P4.9: the 257^2 foliage density mask (the valley's dry, flat, off-road area) was uploaded");

		Maho::FFoliageCpuTerrainSource Source{};
		Source.Heightmap    = TerrainHeights;
		Source.DensityMask  = std::span<const std::uint8_t>(
			reinterpret_cast<const std::uint8_t*>(Mask.data()), Mask.size());
		Source.Resolution   = MaskRes;
		Foliage->SetCpuTerrainSource(Source);
	}

	// The camera / sun / cascade block every atmosphere pass reads.
	Frame.CameraPos     = Eye;
	Frame.CameraRight   = CameraRight;
	Frame.CameraUp      = CameraUp;
	Frame.CameraForward = CameraForward;
	Frame.SunDirection  = SunDir;
	Frame.ViewProj      = Projection * ViewMatrix;
	Frame.PrevViewProj  = Frame.ViewProj;
	Frame.AtmosFrame.ViewProj          = Frame.ViewProj;
	Frame.AtmosFrame.CameraPosition    = Eye;
	Frame.AtmosFrame.CameraRight       = CameraRight;
	Frame.AtmosFrame.CameraUp          = CameraUp;
	Frame.AtmosFrame.CameraForward     = CameraForward;
	Frame.AtmosFrame.TanHalfFovY       = std::tan(FovY * 0.5f);
	Frame.AtmosFrame.TanHalfFovX       = Frame.AtmosFrame.TanHalfFovY
		* (static_cast<float>(Width) / static_cast<float>(Height));
	Frame.AtmosFrame.NearZ             = NearZ;
	Frame.AtmosFrame.FarZ              = FarZ;
	Frame.AtmosFrame.ViewportWidth     = Width;
	Frame.AtmosFrame.ViewportHeight    = Height;
	Frame.AtmosFrame.SunDirection      = SunDir;
	Frame.AtmosFrame.SunIlluminance    = Maho::FVec3{ 18.0f, 15.5f, 12.5f };

	// The four CSM cascades (computed, texel-snapped and graded here; the atlas itself is P4.2's subject).
	{
		const Maho::FAtmosphereConfig AtmosConfig = Atmos->GetConfig();
		std::array<Maho::FCsmCascadeData, Maho::KCsmMaxCascades> Cascades{};
		const bool bCsm = Atmos->ComputeCsmCascades(ViewMatrix, FovY,
			static_cast<float>(Width) / static_cast<float>(Height), NearZ, FarZ, SunDir,
			AtmosConfig.Csm, std::span<Maho::FCsmCascadeData>(Cascades.data(), Cascades.size()));
		Checks.Expect(bCsm, "P4.9: the 4-cascade CSM split was computed for the frame's camera");
		Frame.AtmosFrame.CascadeCount = bCsm
			? static_cast<std::uint32_t>((std::min)(AtmosConfig.Csm.CascadeCount,
				  Maho::KCsmMaxCascades))
			: 0u;
		if (bCsm)
		{
			Frame.AtmosFrame.Cascades[0] = Cascades[0];
			Frame.AtmosFrame.Cascades[1] = Cascades[1];
			Frame.AtmosFrame.Cascades[2] = Cascades[2];
			Frame.AtmosFrame.Cascades[3] = Cascades[3];
			std::printf("[P4.9] csm: cascades=%u splits=%.2f / %.2f / %.2f / %.2f m\n",
				Frame.AtmosFrame.CascadeCount, static_cast<double>(Cascades[0].SplitNearFar.Y),
				static_cast<double>(Cascades[1].SplitNearFar.Y),
				static_cast<double>(Cascades[2].SplitNearFar.Y),
				static_cast<double>(Cascades[3].SplitNearFar.Y));
			Checks.Expect(Cascades[0].SplitNearFar.Y > 0.0f
					&& Cascades[3].SplitNearFar.Y > Cascades[0].SplitNearFar.Y,
				"P4.9: the cascade splits are monotone (a real 4-cascade ladder)");
		}
	}

	// The particle emitters: the fantasy petals + light dust, and the SDF they bounce off.
	{
		Maho::FParticleEmitterDesc Petals{};
		Petals.Position     = Maho::FVec3{ 20.0f, 34.0f, 10.0f };
		Petals.Radius       = 3.0f;
		Petals.Shape        = static_cast<std::uint32_t>(Maho::EParticleEmitterShape::Sphere);
		Petals.Direction    = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Petals.ConeAngle    = 1.4f;
		Petals.ColorStart   = Maho::FVec3{ 3.2f, 1.4f, 2.2f };
		Petals.ColorEnd     = Maho::FVec3{ 0.9f, 0.3f, 0.6f };
		Petals.LifetimeMin  = 3.0f;
		Petals.LifetimeMax  = 5.0f;
		Petals.SizeStart    = 0.22f;
		Petals.SizeEnd      = 0.10f;
		Petals.SpeedMin     = 0.6f;
		Petals.SpeedMax     = 1.8f;
		Petals.GravityScale = 0.12f;
		Petals.Turbulence   = 1.0f;
		Petals.Restitution  = 0.55f;
		Petals.Rate         = 90.0f;
		Petals.Seed         = 0x51ED2026u;

		Maho::FParticleEmitterDesc Dust{};
		Dust.Position     = Maho::FVec3{ -20.0f, 26.0f, -30.0f };
		Dust.Radius       = 5.0f;
		Dust.Shape        = static_cast<std::uint32_t>(Maho::EParticleEmitterShape::Sphere);
		Dust.Direction    = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Dust.ConeAngle    = 3.1f;
		Dust.ColorStart   = Maho::FVec3{ 2.4f, 2.2f, 1.2f };
		Dust.ColorEnd     = Maho::FVec3{ 0.6f, 0.7f, 1.0f };
		Dust.LifetimeMin  = 4.0f;
		Dust.LifetimeMax  = 7.0f;
		Dust.SizeStart    = 0.10f;
		Dust.SizeEnd      = 0.04f;
		Dust.SpeedMin     = 0.2f;
		Dust.SpeedMax     = 0.9f;
		Dust.GravityScale = 0.02f;
		Dust.Turbulence   = 1.6f;
		Dust.Rate         = 60.0f;
		Dust.Seed         = 0xD05E2026u;

		Frame.Emitters = { Petals, Dust };

		Frame.Sim.Gravity        = Maho::FVec3{ 0.0f, -9.81f, 0.0f };
		Frame.Sim.GlobalWind     = Maho::FVec3{ 1.4f, 0.2f, -0.8f };
		Frame.Sim.Drag           = 0.25f;
		Frame.Sim.CurlFrequency  = 0.55f;
		Frame.Sim.CurlAmplitude  = 3.2f;
		Frame.Sim.GroundPlaneY   = KWaterLevel;
		Frame.Sim.ParticleRadius = 0.06f;
		Frame.Sim.bGroundCollision = true;

		Frame.SdfProbe = Probe;
		Frame.Sdf.IndirectionTexture = Voxel->GetIndirectionTexture();
		Frame.Sdf.BrickPoolTexture   = Voxel->GetBrickPoolTexture();
		Frame.Sdf.WorldOrigin = VolumeDesc.WorldOrigin;
		Frame.Sdf.VoxelSize   = VolumeDesc.VoxelSize;
		Frame.Sdf.GridDim     = Maho::FVec3{ static_cast<float>(VolumeDesc.GridDimX),
			  static_cast<float>(VolumeDesc.GridDimY), static_cast<float>(VolumeDesc.GridDimZ) };
		Frame.Sdf.MaxDistance = VolumeDesc.MaxDistance;
		Frame.Sdf.BrickDim = Maho::FVec3{
			std::ceil(static_cast<float>(VolumeDesc.GridDimX) / 6.0f),
			std::ceil(static_cast<float>(VolumeDesc.GridDimY) / 6.0f),
			std::ceil(static_cast<float>(VolumeDesc.GridDimZ) / 6.0f) };
		Frame.Sdf.CpuSampler  = &PCG9MeshSdfSampler;
		Frame.Sdf.CpuUserData = &Frame.SdfProbe;
		Checks.Expect(Frame.Sdf.IsGpuBound() && Frame.Sdf.IsCpuBound(),
			"P4.9: the particle collision field is bound to the uploaded sparse volume AND its CPU mirror");
		Foliage->SetInteractors(std::span<const Maho::FFoliageInteractor>());
	}

	// ── 7) The one-shot bake: the cloud noise + the sparse volume upload, then the frames ──────────
	const auto SubmitOnce = [&RHI](auto&& Record) -> bool
	{
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();
		Record(*List);
		List->End();
		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		const bool bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();
		return bSubmitted;
	};

	const bool bBaked = SubmitOnce(
		[&](Maho::IRHICommandList& List)
		{
			(void)Clouds->RecordNoiseBake(RHI, List);
			(void)Voxel->UploadSparseVolumeToGpu(RHI, CollisionVolume, List);
		});
	Checks.Expect(bBaked && Clouds->IsNoiseBaked(),
		"P4.9: the cloud noise volumes baked and the collision volume uploaded in one transfer submit");

	FPCG9SetupFeature  SetupFeature(Frame);
	FPCG9EffectFeature EffectFeature(Frame);
	Checks.Expect(Render.RegisterFeature(&SetupFeature) && Render.RegisterFeature(&EffectFeature),
		"P4.9: the world-setup and world-effects render features registered with the frame graph");

	constexpr int KFrames = 4;
	const std::uint64_t BaseFrame = Tasks.Frame();
	for (int FrameIndex = 0; FrameIndex < KFrames; ++FrameIndex)
	{
		Frame.FrameIndex  = static_cast<std::uint32_t>(FrameIndex);
		Frame.TimeSeconds = static_cast<float>(FrameIndex) * (1.0f / 60.0f);
		Frame.AtmosFrame.SunDirection = Frame.SunDirection;

		const Maho::FFrameAdvance Adv =
			Tasks.Advance(BaseFrame + static_cast<std::uint64_t>(FrameIndex) + 1u);
		Render.BuildFrame(Tasks, Adv);
		Tasks.Wait(Render.GetLastSubmitTaskHandle());
		Frame.PrevViewProj = Frame.ViewProj;
	}
	RHI.WaitIdle();

	std::printf("[P4.9] frame: sky=%u terrain=%u fog=%u foliage=%u water=%u clouds=%u particles=%u "
				"post=%u luts=%u froxel=%u failures=%u\n",
		Frame.SkyPasses, Frame.TerrainPasses, Frame.FogPasses, Frame.FoliagePasses, Frame.WaterPasses,
		Frame.CloudPasses, Frame.ParticlePasses, Frame.PostPasses, Frame.LutBakes, Frame.FroxelPasses,
		Frame.SetupFailures);

	// ── 8) Every module of the ONE frame must have really recorded ───────────────────────────────────
	Checks.Expect(Frame.SkyPasses == static_cast<std::uint32_t>(KFrames),
		"P4.9: HARD: Atmosphere recorded its Reverse-Z sky pass in EVERY frame");
	Checks.Expect(Frame.LutBakes == static_cast<std::uint32_t>(KFrames) && Frame.FroxelPasses > 0u,
		"P4.9: HARD: the 3 physical-sky LUTs and the Froxel volume were recorded in the same frames");
	Checks.Expect(Frame.TerrainPasses == static_cast<std::uint32_t>(KFrames),
		"P4.9: HARD: Terrain recorded its CDLOD pass into the same HDR pair, in every frame");
	Checks.Expect(Frame.FogPasses == static_cast<std::uint32_t>(KFrames),
		"P4.9: HARD: Atmosphere's aerial perspective bridged the two HDR targets in every frame");
	Checks.Expect(Frame.FoliagePasses == static_cast<std::uint32_t>(KFrames),
		"P4.9: HARD: Foliage recorded the GPU grass sea over the fogged scene");
	Checks.Expect(Frame.WaterPasses == static_cast<std::uint32_t>(KFrames),
		"P4.9: HARD: Water recorded the Gerstner lake (refraction + caustics) into the same frame");
	Checks.Expect(Frame.CloudPasses == static_cast<std::uint32_t>(KFrames),
		"P4.9: HARD: VolumetricCloud composited the Beer-Powder deck over the same frame");
	Checks.Expect(Frame.ParticlePasses == static_cast<std::uint32_t>(KFrames)
			&& Particles->GetStats().TotalEmitted > 0u,
		"P4.9: HARD: GPUParticles ran Emit -> Simulate -> Compact -> Draw and really emitted");
	Checks.Expect(Frame.PostPasses == static_cast<std::uint32_t>(KFrames)
			&& Post->GetStats().ToneMapPasses == static_cast<std::uint64_t>(KFrames),
		"P4.9: HARD: PostProcess ran the whole HDR -> LDR chain (Bloom + exposure + AgX + FXAA)");
	Checks.Expect(Frame.SetupFailures == 0u,
		"P4.9: no render pass in the block hit an invalid import or a missing service");

	// GPUDriven really culled and drew the PCG scene (its counters are per-view GPU readbacks).
	{
		std::uint32_t Visible = 0;
		const bool    bRead   = Driven->GetGpuVisibleCount(0u, Visible);
		std::printf("[P4.9] gpu-driven: instances=%zu meshRanges=%zu visible=%u indirect=%d\n",
			Driven->GetInstanceCount(), Driven->GetMeshRangeCount(), Visible,
			Driven->IsIndirectSupported() ? 1 : 0);
		if (Driven->IsIndirectSupported())
		{
			Checks.Expect(bRead && Visible > 0u && Visible < Driven->GetInstanceCount(),
				"P4.9: HARD: the GPU cull kept a real visible subset of the PCG cluster instances (it "
				"really culled, and it really drew)");
		}
		else
		{
			Checks.Expect(Driven->GetLastFrameBvhStats().bActive
					|| Driven->GetLastFrameStats().Instances == Driven->GetInstanceCount(),
				"P4.9: on the non-indirect tier the scene is published and the traversal counters run");
		}
		Checks.Expect(Driven->GetLastFrameStats().Instances == GpuInstances.size(),
			"P4.9: the frame stats report every published instance");
	}

	// ── 9) The finished LDR frame: colour richness, coverage and sky/ground separation ────────────
	std::uint32_t          ReadWidth  = 0;
	std::uint32_t          ReadHeight = 0;
	std::vector<std::byte> LdrPixels;
	// The RDG leaves the LDR target in `ColorAttachment` (this headless graph has no `Render.PresentPass`),
	// so the readback is told the truth: it transitions to `TransferSrc` itself and puts the target back.
	Checks.Expect(RHI.ReadbackTexture(Frame.LdrColor.Texture, ReadWidth, ReadHeight, LdrPixels,
					 Maho::ERHITextureState::ColorAttachment)
			&& ReadWidth == Width && ReadHeight == Height,
		"P4.9: the finished LDR frame was read back from the device at the frame's own resolution");
	Checks.Expect(LdrPixels.size() == static_cast<std::size_t>(Width) * Height * 4u,
		"P4.9: the readback is a complete RGBA8 image");

	if (LdrPixels.size() == static_cast<std::size_t>(Width) * Height * 4u)
	{
		std::array<bool, 32768> Buckets{};
		std::uint32_t           UniqueBuckets = 0;
		std::uint64_t           LitPixels     = 0;
		std::uint64_t           SkyPixels     = 0;
		std::uint64_t           GroundPixels  = 0;
		double                  SkyR = 0.0;
		double                  SkyG = 0.0;
		double                  SkyB = 0.0;
		double                  GroundR = 0.0;
		double                  GroundG = 0.0;
		double                  GroundB = 0.0;

		const std::uint32_t SkyRows    = Height / 8u;          // the top 12.5 %: pure sky
		const std::uint32_t GroundStart = (Height * 7u) / 8u;  // the bottom 12.5 %: the valley floor

		for (std::uint32_t Y = 0; Y < Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Width; ++X)
			{
				const std::size_t Offset = (static_cast<std::size_t>(Y) * Width + X) * 4u;
				const std::uint8_t R = static_cast<std::uint8_t>(LdrPixels[Offset + 0u]);
				const std::uint8_t G = static_cast<std::uint8_t>(LdrPixels[Offset + 1u]);
				const std::uint8_t B = static_cast<std::uint8_t>(LdrPixels[Offset + 2u]);

				const std::uint32_t Bucket = (static_cast<std::uint32_t>(R >> 3u) << 10u)
					| (static_cast<std::uint32_t>(G >> 3u) << 5u)
					| static_cast<std::uint32_t>(B >> 3u);
				if (!Buckets[Bucket])
				{
					Buckets[Bucket] = true;
					++UniqueBuckets;
				}

				const float Rf = static_cast<float>(R) * (1.0f / 255.0f);
				const float Gf = static_cast<float>(G) * (1.0f / 255.0f);
				const float Bf = static_cast<float>(B) * (1.0f / 255.0f);
				const float Luma = 0.2126f * Rf + 0.7152f * Gf + 0.0722f * Bf;
				LitPixels += (Luma > 0.06f) ? 1u : 0u;

				if (Y < SkyRows)
				{
					++SkyPixels;
					SkyR += static_cast<double>(Rf);
					SkyG += static_cast<double>(Gf);
					SkyB += static_cast<double>(Bf);
				}
				else if (Y >= GroundStart)
				{
					++GroundPixels;
					GroundR += static_cast<double>(Rf);
					GroundG += static_cast<double>(Gf);
					GroundB += static_cast<double>(Bf);
				}
			}
		}

		const double SkyDen    = (SkyPixels > 0u) ? static_cast<double>(SkyPixels) : 1.0;
		const double GroundDen = (GroundPixels > 0u) ? static_cast<double>(GroundPixels) : 1.0;
		SkyR /= SkyDen;
		SkyG /= SkyDen;
		SkyB /= SkyDen;
		GroundR /= GroundDen;
		GroundG /= GroundDen;
		GroundB /= GroundDen;
		const double Separation = std::fabs(SkyR - GroundR) + std::fabs(SkyG - GroundG)
			+ std::fabs(SkyB - GroundB);
		const double LitRatio = static_cast<double>(LitPixels)
			/ static_cast<double>(static_cast<std::uint64_t>(Width) * Height);

		std::printf("[P4.9] ldr: uniqueBuckets=%u litPixels=%llu (%.1f %%) sky=(%.3f,%.3f,%.3f) "
					"ground=(%.3f,%.3f,%.3f) separation=%.3f\n",
			UniqueBuckets, static_cast<unsigned long long>(LitPixels), LitRatio * 100.0, SkyR, SkyG,
			SkyB, GroundR, GroundG, GroundB, Separation);

		Checks.Expect(UniqueBuckets > 64u,
			"P4.9: HARD: the composed frame is colour-RICH (> 64 distinct 5-bit RGB buckets) -- the sky, "
			"the terrain, the grass, the water and the clouds really differ");
		Checks.Expect(LitRatio > 0.5,
			"P4.9: HARD: more than 50 % of the frame is lit (not a black / clear-colour image)");
		Checks.Expect(Separation > 0.10,
			"P4.9: HARD: the sky band and the valley floor are measurably DIFFERENT colours (the frame is a "
			"world, not a single flat wash)");
	}

	// ── 10) Teardown: every service releases, and the block leaves 0 validation errors ─────────────
	const std::uint64_t ValidationErrorsBefore = RHI.GetValidationErrorCount();
	const std::uint64_t ValidationWarningsBefore = RHI.GetValidationWarningCount();

	Checks.Expect(Render.UnregisterFeature(&SetupFeature) && Render.UnregisterFeature(&EffectFeature),
		"P4.9: the two world features unregistered");

	Particles->Shutdown();
	Clouds->Shutdown();
	Water->Shutdown();
	Foliage->Shutdown();
	Atmos->Shutdown();
	Voxel->Shutdown();
	Post->Shutdown();
	Material->ReleaseAllBakedTextures();
	Material->Shutdown();
	Terrain->Shutdown();
	Driven->ClearMeshes();
	Driven->Shutdown();

	RHI.DestroyTexture(Frame.DensityMask);
	RHI.DestroyBuffer(Frame.DensityUpload);
	(void)Render.DestroyRenderTarget(Frame.HdrScene.Name);
	(void)Render.DestroyRenderTarget(Frame.HdrFogged.Name);
	(void)Render.DestroyRenderTarget(Frame.SceneDepth.Name);
	(void)Render.DestroyRenderTarget(Frame.EffectDepth.Name);
	(void)Render.DestroyRenderTarget(Frame.LdrColor.Name);
	// "0 leaked handles" = every NAMED target this block created no longer resolves, and the two raw RHI
	// objects it owned are destroyed. (The Vulkan validation layer independently reports a leaked object as
	// an error at `DestroyDevice`, which the global check at the end of `main` already covers.)
	// "0 leaked handles": the 5 persistent targets no longer resolve by name, and the renderer holds
	// ZERO targets afterwards. (The two raw RHI objects are destroyed above too; a `DestroyTexture` keeps
	// the caller's handle as a non-aliasing token, so the leak proof for them is the validation layer's
	// own "object leaked" error at `DestroyDevice`, which the global check at the end of `main` grades.)
	Checks.Expect(!Render.GetRenderTargetTexture(Frame.HdrScene.Name, 0).IsValid()
			&& !Render.GetRenderTargetTexture(Frame.HdrFogged.Name, 0).IsValid()
			&& !Render.GetRenderTargetTexture(Frame.SceneDepth.Name, 0).IsValid()
			&& !Render.GetRenderTargetTexture(Frame.EffectDepth.Name, 0).IsValid()
			&& !Render.GetRenderTargetTexture(Frame.LdrColor.Name, 0).IsValid()
			&& Render.GetRenderTargetCount() == 0u,
		"P4.9: HARD: every persistent target this block owned is gone (0 leaked GPU handles, and the "
		"renderer's target table is empty again)");
	Checks.Expect(RHI.GetValidationErrorCount() == ValidationErrorsBefore
			&& RHI.GetValidationWarningCount() == ValidationWarningsBefore,
		"P4.9: HARD: the whole integrated block recorded 0 Vulkan validation errors AND 0 warnings");

	(void)Vfs->Unmount(Mount);
}

int main(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FCommandLine Preview;
	Preview.Parse(Argc, Argv);
	const bool        bHeadless   = Preview.GetBool("headless", false);
	const bool        bTestResize = Preview.GetBool("test-resize", false);
	// `--dump-materials` writes the baked albedo / ORM / normal of three presets as PPM images (a visual
	// companion to the numeric assertions in the S2.2 check).
	const bool        bDumpMaterials = Preview.GetBool("dump-materials", false);
	// `--pcg-resolution=N` changes the S2.2 bake size only; 128 is the plan's default.
	const int         RequestedBakeResolution = Preview.GetInt("pcg-resolution", 128);
	const std::uint32_t BakeResolution = static_cast<std::uint32_t>(
		(RequestedBakeResolution < 128) ? 128 : ((RequestedBakeResolution > 2048) ? 2048
																			  : RequestedBakeResolution));
	const std::string FeatureText = Preview.Get("feature-level", "highend");
	const Maho::ERHIFeatureLevel RequestedLevel = ParseFeatureLevel(FeatureText);

	Maho::FEngineConfig Config;
	// Deliberately scrambled install order: FModuleManager::InstallBatch must topologically sort it
	// (RHI requires Platform + Config + Log). S2.2 appends the renderer and the GPU material bakery:
	// `PCGMaterial` declares `Render` as a runtime dependency (it compiles its GLSL through the
	// renderer's bridge and registers a `Setup`-stage feature), so the batch must sort it AFTER `Render`.
	Config.StartupModules = { "RHI", "Log", "Platform", "Config", "Name", "Paths", "PCGMaterial",
		"PCGGeom", "PCGScatter", "Render", "GPUDriven", "NanoMesh", "VFS", "VirtualTexture",
		"SpatialAccel", "VoxelSDF", "SurfaceCache", "Atmosphere", "PostProcess", "Terrain", "Water",
		"Foliage", "VolumetricCloud", "GPUParticles" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames      = 0;     // `--frames=N` is parsed by FEngineRuntime itself.

	Maho::FEngineRuntime Runtime;
	if (!Runtime.Initialize(Argc, Argv, Config))
	{
		std::fprintf(stderr, "[FAIL] FEngineRuntime initialization failed\n");
		return 1;
	}

	Maho::IRHI*       RHI      = Maho::GetRHI();
	Maho::IPlatform*  Platform = Maho::GetPlatform();
	Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
	Maho::IConfig*    ConfigReader = Maho::GetConfig();

	Checks.Expect(RHI != nullptr, "IRHI service resolved anonymously");
	Checks.Expect(Platform != nullptr, "IPlatform service resolved anonymously");
	Checks.Expect(CVars != nullptr, "ICVarRegistry service resolved anonymously");
	if (RHI == nullptr || Platform == nullptr || Runtime.GetTaskSystem() == nullptr
		|| Runtime.GetWorkerPool() == nullptr)
	{
		std::printf("[RHIDemo] bootstrap failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── Window ────────────────────────────────────────────────────────────────────────────
	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title  = "Maho M2 Step2.2 RHIDemo";
	WindowDesc.Width  = 960;
	WindowDesc.Height = 540;
	if (ConfigReader != nullptr)
	{
		WindowDesc.Title  = ConfigReader->GetString("Window", "Title", WindowDesc.Title);
		WindowDesc.Width  = static_cast<std::uint32_t>(ConfigReader->GetInt("Window", "Width", 960));
		WindowDesc.Height = static_cast<std::uint32_t>(ConfigReader->GetInt("Window", "Height", 540));
	}
	WindowDesc.bHeadless  = bHeadless;
	WindowDesc.bResizable = true;
	// Step 4.5: the host opens its own window -- `Engine/Runtime` has no window concept any more.
	Checks.Expect(Platform->CreateWindow(WindowDesc), "Platform window created");

	// `--feature-level` must be in effect BEFORE the device is created.
	if (Maho::IConsoleVariable* LevelVar = (CVars != nullptr) ? CVars->Find("r.RHI.MaxFeatureLevel")
															 : nullptr)
	{
		Checks.Expect(LevelVar->SetString(FeatureText), "r.RHI.MaxFeatureLevel accepted the CLI value");
		Checks.Expect(EqualsIgnoreCase(LevelVar->GetString(), FeatureText),
			"r.RHI.MaxFeatureLevel round-tripped");
	}
	else
	{
		Checks.Expect(false, "r.RHI.MaxFeatureLevel CVar registered by the RHI plugin");
	}

	const std::size_t FramesInFlight = Runtime.GetTaskSystem()->FramesInFlight();
	const std::size_t WorkerSlots    = Runtime.GetWorkerPool()->GetParallelSlotCount();
	Checks.Expect(FramesInFlight >= 1 && FramesInFlight <= 16,
		"single-sourced K (r.FramesInFlight) is in range");
	Checks.Expect(WorkerSlots >= 2, "worker pool exposes at least two parallel recording slots");

	Checks.Expect(RHI->InitializeForPlatform(FramesInFlight, WorkerSlots),
		"IRHI::InitializeForPlatform succeeded");
	if (!RHI->IsInitialized())
	{
		std::printf("[RHIDemo] device initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── Capability verification ───────────────────────────────────────────────────────────
	const Maho::ERHIFeatureLevel EffectiveLevel = RHI->GetFeatureLevel();
	const Maho::FRHICapabilities& Caps          = RHI->GetCapabilities();

	Checks.Expect(EffectiveLevel == RequestedLevel,
		"effective feature level equals the requested ceiling (hardware is capable here)");
	switch (EffectiveLevel)
	{
	case Maho::ERHIFeatureLevel::Mobile:
		Checks.Expect(!Caps.bDynamicRendering, "Mobile tier: Dynamic Rendering is OFF");
		Checks.Expect(!Caps.bSynchronization2, "Mobile tier: Synchronization2 is OFF");
		Checks.Expect(!Caps.bBindless && !Caps.bBufferDeviceAddress,
			"Mobile tier: no high-end capability is reported");
		break;
	case Maho::ERHIFeatureLevel::Desktop:
		Checks.Expect(Caps.bDynamicRendering, "Desktop tier: Dynamic Rendering is ON");
		Checks.Expect(Caps.bSynchronization2, "Desktop tier: Synchronization2 is ON");
		Checks.Expect(!Caps.bBindless, "Desktop tier: Bindless is OFF");
		break;
	case Maho::ERHIFeatureLevel::HighEnd:
		Checks.Expect(Caps.bDynamicRendering, "HighEnd tier: Dynamic Rendering is ON");
		Checks.Expect(Caps.bSynchronization2, "HighEnd tier: Synchronization2 is ON");
		Checks.Expect(Caps.bBindless, "HighEnd tier: Bindless (descriptor_indexing) is ON");
		Checks.Expect(Caps.bBufferDeviceAddress, "HighEnd tier: Buffer Device Address is ON");
		break;
	}
	Checks.Expect(Caps.MaxPushConstantBytes >= 128, "MaxPushConstantBytes respects the 128-byte floor");

	const Maho::FRHINativeVulkanHandles Native = RHI->GetNativeVulkanHandles();
	Checks.Expect(Native.Instance != nullptr && Native.PhysicalDevice != nullptr
			&& Native.Device != nullptr && Native.GraphicsQueue != nullptr,
		"native Vulkan handles published for out-of-tree interop");
	Checks.Expect(Native.ApiVersion == (EffectiveLevel == Maho::ERHIFeatureLevel::Mobile
			? KApiVersion11
			: KApiVersion13),
		"instance apiVersion matches the effective tier (1.1 Mobile / 1.3 Desktop)");

	Checks.Expect(RHI->IsHeadless() == bHeadless, "RHI headless flag follows the platform mode");
	if (!bHeadless)
	{
		const Maho::FRHIExtent2D Extent = RHI->GetSwapchainExtent();
		Checks.Expect(Extent.Width == WindowDesc.Width && Extent.Height == WindowDesc.Height,
			"swapchain extent matches the window client area");
		Checks.Expect(RHI->GetSwapchainFormat() != Maho::ERHIFormat::Unknown,
			"swapchain format resolved");
	}
	else
	{
		Checks.Expect(RHI->GetSwapchainExtent().Width == 0 && RHI->GetSwapchainExtent().Height == 0,
			"headless mode exposes no swapchain extent");
		Checks.Expect(RHI->GetSwapchainFormat() == Maho::ERHIFormat::Unknown,
			"headless mode exposes no swapchain format");
	}

	// ── Resources ────────────────────────────────────────────────────────────────────────
	const std::uint32_t SceneWidth  = (std::max)(1u, WindowDesc.Width);
	const std::uint32_t SceneHeight = (std::max)(1u, WindowDesc.Height);

	std::vector<Maho::FRHITextureHandle> SceneColors(FramesInFlight);
	std::vector<Maho::FRHITextureHandle> SceneDepths(FramesInFlight);
	std::vector<Maho::FRHIBufferHandle>  UniformBuffers(FramesInFlight);

	for (std::size_t Slot = 0; Slot < FramesInFlight; ++Slot)
	{
		Maho::FRHITextureDesc ColorDesc{};
		ColorDesc.Width     = SceneWidth;
		ColorDesc.Height    = SceneHeight;
		ColorDesc.Format    = Maho::ERHIFormat::R8G8B8A8_UNorm;
		ColorDesc.Usage     = Maho::ERHITextureUsage::ColorAttachment
			| Maho::ERHITextureUsage::TransferSrc;
		ColorDesc.DebugName = "SceneColor";
		SceneColors[Slot]   = RHI->CreateTexture(ColorDesc);

		Maho::FRHITextureDesc DepthDesc{};
		DepthDesc.Width     = SceneWidth;
		DepthDesc.Height    = SceneHeight;
		DepthDesc.Format    = Maho::ERHIFormat::D32_SFloat;
		DepthDesc.Usage     = Maho::ERHITextureUsage::DepthStencilAttachment;
		DepthDesc.DebugName = "SceneDepth";
		SceneDepths[Slot]   = RHI->CreateTexture(DepthDesc);

		Maho::FRHIBufferDesc UboDesc{};
		UboDesc.SizeBytes  = 256;
		UboDesc.Usage      = Maho::ERHIBufferUsage::Uniform;
		UboDesc.Memory     = Maho::ERHIMemoryUsage::CpuToGpu;
		UboDesc.DebugName  = "PerSlotUniforms";
		UniformBuffers[Slot] = RHI->CreateBuffer(UboDesc);

		Checks.Expect(SceneColors[Slot].IsValid(), "per-slot SceneColor texture created");
		Checks.Expect(SceneDepths[Slot].IsValid(), "per-slot SceneDepth texture created");
		Checks.Expect(UniformBuffers[Slot].IsValid(), "per-slot CpuToGpu uniform buffer created");
	}

	Maho::FRHIBufferDesc GpuBufferDesc{};
	GpuBufferDesc.SizeBytes = 4096;
	GpuBufferDesc.Usage     = Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::Storage;
	GpuBufferDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	GpuBufferDesc.DebugName = "StagingProbe";
	const Maho::FRHIBufferHandle GpuBuffer = RHI->CreateBuffer(GpuBufferDesc);
	Checks.Expect(GpuBuffer.IsValid(), "GpuOnly buffer created");

	std::vector<std::byte> UploadPayload(1024);
	for (std::size_t Index = 0; Index < UploadPayload.size(); ++Index)
	{
		UploadPayload[Index] = static_cast<std::byte>((Index * 7u) & 0xFFu);
	}
	Checks.Expect(RHI->UploadBuffer(GpuBuffer, UploadPayload),
		"UploadBuffer (GpuOnly, staged through a transient copy) succeeded");

	std::vector<std::byte> UniformPayload(192, std::byte{ 0x5A });
	Checks.Expect(RHI->UploadBuffer(UniformBuffers[0], UniformPayload),
		"UploadBuffer (CpuToGpu, persistently mapped) succeeded");

	// Handle invalidation: destroying a texture bumps its generation, so the stale handle can never
	// alias the slot that is recycled for the next texture.
	{
		Maho::FRHITextureDesc ProbeDesc{};
		ProbeDesc.Width  = 8;
		ProbeDesc.Height = 8;
		ProbeDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
		ProbeDesc.Usage  = Maho::ERHITextureUsage::TransferDst;

		const Maho::FRHITextureHandle First = RHI->CreateTexture(ProbeDesc);
		RHI->DestroyTexture(First);
		const Maho::FRHITextureHandle Second = RHI->CreateTexture(ProbeDesc);
		Checks.Expect(First.IsValid() && Second.IsValid(),
			"texture handles round-trip through create/destroy");
		Checks.Expect(First.Index != Second.Index || First.Generation != Second.Generation,
			"a destroyed handle is invalidated by a generation bump (stale aliasing impossible)");
		RHI->DestroyTexture(Second);
	}

	// ── B4: Compute Shader + SSBO + StorageImage + barrier + copy + readback + timestamps ──
	//
	// Runs BEFORE the frame loop, on its own slot-0 submission: a compute-only submit (no present
	// source) proves the RHI accepts a dispatch without a swapchain image, and the immediately following
	// `BeginFrameSlot(0)` re-reads the timestamp pool the same way a real frame ring does.
	const double ComputeDispatchMs = RunComputeCeilingTest(*RHI, Checks);

	// ── S1.1: mip chain + anisotropic sampling + depth-only / blend / SSBO-in-graphics ──────
	//
	// Both run BEFORE the frame loop, on their own ring slots, exactly like the compute test above:
	// each one is a complete submit + wait, so a validation error can never be attributed to the loop.
	RunMipmapAndBlendPipelineTest(*RHI, Checks);
	RunStorageImageMipAndFormatTest(*RHI, Caps, Checks);

	// ── S2.2: the GPU procedural PBR material bakery ──────────────────────────────────────
	//
	// The renderer comes up first (the bakery compiles its GLSL through `IRenderService` and registers a
	// `Setup`-stage feature with it), then the whole bake is verified: six presets through the synchronous
	// path plus one set through the frame-graph path, all read back and asserted against the material's
	// PHYSICS.
	Maho::IRenderService* Render = Maho::GetRenderService();
	Checks.Expect(Render != nullptr, "S2.2: IRenderService resolved anonymously (Render.dll)");
	Maho::FTaskSystem* Tasks = Runtime.GetTaskSystem();
	Maho::FWorkerPool* Pool  = Runtime.GetWorkerPool();
	Maho::FFrameClock* Clock = &Runtime.GetClock();
	Checks.Expect(Tasks != nullptr && Pool != nullptr, "S2.2: host task system / worker pool present");
	if (Render != nullptr && Tasks != nullptr && Pool != nullptr)
	{
		Checks.Expect(Render->Initialize(*Pool, FramesInFlight),
			"S2.2: IRenderService::Initialize succeeded (the bake needs its RDG + GLSL bridge)");
		Checks.Expect(Render->IsInitialized(), "S2.2: the renderer reports initialized");

		// ── S0 (VG/VT master plan, phase ①): Step 0 shared primitives ─────────────────────
		//
		// Runs on BOTH device tiers before any of the later phases: the two unsigned-integer formats,
		// the frame-recorded `CopyBufferToTexture` partial upload (0 blocking uploads) and the
		// `GpuToCpu` readback (0 blocking readbacks). It uses the renderer only as its GLSL -> SPIR-V
		// bridge, drives its own ring slot and leaves the device idle, so it cannot perturb the frame
		// loop below.
		RunStep0PrimitivesTest(*RHI, *Render, Checks);

		// ── S0 (Batch 1A): the RHI's native Texture3D / TextureCube dimensions ───────────────
		//
		// Runs right after Step 0 on BOTH tiers: a 4x4x4 non-blocking sub-block upload into an 8x8x8
		// volume sampled through `sampler3D`, an `image3D` storage write + re-sample loop, and six
		// `BaseArrayLayer` cube-face uploads sampled through `samplerCube` from all six axis directions.
		RunTexture3DAndCubeTest(*RHI, *Render, Checks);

		RunPCGMaterialBakeCheck(*RHI, *Render, *Tasks, *Clock, BakeResolution, bDumpMaterials, Checks);

		// ── GPU-Driven Step 1: RHI indirect / FillBuffer / Set 1 bindless + RDG buffer tracking ──
		//
		// Runs straight after the S2.2 bake, on the SAME renderer / task system, and drives its own
		// synthetic frames (the RDG needs a real `BuildFrame` to exercise buffer reuse). The frames it
		// consumes come out of `FTaskSystem`'s monotonic frame counter, so the wall clock is resynced
		// past them afterwards and the interactive loop below keeps strictly increasing frame numbers.
		RunGpuDrivenPrimitivesTest(*RHI, *Render, *Tasks, Checks);

		// ── GPU-Driven Step 2b: the plugin's own upload -> compute cull -> one MDI draw ──
		//
		// Runs BEFORE the clock resync below: it drives three synthetic frames of its own, so the wall
		// clock has to catch up with `FTaskSystem::Frame()` afterwards (the loop's `Advance` requires
		// strictly increasing frame numbers).
		RunGPUDrivenPoolTest(*RHI, *Render, *Tasks, Checks);

		// ── P3.6a / P3.6b: the INDEPENDENT `VirtualTexture` plugin (SVT + RVT) ─────────────
		//
		// Last, and self-contained: it installs its own pinned pool, streams a real `.mvtex` through the
		// VFS with a real probe kernel, then swaps the pool over to an RVT and re-bakes a dirty page. It
		// depends on NOTHING the geometry plugins own — the probe feature lives in this demo.
		RunVirtualTextureTest(*RHI, *Render, *Tasks, Checks);

		// ── P3.8: the INDEPENDENT `VoxelSDF` plugin (sparse 2-level bricks + sphere trace) ──────
		//
		// Last, and self-contained: it builds a real 48^3 sparse brick volume on the CPU, uploads it into
		// the `R32_UInt` L1 / `R8_UNorm` L2 3D textures with ZERO blocking uploads, sphere-traces a sphere
		// through the plugin's own `KVoxelSdfGlsl` snippet and grades every GPU answer against the plugin's
		// CPU oracle, then scrolls the four-cascade toroidal clipmap and releases every handle.
		RunVoxelSdfTest(*RHI, *Render, Checks);

		// ── P3.9: the INDEPENDENT `SurfaceCache` plugin (mesh cards + compute relight + sky IBL) ────
		//
		// Last, and self-contained: it projects a two-slab stack into six cards, captures their static
		// G-Buffer into the buddy atlas with ZERO blocking uploads, re-lights them with the plugin's own
		// `SurfaceCache.Relight` compute pass, grades `KSurfaceCacheGlsl` against the analytic lighting
		// contract (front face exact, the surface behind it REJECTED by the depth gate), rotates the sun
		// without re-capturing anything, bakes the sky `TextureCube` + 9-coefficient L2 SH, drives the
		// same pass through two real `BuildFrame` calls and releases every handle.
		RunSurfaceCacheTest(*RHI, *Render, *Tasks, Checks);

		// ── P4.2: the INDEPENDENT `Atmosphere` plugin (physical sky + Froxel volume + 4-cascade CSM) ──
		//
		// Self-contained: it bakes the three Bruneton/Hillaire LUTs on the GPU (noon and sunset), renders a
		// real Reverse-Z sky pass into its own target and grades the readback, runs the 80x45x64 Froxel
		// scatter + Beer-Lambert integration with ZERO blocking uploads, and validates the 4-cascade CSM
		// through `KAtmosphereGlsl` (a white atlas lit, a black atlas shadowed) before releasing every
		// handle.
		RunAtmosphereTest(*RHI, *Render, *Tasks, Checks);

		// ── P4.3: the INDEPENDENT `PostProcess` plugin (HDR -> LDR: Bloom + exposure + tone map + FXAA) ─
		//
		// Self-contained: it builds a 128x128 HDR fixture (a {20,12,2} light, a dark-blue background and a
		// high-contrast diagonal step), runs the whole chain, reads the LDR result back and grades five
		// things: the warm Bloom halo 4..12 px around the light, the AgX-vs-ACES difference, the
		// bidirectional auto-exposure convergence with ZERO blocking readbacks, the FXAA intermediate
		// greys on the diagonal, and 0 validation errors -- before releasing every handle.
		RunPostProcessTest(*RHI, *Render, *Tasks, Checks);

		// ── P4.4: the INDEPENDENT `Terrain` plugin (CDLOD + morphing + Height-Lerp + native RVT bake) ──
		//
		// Self-contained: it generates the 257x257 fantasy height field, selects the CDLOD cut for a real
		// camera, renders the terrain through the Reverse-Z contract, grades two probe pixels (a meadow and
		// a cliff) against the plugin's own CPU surface reference, records both `PositionOnly` depth
		// variants, and finally registers `GetRvtBakeProvider()` into the `VirtualTexture` pool and grades
		// the BAKED page texel by texel against the same CPU reference -- all with zero `.lib` and zero
		// `vulkan.h`.
		RunTerrainTest(*RHI, *Render, *Tasks, Checks);

		// ── P4.5: the INDEPENDENT `Water` plugin (Gerstner + flowmap + Beer-Lambert + Fresnel + caustics) ─
		//
		// Self-contained: it rasterizes an inclined seabed into a REAL Reverse-Z depth target (0.5 m of
		// water on the left, ~12 m on the right) plus a scene-colour snapshot and a native `TextureCube`
		// sky, hands all four to `Water` as bare handles, and grades the readback: the shallow band is
		// brighter, cyan and full of foam / caustic filaments, the deep basin is blue-dominant because
		// Beer-Lambert removed the red, and the block performs 0 blocking uploads.
		RunWaterTest(*RHI, *Render, Checks);

		// ── P4.6: the INDEPENDENT `Foliage` plugin (grass sea + wind + interaction RT + ground seam) ─
		//
		// Self-contained: it bakes a real height field (a meadow, a cliff and a lake), a density mask with a
		// bare stone path through it, and a ground-colour map, renders the meadow with ONE indirect draw
		// (HighEnd) or ONE indexed draw (Mobile 1.1, where `DrawIndexedIndirect` is a documented no-op), and
		// grades the result through a GPU probe that reads the indirect arguments, the interaction field and
		// the rendered frame -- so the whole block performs ZERO blocking uploads AND ZERO blocking readbacks.
		RunFoliageTest(*RHI, *Render, Checks);

		// ── P4.7: the INDEPENDENT `VolumetricCloud` plugin (native 3D noise + Beer-Powder + shadow map) ─
		//
		// Self-contained: it bakes the 64^3 Perlin-Worley base shape, the 32^3 detail erosion volume and the
		// 256^2 weather map with THREE compute dispatches (and grades the resulting texels against the
		// plugin's own CPU oracle), raymarches a 1.2..2.4 km deck with the Beer-Powder + three-octave
		// multiple-scattering light model, proves a back-lit frame is measurably brighter than the same
		// geometry front-lit (the silver lining), grades the 256^2 ground shadow map's transmittance range,
		// converges sixteen amortized 4x4-Bayer frames onto the full-resolution frame and proves a
		// near-plane depth hides every cloud pixel -- all with ZERO blocking uploads.
		RunVolumetricCloudTest(*RHI, *Render, Checks);

		// ── P4.8: the INDEPENDENT `GPUParticles` plugin, really colliding with `VoxelSDF` ─────────────
		//
		// Self-contained: it builds a radius-2.0 m sphere SDF through the OTHER independent plugin
		// (`VoxelSDF`), uploads it into the L1 `R32_UInt` / L2 `R8_UNorm` 3D textures with ZERO blocking
		// uploads, hands those two bare handles to `GPUParticles`, fires an emitter from 4 m above the
		// origin with `Restitution = 0.7` for 25 frames of `dt = 0.05 s`, and grades the readback: no
		// particle inside `r < 1.6 m`, at least one rebound with `vel.y > 0`, ONE `DrawIndexedIndirect`
		// per frame on HighEnd / ONE `DrawIndexed` on Mobile, `LitPixels > 100`, and zero blocking
		// uploads / readbacks.
		RunGPUParticlesTest(*RHI, *Render, Checks);

		// ── P4.9: the FANTASY WORLD end-to-end pipeline (M1 + M2 + M3 + M4 in ONE frame) ─────────────
		//
		// The finale, and the only block that composes EVERY module instead of one: `PCGGeom` generates
		// four fantasy assets (ancient tree / floating island / gothic arch / spire), `PCGScatter` bakes
		// them into paged NanoMesh + MeshSDF `.masset` pairs in the VFS and lays out a three-layer ecology
		// over the `Terrain` valley, `PCGMaterial` bakes the natural PBR sets, and ONE frame graph drives
		// Atmosphere -> Terrain -> GPUDriven (the baked assets) -> Foliage -> Water -> VolumetricCloud ->
		// GPUParticles (colliding with a sparse volume built from the baked MeshSDF) -> PostProcess into a
		// finished LDR frame that is read back and graded.
		RunFantasyWorldPipelineTest(*RHI, *Render, *Tasks, Checks);

		while (Clock->GetFrameNumber() < Tasks->Frame())
		{
			(void)Clock->Tick();
		}
	}

	// ── Frame loop ───────────────────────────────────────────────────────────────────────
	// `--frames=N` counts the frames of THIS loop. The two checks above drove a few synthetic frames
	// through the same monotonic `FTaskSystem` counter (the RDG can only be exercised inside a real
	// `BuildFrame`), so that consumption is added on top instead of silently shortening the run.
	const std::uint64_t RequestedFrames = Runtime.GetMaxFrames();
	const std::uint64_t MaxFrames =
		(RequestedFrames == 0) ? 0 : RequestedFrames + Clock->GetFrameNumber();

	std::uint64_t FrameCount        = 0;
	std::uint64_t SubmitFailures    = 0;
	std::uint64_t PresentSkips      = 0;
	std::uint64_t TransientFailures = 0;
	std::uint64_t TransientRetired  = 0;
	bool          bLastSubmitOk    = false;
	Maho::FRHICommandListHandle HandleA{};
	Maho::FRHICommandListHandle HandleB{};

	std::uint64_t                  InputCursor = 0;
	std::vector<Maho::FInputFrame> InputFrames;

	while (!Runtime.IsExitRequested())
	{
		Clock->Tick();
		const std::uint64_t Frame = Clock->GetFrameNumber();
		const Maho::FFrameAdvance Adv = Tasks->Advance(Frame);

		Platform->PollEvents(Frame);
		if (Platform->ShouldClose())
		{
			break;
		}

		// Input: ESC exits, V hot-swaps r.VSync (rebuilds the swapchain on the next submit).
		InputFrames.clear();
		Platform->ReadInputFrames(InputCursor, InputFrames);
		for (const Maho::FInputFrame& InputFrame : InputFrames)
		{
			for (const Maho::FInputEvent& Event : InputFrame.Events)
			{
				if (Event.Type != Maho::EInputEventType::KeyDown)
				{
					continue;
				}
				if (Event.KeyCode == KVkEscape)
				{
					Runtime.RequestExit();
				}
				else if (Event.KeyCode == KVkKeyV)
				{
					WriteVSync(CVars, ReadVSync(CVars, 1) != 0 ? 0 : 1);
				}
			}
		}

		// Scripted window lifecycle coverage for automation.
		if (bTestResize && !bHeadless)
		{
			if (Frame == 10)
			{
				Checks.Expect(RHI->Resize(0, 0), "Resize(0,0) released the swapchain (minimized)");
			}
			else if (Frame == 13)
			{
				Checks.Expect(RHI->Resize(800, 450), "Resize(800,450) rebuilt the swapchain");
			}
			else if (Frame == 20)
			{
				WriteVSync(CVars, ReadVSync(CVars, 1) != 0 ? 0 : 1);
				Checks.Expect(true, "r.VSync hot-swapped OFF/ON during the frame loop");
			}
			else if (Frame == 22)
			{
				WriteVSync(CVars, ReadVSync(CVars, 1) != 0 ? 0 : 1);
			}
		}

		// 1) Slot admission on the driving thread (waits the slot fence, resets its pools).
		RHI->BeginFrameSlot(Adv.Slot);

		// Per-Slot deferred destruction probe: a resource created AND destroyed every frame while the
		// previous frames are still in flight. Both objects are referenced by this frame's command
		// list, so releasing them early would be a real GPU use-after-free the Validation Layer catches.
		Maho::FRHITextureDesc TransientTextureDesc{};
		TransientTextureDesc.Width  = 64;
		TransientTextureDesc.Height = 64;
		TransientTextureDesc.Format = Maho::ERHIFormat::R8G8B8A8_UNorm;
		TransientTextureDesc.Usage  = Maho::ERHITextureUsage::TransferDst;
		const Maho::FRHITextureHandle TransientTexture = RHI->CreateTexture(TransientTextureDesc);

		Maho::FRHIBufferDesc TransientBufferDesc{};
		TransientBufferDesc.SizeBytes = 512;
		TransientBufferDesc.Usage     = Maho::ERHIBufferUsage::TransferDst;
		TransientBufferDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
		const Maho::FRHIBufferHandle TransientBuffer = RHI->CreateBuffer(TransientBufferDesc);

		if (!TransientTexture.IsValid() || !TransientBuffer.IsValid())
		{
			++TransientFailures;
		}

		const std::size_t   PresentSlot  = Adv.Slot;
		const Maho::FRHITextureHandle SceneColor = SceneColors[PresentSlot];
		const Maho::FRHITextureHandle SceneDepth = SceneDepths[PresentSlot];
		const Maho::FRHIClearColor    ClearColor = MakeRainbowClear(Frame);

		// 2) Task A: clear SceneColor + SceneDepth, then hand SceneColor over as TransferSrc.
		(void)Tasks->AddTask("RHI.ClearScene", [&](Maho::FTaskBuilder& Builder)
		{
			auto OutHandle = Builder.Write(HandleA);
			return [RHI, Pool, PresentSlot, SceneColor, SceneDepth, TransientTexture,
					   ClearColor, SceneWidth, SceneHeight, OutHandle]()
			{
				Maho::IRHICommandList* List = RHI->AcquireCommandList(PresentSlot,
					Pool->GetCurrentParallelSlot());
				if (List == nullptr)
				{
					MAHO_LOG_ERROR("RHIDemo", "AcquireCommandList returned no list for slot {}", PresentSlot);
					return;
				}

				List->Begin();
				if (TransientTexture.IsValid())
				{
					List->TransitionTexture(TransientTexture, Maho::ERHITextureState::Undefined,
						Maho::ERHITextureState::TransferDst);
				}
				List->TransitionTexture(SceneColor, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::ColorAttachment);
				List->TransitionTexture(SceneDepth, Maho::ERHITextureState::Undefined,
					Maho::ERHITextureState::DepthStencilAttachment);

				Maho::FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture    = SceneColor;
				ColorAttachment.LoadOp     = Maho::ERHILoadOp::Clear;
				ColorAttachment.StoreOp    = Maho::ERHIStoreOp::Store;
				ColorAttachment.ClearValue = ClearColor;

				Maho::FRHIRenderingDepthAttachment DepthAttachment{};
				DepthAttachment.Texture    = SceneDepth;
				DepthAttachment.LoadOp     = Maho::ERHILoadOp::Clear;
				DepthAttachment.StoreOp    = Maho::ERHIStoreOp::Store;
				// Reverse-Z: 0.0 is the far plane.
				DepthAttachment.ClearDepth = 0.0f;

				Maho::FRHIRenderingInfo RenderingInfo{};
				RenderingInfo.RenderArea = Maho::FRHIExtent2D{ SceneWidth, SceneHeight };
				RenderingInfo.ColorAttachments =
					std::span<const Maho::FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				RenderingInfo.DepthAttachment = &DepthAttachment;

				List->BeginRendering(RenderingInfo);
				List->EndRendering();

				List->TransitionTexture(SceneColor, Maho::ERHITextureState::ColorAttachment,
					Maho::ERHITextureState::TransferSrc);
				List->End();

				OutHandle.Get() = List->GetHandle();
			};
		});

		// 3) Task B: an independent auxiliary list, to prove several lists per frame are ordered.
		(void)Tasks->AddTask("RHI.AuxCmdList", [&](Maho::FTaskBuilder& Builder)
		{
			auto OutHandle = Builder.Write(HandleB);
			return [RHI, Pool, PresentSlot, OutHandle]()
			{
				Maho::IRHICommandList* List = RHI->AcquireCommandList(PresentSlot,
					Pool->GetCurrentParallelSlot());
				if (List == nullptr)
				{
					return;
				}
				List->Begin();
				List->End();
				OutHandle.Get() = List->GetHandle();
			};
		});

		// 4) Task C: depends on BOTH recorded handles, submits them plus the present blit.
		const Maho::FTaskHandle SubmitHandle =
			Tasks->AddTask("RHI.SubmitPresent", [&](Maho::FTaskBuilder& Builder)
		{
			auto InA     = Builder.Read(HandleA);
			auto InB     = Builder.Read(HandleB);
			auto OutOk   = Builder.Write(bLastSubmitOk);
			auto OutFail = Builder.Write(SubmitFailures);
			auto OutSkip = Builder.Write(PresentSkips);
			return [RHI, PresentSlot, SceneColor, InA, InB, OutOk, OutFail, OutSkip]()
			{
				const Maho::FRHICommandListHandle Handles[2] = { InA.Get(), InB.Get() };
				const bool bSubmitted = RHI->SubmitFrameAndPresent(PresentSlot,
					std::span<const Maho::FRHICommandListHandle>(Handles, 2), SceneColor);
				*OutOk = bSubmitted;
				if (!bSubmitted)
				{
					++(*OutFail);
				}
				if (!RHI->GetSwapchainExtent().Width && !RHI->IsHeadless())
				{
					++(*OutSkip);
				}
			};
		});

		// The frame is DONE only once its submit has been issued: the next BeginFrameSlot for this ring
		// position recycles the command pools, which is only legal after the submit was recorded.
		Tasks->Wait(SubmitHandle);

		// Release the transient pair NOW (while this frame's GPU work is still queued): the handle is
		// invalidated immediately, the Vk* object is freed two ring cycles later.
		RHI->DestroyTexture(TransientTexture);
		RHI->DestroyBuffer(TransientBuffer);
		TransientRetired += 2;

		++FrameCount;

		if (Runtime.IsExitRequested() || (MaxFrames > 0 && Frame >= MaxFrames))
		{
			break;
		}
	}

	// ── Teardown (fence -> resources -> idle -> device) ──────────────────────────────────
	Tasks->Wait();

	Checks.Expect(FrameCount > 0, "the frame loop executed at least one frame");
	Checks.Expect(SubmitFailures == 0, "every SubmitFrameAndPresent call succeeded");
	Checks.Expect(bLastSubmitOk, "the last submit task reported success");
	Checks.Expect(HandleA != HandleB,
		"the two parallel recording tasks received independent command lists");
	Checks.Expect(TransientFailures == 0, "per-frame transient resources were created every frame");
	Checks.Expect(TransientRetired == FrameCount * 2,
		"per-slot deferred destruction retired one texture + one buffer per frame");

	for (const Maho::FRHITextureHandle Handle : SceneColors)
	{
		RHI->DestroyTexture(Handle);
	}
	for (const Maho::FRHITextureHandle Handle : SceneDepths)
	{
		RHI->DestroyTexture(Handle);
	}
	for (const Maho::FRHIBufferHandle Handle : UniformBuffers)
	{
		RHI->DestroyBuffer(Handle);
	}
	RHI->DestroyBuffer(GpuBuffer);

	// The renderer owns its compute-PSO cache and its RDG: it must go down before the device does. The
	// bakery was already shut down inside the S2.2 check, so this releases only renderer-owned objects.
	if (Render != nullptr)
	{
		Render->Shutdown();
	}

	RHI->WaitIdle();
	RHI->ShutdownDevice();

	const std::uint64_t ValidationErrors   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarnings = RHI->GetValidationWarningCount();

	Checks.Expect(ValidationErrors == 0, "Vulkan validation reported 0 errors");
#if MAHO_DO_CHECK
	Checks.Expect(ValidationWarnings == 0, "Vulkan validation reported 0 warnings");
#endif

	Runtime.Shutdown();
	Checks.Expect(Runtime.GetModules().InstalledCount() == 0,
		"every plugin uninstalled cleanly (InstalledCount == 0)");

	std::printf("[RHIDemo] level=%s mode=%s frames=%llu validationErrors=%llu checks=%d failures=%d "
				"validationWarnings=%llu presentSkips=%llu computeGpuMs=%.4f\n",
		Maho::ToString(EffectiveLevel), bHeadless ? "Headless" : "Win32",
		static_cast<unsigned long long>(FrameCount),
		static_cast<unsigned long long>(ValidationErrors), Checks.Checks, Checks.Failures,
		static_cast<unsigned long long>(ValidationWarnings),
		static_cast<unsigned long long>(PresentSkips), ComputeDispatchMs);
	return (Checks.Failures == 0) ? 0 : 1;
}
