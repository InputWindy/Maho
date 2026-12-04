/// @file
/// @brief Private plumbing shared by the `PCGMaterial` translation units: the module/service class, the
///        static set / preset descriptions, the GPU bake bookkeeping and the exact push-constant block
///        the two compute shaders read.
///
/// Nothing here is exported (the DLL's only public surface is `PCGMaterial/IPCGMaterial.h`), and nothing
/// here names a project type: the bake is pure `IRHI` + `IRenderService` mechanism.
#pragma once

#include <Core/Module/Module.h>
#include <Math/IMath.h>
#include <PCGMaterial/IPCGMaterial.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho::PCGMaterial
{

// ---------------------------------------------------------------------------------------------
// The procedural surface kernels
// ---------------------------------------------------------------------------------------------

/// @brief Which `surf(vec2 uv)` kernel a set bakes (one GLSL variant per value).
///
/// `Type`, never `Kind`: this is the identity of the procedural function, exactly like every other
/// category enum in this codebase. Two aliased SETS (`anodized` -> `Gunmetal`, `glass_dirty` -> `Glass`)
/// share a value on purpose: they differ only by seed / parameters, which travel in the push constants.
enum class EPCGSurfType : std::uint8_t
{
	Asphalt = 0,
	Concrete,
	Brick,
	Epoxy,
	Paint,
	Hazard,
	Hull,
	Galv,
	Metal,
	Brushed,
	Rust,
	Diamond,
	Corrugated,
	Chainlink,
	Gunmetal,
	Polymer,
	Carbon,
	Fabric,
	Armor,
	Wood,
	Plastic,
	Tarp,
	Cardboard,
	Rope,
	Tire,
	Glass,
	Water,

	// ── M4-A: the fantasy natural / ancient-architecture family (APPENDED, never re-ordered) ──
	LushGrass,
	MossyRock,
	CliffStone,
	AncientBark,
	CobbleStone,
	RoofShingle,
	FantasySand,
	SnowDrift,
};

/// @brief Number of distinct kernels (`EPCGSurfType::SnowDrift + 1`), i.e. one compute pipeline each.
inline constexpr std::size_t KSurfTypeCount = 35;

/// @brief One procedural texture SET, as it appears in the reference `c3` material-set table.
struct FPCGSetDesc
{
	std::string_view Name;       ///< stable name ("asphalt", "concrete", "glass_dirty", ...)
	EPCGSurfType     Surf;       ///< which GLSL kernel bakes it
	float            SizeMeters; ///< physical size of one UV tile on the X axis (reference `size`)
	float            TileX;      ///< `tile` table value, X (metres of surface per UV unit)
	float            TileY;      ///< `tile` table value, Y (equal to `TileX` unless the set is anisotropic)
	float            Bump;       ///< Sobel strength `uK` (reference `bump`)
	float            Seed;       ///< noise seed (reference `seed`, default 1)
	float            Params;     ///< `uP.x` material knob (paint damage / metal rust amount / glass dirt)
};

/// @brief One NAMED PBR PRESET, as it appears in the reference `l1` preset table.
///
/// Every field carries the reference factory's (`Nt`) default, so a table row only names what it
/// actually overrides, which is exactly how the reference table reads.
struct FPCGPresetDesc
{
	std::string_view     Name;
	std::string_view     SetName;
	EPCGMaterialTintType TintType = EPCGMaterialTintType::Multiply;
	std::uint32_t        BaseColorSrgb = 0x00FFFFFFu; ///< 0xRRGGBB (white == "do not tint")
	float                RoughnessScale = 1.0f;
	float                MetalnessScale = 1.0f;
	float                NormalScale    = 1.0f;
	FVec4                WetParams{ 0.42f, 0.38f, 0.50f, 0.0f };
	FVec4                MacroParams{ 0.14f, 0.10f, 0.80f, 0.20f };
	bool                 bTransparent   = false;
	bool                 bAlphaCut      = false;
	bool                 bDoubleSided   = false;
	float                SeedOverride   = -1.0f; ///< `< 0` = inherit the set's seed
};

/// @brief The two static tables, owned by `PCGMaterialTables.cpp` (a `constexpr` array each).
[[nodiscard]] std::span<const FPCGSetDesc>    GetSetTable() noexcept;
[[nodiscard]] std::span<const FPCGPresetDesc> GetPresetTable() noexcept;

// ---------------------------------------------------------------------------------------------
// GPU bake ABI
// ---------------------------------------------------------------------------------------------

/// @brief The EXACT push-constant block both compute shaders read (`layout(push_constant) uniform`).
///
/// 64 bytes: four `vec4`s, i.e. exactly HALF of the 128-byte `maxPushConstantsSize` floor that every
/// Mobile-class device guarantees. (The execution plan's sketch reserved 32 bytes for
/// `vec4 uParams + seed + texel + size`; the preset tint colour plus the three material scales do not
/// fit in the remaining bytes, so the block carries four `vec4`s instead of two. It is still far below
/// the floor the constraint exists for, and `static_assert` below keeps the C++/GLSL layouts locked.)
struct alignas(16) FPCGBakePushConstants
{
	FVec4 Params; ///< x = material knob `uP.x` (paint damage / metal rust / glass dirt)
	FVec4 Tint;   ///< rgb = LINEAR preset base colour, a = `EPCGMaterialTintType` as a float
	FVec4 Misc;   ///< x = noise seed, y = texel size (1/Resolution), z = Resolution, w = Sobel `uK`
	FVec4 Scales; ///< x = roughness scale, y = metalness scale, z = normal scale, w = reserved (0)
};

static_assert(sizeof(FPCGBakePushConstants) == 4 * sizeof(FVec4),
	"the GLSL `layout(push_constant)` block is four vec4s; the C++ mirror must match it byte for byte");
static_assert(alignof(FPCGBakePushConstants) == 16,
	"std430 aligns a vec4 member to 16 bytes: the push block must be 16-byte aligned");

/// @brief Everything one bake needs, already resolved from either a set or a preset.
struct FPCGBakeRequest
{
	std::string_view     Name;        ///< diagnostic label (points into the static tables)
	EPCGSurfType         Surf        = EPCGSurfType::Asphalt;
	float                Seed        = 1.0f;
	float                Params      = 0.5f;
	float                Bump        = 1.0f;
	EPCGMaterialTintType TintType    = EPCGMaterialTintType::Multiply;
	FVec4                BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	float                RoughnessScale = 1.0f;
	float                MetalnessScale = 1.0f;
	float                NormalScale    = 1.0f;
	FVec2                TileMeters{ 1.0f, 1.0f };
};

/// @brief One queued bake (`Type` + dense table id), drained by the `Setup`-stage render feature.
struct FPCGBakeJob
{
	EPCGMaterialBakeType TargetType = EPCGMaterialBakeType::Set;
	std::uint32_t        TargetId   = 0;
};

/// @brief The three baked textures of ONE target plus its bookkeeping.
struct FPCGBakeSlot
{
	FRHITextureHandle Albedo{};
	FRHITextureHandle Orm{};
	FRHITextureHandle Normal{};
	std::uint32_t     Resolution = 0;
	bool              bBaked     = false;
	bool              bQueued    = false;
};

/// @brief One cached compute pipeline (material kernel or Sobel), with its ownership recorded.
struct FPipelineEntry
{
	FRHIComputePipelineHandle Handle{};
	bool                      bAttempted = false;
	bool                      bOwned     = false; ///< `true` when created through `IRHI` (no PSO cache)
};

// ---------------------------------------------------------------------------------------------
// Shader sources (defined inline in `PCGMaterialShaders.h`)
// ---------------------------------------------------------------------------------------------
//
// `Detail::BuildMaterialShaderSource(EPCGSurfType)` and `Detail::GetSobelShaderSource()` live in that
// header so the GLSL text stays one translation unit's concern; only `PCGMaterialBake.cpp` includes it.

// ---------------------------------------------------------------------------------------------
// The service
// ---------------------------------------------------------------------------------------------

class FPCGMaterialService;

/// @brief The `Setup`-stage render feature that drains the pending bake queue into the frame graph.
///
/// It exists so an ordinary `RequestBake*` costs ZERO synchronisation stall: the compute dispatches, the
/// Sobel pass and the mip chain are ordinary RDG passes, recorded in parallel with every other pass of
/// the frame, with the barriers derived by the graph (the caller never writes `TransitionTexture` for
/// the three target textures), and only the mid-pass height dependency plus the mip chain are recorded
/// explicitly, because both happen INSIDE one pass by definition.
class FPCGMaterialBakeFeature final : public IRenderFeature
{
public:
	explicit FPCGMaterialBakeFeature(FPCGMaterialService& InService) noexcept
		: Service(InService)
	{
	}

	[[nodiscard]] std::string_view GetName() const noexcept override;
	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override;
	bool InitializeResources(IRenderService& Render, IRHI& RHI) override;
	void ReleaseResources(IRHI& RHI) override;
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FPCGMaterialService& Service;
};

/// @brief The anonymous `PCGMaterial` module: `IModule` lifecycle plus the whole `IPCGMaterialService`.
class FPCGMaterialService final
	: public Maho::IModule
	, public Maho::IPCGMaterialService
{
public:
	// ---- IModule -------------------------------------------------------------------------------
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ---- IPCGMaterialService -------------------------------------------------------------------
	bool Initialize(std::uint32_t BaseResolution = 512) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] std::size_t GetSetCount() const noexcept override { return SetNames.size(); }
	[[nodiscard]] std::size_t GetPresetCount() const noexcept override { return PresetNames.size(); }
	[[nodiscard]] bool GetPreset(std::string_view PresetName,
		FPCGMaterialPreset& OutPreset) const override;
	[[nodiscard]] std::vector<std::string> ListPresetNames() const override;
	[[nodiscard]] bool GetMaterialSet(std::string_view SetName,
		FPCGMaterialSet& OutSet) const override;
	bool RequestBakeSet(std::string_view SetName) override;
	bool RequestBakePreset(std::string_view PresetName) override;
	bool RecordBakeCommands(IRHICommandList& CommandList, std::string_view SetName) override;
	bool BakeSetImmediate(std::string_view SetName, FPCGMaterialSet* OutSet = nullptr) override;
	bool BakePresetImmediate(std::string_view PresetName, FPCGMaterialSet* OutSet = nullptr) override;
	std::size_t FlushPendingBakesImmediate() override;
	[[nodiscard]] std::size_t GetBakedSetCount() const noexcept override;
	void ReleaseAllBakedTextures() override;

	// ---- Internal (the render feature is the only caller) ---------------------------------------
	friend class FPCGMaterialBakeFeature;

	/// @brief Turns every queued job into RDG passes of the CURRENT frame (frame / setup thread).
	void DrainPendingBakes(IRDGBuilder& RDG);

private:
	// ---- Lookup --------------------------------------------------------------------------------
	[[nodiscard]] std::uint32_t FindSet(std::string_view Name) const;
	[[nodiscard]] std::uint32_t FindPreset(std::string_view Name) const;
	[[nodiscard]] FPCGBakeSlot*       SlotFor(EPCGMaterialBakeType Type, std::uint32_t Id) noexcept;
	[[nodiscard]] const FPCGBakeSlot* SlotFor(EPCGMaterialBakeType Type,
		std::uint32_t Id) const noexcept;
	[[nodiscard]] bool ResolveRequest(EPCGMaterialBakeType Type, std::uint32_t Id,
		FPCGBakeRequest& OutRequest) const;
	[[nodiscard]] FPCGMaterialSet DescribeTarget(EPCGMaterialBakeType Type, std::uint32_t Id) const;

	// ---- GPU objects ---------------------------------------------------------------------------
	[[nodiscard]] FRHITextureHandle AcquireHeightTexture(std::uint32_t Cursor);
	void DestroyHeightPool();
	void DestroySlotTextures(FPCGBakeSlot& Slot);
	void DestroyPipelines();
	bool EnsureMaterialPipeline(EPCGSurfType Surf);
	bool EnsureSobelPipeline();
	bool PreparePipelinesFor(const FPCGBakeRequest& Request);
	[[nodiscard]] FRHIComputePipelineHandle AcquirePipeline(const FRHIComputePipelineDesc& Desc,
		bool& bOwnedOut);
	bool CreateSlotTextures(FPCGBakeSlot& Slot);
	bool RecordInto(IRHICommandList& CommandList, const FPCGBakeRequest& Request,
		FRHITextureHandle Albedo, FRHITextureHandle Orm, FRHITextureHandle Normal,
		FRHITextureHandle Height, bool bTransitionTargets);
	bool BakeImmediateByIndex(EPCGMaterialBakeType Type, std::uint32_t Id, FPCGMaterialSet* OutSet);
	bool Enqueue(EPCGMaterialBakeType Type, std::uint32_t Id);

	// ---- State ---------------------------------------------------------------------------------
	IRHI*           RHI             = nullptr;
	IRenderService* Render          = nullptr;
	std::uint32_t   Resolution      = 0;
	bool            bInitialized    = false;
	bool            bUseRenderCache = false;

	std::vector<std::string>                       SetNames;
	std::vector<std::string>                       PresetNames;
	std::unordered_map<std::string, std::uint32_t> SetIndex;
	std::unordered_map<std::string, std::uint32_t> PresetIndex;
	std::vector<FPCGBakeSlot>                      SetSlots;
	std::vector<FPCGBakeSlot>                      PresetSlots;
	std::vector<FPipelineEntry>                    MaterialPipelines;
	FPipelineEntry                                 SobelPipeline;

	/// @brief Pooled 16-bit height maps (`R = high byte`, `G = fractional byte`), one per CONCURRENT bake.
	///
	/// A bake is two passes over one height map, so two bakes recorded in the same frame would race on a
	/// shared map: the pool hands out `index = cursor++` (reset every frame) and grows on demand up to
	/// `KMaxPooledHeightMaps`. `Shutdown` / `ReleaseAllBakedTextures` destroy it, so it never occupies
	/// VRAM outside a baking session.
	std::vector<FRHITextureHandle> HeightPool;

	std::unique_ptr<IRenderFeature> Feature;
	std::vector<FPCGBakeJob>        PendingJobs;
	mutable std::mutex              QueueMutex;
};

/// @brief Upper bound of simultaneously-resident pooled height maps (8 x 512^2 x 4 B = 8 MB worst case).
inline constexpr std::size_t KMaxPooledHeightMaps = 8;

// ---------------------------------------------------------------------------------------------
// Small shared helpers (defined in `PCGMaterialModule.cpp`)
// ---------------------------------------------------------------------------------------------

/// @brief `0xRRGGBB` (sRGB 8-bit, the reference tables' notation) -> LINEAR `FVec4` with alpha `1`.
[[nodiscard]] FVec4 Srgb8ToLinear(std::uint32_t Rgb24) noexcept;

/// @brief `floor(log2(Size)) + 1`, i.e. the mip count of a square `Size` texture (`Size >= 1`).
[[nodiscard]] std::uint32_t ComputeMipCount(std::uint32_t Size) noexcept;

/// @brief ASCII-lowercases `Text` (the set / preset lookups are case-insensitive like every CVar).
[[nodiscard]] std::string ToLower(std::string_view Text);

} // namespace Maho::PCGMaterial