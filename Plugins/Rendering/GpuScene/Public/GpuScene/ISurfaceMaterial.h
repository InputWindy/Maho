/// Compact material GBuffer built from the resolved surface, depth, scene,
/// geometry and virtual textures. See docs/ue_distill/
/// RenderGpuScenePbrMaterial_UE56_DISTILL.md and docs/RENDER_SURFACE_RESOLVE.md.
///
/// The legacy 8-word surface pixels and 16-word surface records stay
/// untouched. This independent publication only runs when the caller enables
/// PBR material shading, and direct/indirect lighting consume the same
/// immutable frame.
#pragma once

#include <GpuScene/ISurfaceResolve.h>

namespace Maho::GpuScene
{
/// Version of the material GBuffer ABI. The header is one 64 B cache line;
/// every pixel is two uvec4 (32 B), so a 32 B pixel never splits a cache line.
inline constexpr U32 KMaterialGBufferVersion = 1;
inline constexpr U32 KMaterialHeaderWords = 32;
inline constexpr U32 KMaterialGBufferWords = 8;
/// Material.Temp is five uvec4 per pixel: material identity + flags, world
/// normal, tangent with handedness, UV + dUV/dx, dUV/dy. Only the first 17
/// words are used; the last three align the record to five uvec4.
inline constexpr U32 KMaterialTempWords = 20;

/// Per-view material switches. The defaults keep the legacy pipeline exactly
/// unchanged: Enabled=false publishes no material pass at all.
struct FPbrShadingDesc
{
	bool Enabled = false;
	/// Kulla-Conty style multiple-scatter compensation and energy preservation
	/// (UE ShadingEnergyConservationTemplate.ush). false = old UE default.
	bool EnergyConservation = true;
	/// Multiplier applied to the tangent-space XY of a normal map before the
	/// Z component is reconstructed (UE UnpackNormalMap + material strength).
	float NormalMapStrength = 1.0f;
	/// Upper bound of the linear HDR emissive written into the GBuffer
	/// (UE BasePassPixelShader.usf MaterialMaxEmissiveValue).
	float MaxEmissiveValue = 512.0f;

	[[nodiscard]] bool operator==(const FPbrShadingDesc&) const noexcept = default;
};

/// Count buffers (Report, Temp, GBuffer) and passes (Report reset, Resolve,
/// Shade). A disabled material adds neither.
[[nodiscard]] inline constexpr FRDGPlan MaterialPlan(bool Enabled)
{
	return Enabled ? FRDGPlan{3,0,3} : FRDGPlan{0,0,0};
}

namespace Detail::Material { struct FMaterialRecording; }

/// One material GBuffer publication. Report and GBuffer are graph-local;
/// Readback names the persistent completion ring. Inspect additionally copies
/// the GBuffer words for diagnostic tests; production only copies the fixed
/// header (Report).
struct FMaterialGBufferFrame
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{}, ReadbackBytes{};
	U32 View{}, Width{}, Height{};
	bool Inspect{};
	FPbrShadingDesc Desc{};
	FRDGBufferHandle Report, GBuffer;
	PageStreaming::FTransferTicket Readback;
	std::shared_ptr<const Detail::Material::FMaterialRecording> Recording;

	[[nodiscard]] bool operator==(const FMaterialGBufferFrame&) const noexcept = default;
};

/// Header words: 0 version, 1 view, 2 width, 3 height, 4..9 the three snapshot
/// pairs, 10 fault, 11 reserved, 12 covered, 13 background, 14 normal mapped,
/// 15 ORM sampled, 16 emissive lit, 17 foliage pixels, 18 clear coat pixels,
/// 19 texture samples, 20 texture requests, 21 texture misses, 22..23 reserved,
/// 24..31 role samples in ETextureRoleType order.
///
/// GBuffer is row-major, eight uints per pixel (two uvec4), only when Inspect
/// requested it. Covered pixels carry flag bit 0 in Data1.w; background pixels
/// are all zero. Data0.x = sRGB8 BaseColor + AO; Data0.y = Metallic, Specular,
/// Roughness, ShadingModelType low nibble over 255; Data0.z = 16:16 octahedral
/// world normal; Data0.w = Emissive.rg; Data1.x = Emissive.b + Custom0;
/// Data1.y = Custom1 + Custom2; Data1.z = Custom3 + 0; Data1.w = flags
/// (bit0 covered, bit1 front facing, bit2 two sided, bit3 normal map, bit4 ORM,
/// bit5 emissive, bit6 clear coat, bit7 unlit, bit8 FPbrShadingDesc::EnergyConservation).
struct FMaterialGBufferResult
{
	U64 SceneSnapshot{}, GeometrySnapshot{}, TextureSnapshot{};
	U32 Version{}, View{}, Width{}, Height{}, Fault{};
	U32 Covered{}, Background{}, NormalMapped{}, OrmSampled{}, EmissiveLit{};
	U32 FoliagePixels{}, ClearCoatPixels{};
	U32 TextureSamples{}, TextureRequests{}, TextureMisses{};
	std::array<U32,KTextureRoles> RoleSamples{};

	std::array<U32,KMaterialHeaderWords> Header{};
	std::vector<U32> GBuffer;
};

/// One material builder per concurrent view. Record on the same graph as the
/// depth and surface publishers, after SurfaceResolve and before direct or
/// indirect lighting. Enabling the material is the caller's decision: when
/// FPbrShadingDesc::Enabled is false no pass, buffer or readback ticket exists.
class ISurfaceMaterial
{
public:
	virtual ~ISurfaceMaterial() = default;
	/// MaxPixels bounds Width*Height and must fit one 128 MiB GBuffer and one
	/// Material.Temp. AllowInspection allows Record(Inspect=true) and reserves
	/// the GBuffer readback copy; production keeps only the header transfer.
	[[nodiscard]] virtual bool Initialize(U32 MaxPixels,bool AllowInspection,std::string& Error) = 0;
	/// Depth and Surface must be the untouched frames of the same camera,
	/// scene, geometry and texture publication in this graph. Desc::Enabled
	/// must be true; NormalMapStrength and MaxEmissiveValue must be finite.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,const FView& Camera,
		const FDepthFrame& Depth,const FSurfaceFrame& Surface,const FPbrShadingDesc& Desc,bool Inspect,
		FMaterialGBufferFrame& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Ready(const FMaterialGBufferFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Matches(const FMaterialGBufferFrame& Frame,const FRHIFrameReceipt& Receipt) const = 0;
	/// Consume once after completion. A fault, a count mismatch or an invalid
	/// background pixel invalidates the whole submission.
	[[nodiscard]] virtual bool Consume(const FMaterialGBufferFrame& Frame,FMaterialGBufferResult& Out,
		std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
