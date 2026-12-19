/// Internal GPU layout + CPU mirrors for the sorted forward translucent /
/// single-layer-water pass. The public contract lives in
/// <GpuScene/ITranslucentPass.h>.
#pragma once

#include <GpuScene/ITranslucentPass.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Maho::GpuScene::Detail::Translucent
{
// The generated headers are included inside this namespace, exactly like
// GpuSceneModule.cpp includes its block headers. They own the C++/GLSL layout.
#include "TranslucentFrame.generated.h"
#include "TranslucentItem.generated.h"
#include "TranslucentVertex.generated.h"
#include "TranslucentWork.generated.h"
#include "TranslucentCopyWork.generated.h"

/// std140 mirror of the `TranslucentFrame` uniform block. FMat4 is column-major
/// (16 floats), so the byte layout matches GLSL mat4 directly.
struct FTranslucentFrameUniform
{
	FMat4 ViewProj{};
	FMat4 ViewRotation{};
	FVec4 CameraPosition{};
	FVec4 DepthParams{};
	FVec4 Ambient{};
	FVec4 SunColorIntensity{};
	FVec4 SunDirection{};
	FVec4 FogDensityParams{};
	FVec4 FogInscattering{};
	FVec4 FogSunDirection{};
	FVec4 FogSunInscattering{};
	FVec4 AerialPerspectiveColor{};
	FVec4 AerialPerspectiveExtinction{};
	FVec4 FroxelZParams{};
	FVec4 ApZParams{};
	FVec4 FogFlags{};
	FVec4 Viewport{};
	FVec4 ViewForward{};
	FVec4 PassFlags{};
	FVec4 JitterPixels{};
};

static_assert(KTranslucentFrameBlockBytes == sizeof(FTranslucentFrameUniform),
	"TranslucentFrame CPU/GPU size mismatch");
static_assert(KTranslucentFrameOffset_ViewProj == offsetof(FTranslucentFrameUniform, ViewProj));
static_assert(KTranslucentFrameOffset_ViewRotation == offsetof(FTranslucentFrameUniform, ViewRotation));
static_assert(KTranslucentFrameOffset_CameraPosition == offsetof(FTranslucentFrameUniform, CameraPosition));
static_assert(KTranslucentFrameOffset_DepthParams == offsetof(FTranslucentFrameUniform, DepthParams));
static_assert(KTranslucentFrameOffset_Ambient == offsetof(FTranslucentFrameUniform, Ambient));
static_assert(KTranslucentFrameOffset_SunColorIntensity == offsetof(FTranslucentFrameUniform, SunColorIntensity));
static_assert(KTranslucentFrameOffset_SunDirection == offsetof(FTranslucentFrameUniform, SunDirection));
static_assert(KTranslucentFrameOffset_FogDensityParams == offsetof(FTranslucentFrameUniform, FogDensityParams));
static_assert(KTranslucentFrameOffset_FogInscattering == offsetof(FTranslucentFrameUniform, FogInscattering));
static_assert(KTranslucentFrameOffset_FogSunDirection == offsetof(FTranslucentFrameUniform, FogSunDirection));
static_assert(KTranslucentFrameOffset_FogSunInscattering == offsetof(FTranslucentFrameUniform, FogSunInscattering));
static_assert(KTranslucentFrameOffset_AerialPerspectiveColor == offsetof(FTranslucentFrameUniform, AerialPerspectiveColor));
static_assert(KTranslucentFrameOffset_AerialPerspectiveExtinction == offsetof(FTranslucentFrameUniform, AerialPerspectiveExtinction));
static_assert(KTranslucentFrameOffset_FroxelZParams == offsetof(FTranslucentFrameUniform, FroxelZParams));
static_assert(KTranslucentFrameOffset_ApZParams == offsetof(FTranslucentFrameUniform, ApZParams));
static_assert(KTranslucentFrameOffset_FogFlags == offsetof(FTranslucentFrameUniform, FogFlags));
static_assert(KTranslucentFrameOffset_Viewport == offsetof(FTranslucentFrameUniform, Viewport));
static_assert(KTranslucentFrameOffset_ViewForward == offsetof(FTranslucentFrameUniform, ViewForward));
static_assert(KTranslucentFrameOffset_PassFlags == offsetof(FTranslucentFrameUniform, PassFlags));
static_assert(KTranslucentFrameOffset_JitterPixels == offsetof(FTranslucentFrameUniform, JitterPixels));

/// std430 mirror of one `TTranslucentItem` record.
struct FTranslucentItemGpu
{
	FVec4 BaseColor{};           // rgb + opacity
	FVec4 Emissive{};            // rgb + spare
	FVec4 Surface{};             // IOR, refraction strength, roughness, F0
	FVec4 WaterAbsorption{};     // rgb + water IOR
	FVec4 WaterScattering{};     // rgb + water refraction strength
	FVec4 WaterSurface{};        // water roughness, water F0, depth fade, underwater scale
	U32 SurfaceType{};
	U32 BlendType{};
	U32 TwoSided{};
	U32 CameraUnderWater{};
};

static_assert(KTranslucentItemStride_Items == sizeof(FTranslucentItemGpu),
	"TTranslucentItem CPU/GPU stride mismatch");
static_assert(KTranslucentItemOffset_Items_BaseColor == offsetof(FTranslucentItemGpu, BaseColor));
static_assert(KTranslucentItemOffset_Items_Emissive == offsetof(FTranslucentItemGpu, Emissive));
static_assert(KTranslucentItemOffset_Items_Surface == offsetof(FTranslucentItemGpu, Surface));
static_assert(KTranslucentItemOffset_Items_WaterAbsorption == offsetof(FTranslucentItemGpu, WaterAbsorption));
static_assert(KTranslucentItemOffset_Items_WaterScattering == offsetof(FTranslucentItemGpu, WaterScattering));
static_assert(KTranslucentItemOffset_Items_WaterSurface == offsetof(FTranslucentItemGpu, WaterSurface));
static_assert(KTranslucentItemOffset_Items_SurfaceType == offsetof(FTranslucentItemGpu, SurfaceType));
static_assert(KTranslucentItemOffset_Items_BlendType == offsetof(FTranslucentItemGpu, BlendType));
static_assert(KTranslucentItemOffset_Items_TwoSided == offsetof(FTranslucentItemGpu, TwoSided));
static_assert(KTranslucentItemOffset_Items_CameraUnderWater == offsetof(FTranslucentItemGpu, CameraUnderWater));

/// std430 mirror of one `TTranslucentVertex` record.
struct FTranslucentVertexGpu
{
	FVec4 Position{}; // xyz + 1
	FVec4 Normal{};   // xyz + 0
	FVec4 Uv{};       // xy + spare
	FVec4 Color{};    // rgba
};

static_assert(KTranslucentVertexStride_Vertices == sizeof(FTranslucentVertexGpu),
	"TTranslucentVertex CPU/GPU stride mismatch");
static_assert(KTranslucentVertexOffset_Vertices_Position == offsetof(FTranslucentVertexGpu, Position));
static_assert(KTranslucentVertexOffset_Vertices_Normal == offsetof(FTranslucentVertexGpu, Normal));
static_assert(KTranslucentVertexOffset_Vertices_Uv == offsetof(FTranslucentVertexGpu, Uv));
static_assert(KTranslucentVertexOffset_Vertices_Color == offsetof(FTranslucentVertexGpu, Color));

static_assert(KTranslucentCopyWorkBlockBytes == 8u, "Translucent.Copy push block is width + height");
static_assert(KTranslucentWorkBlockBytes == 4u, "Translucent.Forward push block is one item index");
static_assert(std::is_trivially_copyable_v<FTranslucentFrameUniform>);
static_assert(std::is_trivially_copyable_v<FTranslucentItemGpu>);
static_assert(std::is_trivially_copyable_v<FTranslucentVertexGpu>);
} // namespace Maho::GpuScene::Detail::Translucent
