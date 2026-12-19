/// One immutable resource revision, one ordered graphics queue.
/// See docs/ue_distill/RenderGpuScene.md and RenderSubmission.md.
#pragma once

#include <GeometryGpu/IGeometryResidency.h>
#include <Math/IMath.h>
#include <TextureGpu/ITextureGpu.h>

namespace Maho::GpuScene
{
using U32 = std::uint32_t;
using U64 = std::uint64_t;
inline constexpr U32 KInvalid = UINT32_MAX;
inline constexpr U32 KSceneVersion = 1;

/// Count the scene table and publication, optional first upload and row
/// initialization, optional changes and inspection with their transfers.
/// Pass Scatter=true when the prepared batch may produce writes.
[[nodiscard]] inline constexpr FRDGPlan ScenePlan(bool Bootstrap,bool Scatter,bool Inspect)
{
	return {1u+Bootstrap+2u*Scatter+2u*Inspect,0,1u+2u*Bootstrap+2u*Scatter+3u*Inspect};
}

struct FGuid
{
	U64 High{}, Low{};
};

/// Geometry indices are the indices passed to IGeometryResidency.
struct FGeometry
{
	U64 Generation{};
	std::vector<U32> SectionSlots; // in GPAG section order, may repeat
};

enum class ETextureRoleType : U32 { Albedo, Normal, Orm, Emissive, Roughness, Metallic, AmbientOcclusion, Ramp, Count };
inline constexpr U32 KTextureRoles = static_cast<U32>(ETextureRoleType::Count);

struct FTextureRef
{
	U32 Resource = KInvalid; // ITextureResidency index, not a scene resource index
	U32 Layer{};
	U64 Generation{};
};

struct FMaterial
{
	U32 BlendModeType{};
	bool TwoSided{}, Modulate{};
	float AlphaCutoff{}, OpacityLevel = 1;
	FVec4 BaseColor{1,1,1,1};
	FVec2 UvTiling{1,1};
	FVec4 UvSubRect{0,0,1,1};
	U32 VertexTintSlot = 255, TangentSlot = 255, OutlineNormalSlot = 255;
	bool TangentSlotAuthored{};
	std::array<FTextureRef,KTextureRoles> Textures{};
	/// Appended after every existing field so the legacy 52-word material row
	/// stays byte-identical. See docs/ue_distill/RenderGpuScenePbrMaterial_UE56_DISTILL.md.
	float Roughness = 0.6f, Metallic = 0.0f, Specular = 0.5f;
	FVec3 Emissive{0,0,0};
	float EmissiveIntensity = 1.0f;
	U32 ShadingModelType = 0; // 0 DefaultLit, 2 SubsurfaceFoliage, 5 Unlit (MaterialTypes.h)
	float ClearCoat = 0.0f, ClearCoatRoughness = 0.1f;
	FVec3 SubsurfaceColor{0.5f,0.5f,0.5f};
	float SubsurfaceOpacity = 1.0f;
};

struct FBinding
{
	U32 MaterialSlotIndex{}, Material{};
	FGuid SlotGuid;
};

struct FBindingSet
{
	U32 Geometry{};
	std::vector<FBinding> Bindings; // strictly ascending original slots, one per referenced slot
};

struct FCatalog
{
	std::vector<FGuid> Instances; // stable ordinal, independent of binding set and physical slot
	std::vector<FGeometry> Geometries;
	std::vector<FMaterial> Materials;
	std::vector<FBindingSet> BindingSets;
};

struct FChange
{
	U32 EntityIndex{}, EntityGeneration{}, Instance{}, BindingSet{};
	FVec3 Position{}, RotationEuler{}, Scale{1,1,1};
	bool Visible = true, CastShadow = true, Removed{}, ResetHistory{};
	/// Shadow-cache classification. Static casters are cached in the persistent
	/// static page slice; dynamic casters are redrawn whenever their pages are
	/// invalidated. Default static keeps existing callers unchanged.
	bool Dynamic{};
};

/// One final row per touched entity identity. Removed needs only identity.
/// First use and session changes require a full live set (Rebuild).
struct FBatch
{
	U64 Session{};
	bool Rebuild{};
	std::vector<FChange> Changes;
};

struct FWrite
{
	U32 Slot{};
	U64 Generation{}, LastUse{}, RetiredAt{}; // previous owner's release gate and completed epoch at reuse
	bool Removed{};
};

namespace Detail { struct FRecording; }

struct FSceneFrame
{
	U64 Snapshot{}, Session{}, ContentRevision{}, UploadedBytes{}, InstanceBytes{}, ReadbackBytes{};
	U32 Capacity{}, HighWater{}, Live{}, Visible{}, Retiring{}, Reused{};
	FRDGBufferHandle Table; // readonly binding 12, pass Snapshot to history accessors
	std::vector<FWrite> Writes;
	// Bound to the publishing graph through its submission callback.
	std::shared_ptr<const Detail::FRecording> Recording;
	PageStreaming::FTransferTicket Readback;
};

/// Readback from the same GPU accessors used by virtual geometry.
/// Each matrix is stored as 3 consecutive rows of 4 floats.
struct FInstanceResult
{
	U32 Slot{}, EntityIndex{}, EntityGeneration{}, Instance{}, BindingSet{}, Geometry{};
	U64 Generation{}, GeometryGeneration{}, Session{}, Updated{};
	FGuid InstanceGuid;
	bool Visible{}, CastShadow{}, Mirrored{}, HistoryValid{};
	bool Dynamic{};
	std::array<float,12> Current{}, Previous{}, Normal{};
	U32 RootSlot{};
	U64 RootGeneration{};
};

struct FTextureResult
{
	FTextureRef Ref;
	U32 Requested{}, Page{}, Mip{}, Slot{};
	U64 SlotGeneration{};
	std::array<float,4> Rgba{}; // normalized center, explicit level zero
};

struct FSectionResult
{
	U32 Slot{}, Section{}, MaterialSlotIndex{}, Material{}, SourceFlags{}, StreamMask{};
	FGuid SlotGuid;
	FMaterial Raster;
	std::array<FTextureResult,KTextureRoles> Textures{};
};

struct FSceneResult
{
	U64 Snapshot{}, GeometrySnapshot{}, TextureSnapshot{};
	U32 Version{}, Capacity{}, MaxSections{}, Fault{}, Overflow{};
	std::vector<FInstanceResult> Instances; // includes hidden rows, excludes released rows
	std::vector<FSectionResult> Sections; // all live rows
};

class IScene
{
public:
	virtual ~IScene() = default;

	/// Set MaxSections to zero for normal operation. Capacity must include
	/// headroom for insertions while previously removed slots are in flight.
	[[nodiscard]] virtual bool Initialize(const FCatalog& Catalog,U32 SlotCapacity,
		U32 MaxSections,std::string& Error) = 0;

	/// One record per graph. All consumers must use this graph and snapshot.
	/// Failure rejects the graph. Join submission before starting a new graph.
	/// Rejected submissions advance neither identity nor transform history.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t FrameSlot,
		const FBatch& Batch,FSceneFrame& Out,std::string& Error) = 0;

	/// Optional diagnostic consumer. Invoke from FTexturePasses, or pass an
	/// empty Texture frame for a catalog with no texture references.
	[[nodiscard]] virtual bool Inspect(IRDGBuilder& Graph,const GeometryGpu::FGeometryFrame& Geometry,
		const TextureGpu::FTextureFrame& Texture,FSceneFrame& Frame,std::string& Error) = 0;
	[[nodiscard]] virtual bool Ready(const FSceneFrame& Frame) const = 0;
	[[nodiscard]] virtual bool Consume(const FSceneFrame& Frame,FSceneResult& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};

class IVertexFactory;

class IDepthRaster;
class ILightScene;
class ILightGrid;
class ISurfaceResolve;
class IDirectLighting;
class IIndirectLighting;
class IFrameExport;
class IMotionVectorExport;
class IScreenSpaceOcclusion;
class ISurfaceMaterial;
class IScreenSpaceReflections;
class ITranslucentPass;
class IVertexDeform;

class IGpuSceneV16
{
public:
	virtual ~IGpuSceneV16() = default;
	[[nodiscard]] virtual std::unique_ptr<IScene> CreateScene() = 0;
	[[nodiscard]] virtual std::unique_ptr<IVertexFactory> CreateVertexFactory() = 0;
	[[nodiscard]] virtual std::unique_ptr<IDepthRaster> CreateDepthRaster() = 0;
	[[nodiscard]] virtual std::unique_ptr<ILightScene> CreateLightScene() = 0;
	[[nodiscard]] virtual std::unique_ptr<ILightGrid> CreateLightGrid() = 0;
	[[nodiscard]] virtual std::unique_ptr<ISurfaceResolve> CreateSurfaceResolve() = 0;
	[[nodiscard]] virtual std::unique_ptr<IDirectLighting> CreateDirectLighting() = 0;
	[[nodiscard]] virtual std::unique_ptr<IIndirectLighting> CreateIndirectLighting() = 0;
	/// Appended after every existing factory method so old callers and the
	/// plugin ABI keep their positions. See GpuScene/IFrameExport.h.
	[[nodiscard]] virtual std::unique_ptr<IFrameExport> CreateFrameExport() = 0;
	/// Appended after every existing factory method so old callers and the
	/// plugin ABI keep their positions. See GpuScene/IMotionVectorExport.h.
	[[nodiscard]] virtual std::unique_ptr<IMotionVectorExport> CreateMotionVectorExport() = 0;
	/// Appended after every existing factory method. See
	/// GpuScene/IScreenSpaceOcclusion.h.
	[[nodiscard]] virtual std::unique_ptr<IScreenSpaceOcclusion> CreateScreenSpaceOcclusion() = 0;
	/// Appended after every existing factory method so old callers and the
	/// plugin ABI keep their positions. See GpuScene/ISurfaceMaterial.h.
	[[nodiscard]] virtual std::unique_ptr<ISurfaceMaterial> CreateSurfaceMaterial() = 0;
	/// Appended after every existing factory method. See
	/// GpuScene/IScreenSpaceReflections.h.
	[[nodiscard]] virtual std::unique_ptr<IScreenSpaceReflections> CreateScreenSpaceReflections() = 0;
	/// Appended after every existing factory method. See
	/// GpuScene/ITranslucentPass.h.
	[[nodiscard]] virtual std::unique_ptr<ITranslucentPass> CreateTranslucentPass() = 0;
	/// Appended after every existing factory method. See
	/// GpuScene/IVertexDeform.h.
	[[nodiscard]] virtual std::unique_ptr<IVertexDeform> CreateVertexDeform() = 0;
};
using IGpuScene = IGpuSceneV16;
} // namespace Maho::GpuScene
