/// @file
/// @brief ACCEPTANCE SUITE for **M3 -- the `Material` / `MaterialCompiler` split, the `.mcmat` (`MHMC` v1)
///        format and the "no compiler in the process" load path**
///        (`docs/MAHO_M2_M3_VARIANTS_AND_MATERIAL_SPLIT_PLAN.md` §二 M3-1/M3-2/M3-3/M3-5,
///        `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §1.1/§1.2/§4).
///
/// ## What this header grades, in the order it grades it
///
/// **Part A -- the `.mcmat` container (pure CPU, no plugin at all).**
///   - the 64-byte header's field widths (`static_assert`) and every field of a real image (magic, version,
///     `HeaderBytes`, the material ABI, `PlatformCount`, the content hash, `PayloadBytes`, `PayloadHash64`);
///   - a full round trip: every scalar, the outline, the analysis product, the frozen layout WITH the
///     authored defaults, and per platform every pass with its three `FProgramKey`s and binding counts;
///   - DETERMINISM: two serializations of one record are byte-identical, and a record whose platform vector
///     is in the wrong order serializes to the SAME bytes (the writer sorts, the reader verifies);
///   - SIX corruption negatives, each asserted to produce its OWN error code:
///     bad magic, unsupported version, ABI mismatch, truncation (header-only AND payload-short), a tampered
///     payload (`SHA256_64` mismatch), and an out-of-order platform table.
///
/// **Part B -- a process with `MaterialCompiler.dll` (the dev / editor shape).**
///   - `HasFallbackCompiler() == true` after the compiler's `Startup()`;
///   - `RegisterMaterial` / `AnalyzeMaterial` / `CompileCheck` / `RunCpuMathReferenceSelfTest` DELEGATE to
///     it (the whole CPU half moved), including one real dev-path permutation compile through the unified
///     ShaderDDC;
///   - `CookMaterialToBytes` produces a legal `.mcmat` plus the SPIR-V blobs behind its keys, and two cooks
///     of one material are byte-identical;
///   - a `.mcmat` baked for ANOTHER platform is refused, and a corrupt image is refused.
///
/// **Part C -- the compiler is UNLOADED, the cooked material is not.**
///   - `HasFallbackCompiler() == false` and every source entry point REFUSES with a diagnostic (never a
///     crash, never a hidden compile);
///   - an `MHSL` library built from the cook's own blobs loads, and `RegisterCookedMaterialBytes` then
///     succeeds with the compiler DLL gone -- and EVERY non-empty `FProgramKey` is proven to be in the
///     library with a direct `Acquire`.
///
/// **Part D -- a FRESH process state that never installed a compiler.**
///   - a second `FModuleManager` cycle that installs only the runtime batch, loads the same library and
///     registers a cooked material (the vertex + fragment one this time), i.e. the SHIP path end to end.
///
/// ## Contract of this header (identical to every other `*Tests.h`)
///   1. `Main.cpp` includes it AFTER `Expect(bool, const char*)` is declared and calls
///      `RunM3MaterialSplitTests()` once.
///   2. It links NOTHING: every plugin is installed ANONYMOUSLY through `Maho::FModuleManager` and resolved
///      with `GetService<T>()`. `IMaterialCompiler` is reached by a RELATIVE `#include` of the Compiler
///      plugin's public header (zero link, zero include-path dependency) -- a `TYPE Runtime` target must
///      never name `MaterialCompiler.Interfaces`, exactly as `M1_ShaderFunnelTests.h` already treats
///      `ShaderProgramCacheCore.h`.
///   3. It needs no device: the SPIR-V target comes from the installed-but-not-initialized `RHI` service,
///      whose default feature level is `Desktop` (-> `Vulkan11`), and every compile goes through the
///      `shaderc` owner anonymously. If a plugin refuses to load the suite SKIPS LOUDLY, never silently.
///   4. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two
///      empty containers.
#pragma once

// The `TYPE Compiler` plugin's cook contract, by RELATIVE path (see contract point 2 above).
#include "../../../Plugins/Rendering/MaterialCompiler/Public/MaterialCompiler/IMaterialCompiler.h"

#include <Core/Module/Module.h>
#include <Material/IMaterial.h>
#include <Material/MaterialCookedFormat.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderLibraryFormat.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace MahoSandboxM3Material
{

using Maho::EMaterialCookedErrorType;
using Maho::EMaterialPassType;
using Maho::EShaderPlatformType;
using Maho::EShaderStageType;
using Maho::EVertexFactoryType;
using Maho::FContentHash128;
using Maho::FMaterialAsset;
using Maho::FMaterialCompileDiagnostic;
using Maho::FMaterialCompiledBlob;
using Maho::FMaterialCooked;
using Maho::FMaterialCookedHeader;
using Maho::FMaterialCookedPassProgram;
using Maho::FMaterialCookedPlatformEntry;
using Maho::FMaterialHandle;
using Maho::FMaterialInstanceHandle;
using Maho::FMaterialParamDefault;
using Maho::FMaterialParamLayout;
using Maho::FMaterialParamSlot;
using Maho::FMaterialServiceConfig;
using Maho::FMaterialStaticAnalysisResult;
using Maho::FProgramKey;
using Maho::IMaterialCompiler;
using Maho::IMaterialService;
using Maho::IShaderProgramLibrary;

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time contract: the header's shape and the service's methods
// ════════════════════════════════════════════════════════════════════════════════════════════════════

static_assert(Maho::KMaterialCookedMagic == 0x434D484Du,
	"M3: the `.mcmat` magic is 'MHMC' read as a little-endian uint32 ('M'=0x4D, 'H'=0x48, 'M'=0x4D, "
	"'C'=0x43 -> 0x434D484D)");
static_assert(Maho::KMaterialCookedVersion == 1u && Maho::KMaterialCookedHeaderBytes == 64u,
	"M3: the container is `MHMC` v1 with a 64-byte header");
static_assert(4u + 2u + 2u + 4u + 4u + 16u + 8u + 8u + Maho::KMaterialCookedHeaderReservedBytes == 64u,
	"M3: the header's field widths must sum to EXACTLY 64 bytes, or the payload offset a writer and a "
	"reader compute would disagree");
static_assert(sizeof(FProgramKey) == 16 && std::is_trivially_copyable_v<FProgramKey>,
	"M3: a cooked pass stores the STANDARD 128-bit FProgramKey (the contract abolishes a second "
	"`MaterialKey`), and it crosses the Runtime <-> Compiler boundary as a bare value");

/// @brief `true` when `T` declares the whole cooked-material surface M3 added to `IMaterialService`.
template <typename T>
concept CCarriesCookedMaterialApi = requires(T& Service, const FMaterialCooked& Cooked,
	std::span<const std::byte> Bytes, FMaterialCompileDiagnostic* Diag, Maho::FMaterialHash128& Hash)
{
	{ Service.RegisterCookedMaterial(Cooked, Diag) } -> std::same_as<FMaterialHandle>;
	{ Service.RegisterCookedMaterialBytes(Bytes, Diag) } -> std::same_as<FMaterialHandle>;
	{ Service.GetMaterialContentHash(FMaterialHandle{}, Hash) } -> std::same_as<bool>;
	{ Service.HasFallbackCompiler() } -> std::same_as<bool>;
};

static_assert(CCarriesCookedMaterialApi<IMaterialService>,
	"M3: IMaterialService must expose the cooked-material registration, the content-hash getter and "
	"`HasFallbackCompiler()` -- they are the SHIP path's entire surface");
static_assert(std::is_abstract_v<Maho::IMaterialFallbackCompiler>,
	"M3: the reverse-registered callback is one abstract contract, not a struct a Runtime module could "
	"implement by accident");

namespace M3Detail
{

/// @brief Reads one little-endian `uint16` out of an image (a test-local copy: the codec's own reader is
///        what the round-trip test exercises, so the HEADER assertions must not depend on it).
[[nodiscard]] inline std::uint16_t PeekU16(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	const auto Byte = [Bytes](std::size_t At) noexcept
	{
		return (At < Bytes.size()) ? static_cast<std::uint16_t>(Bytes[At]) : static_cast<std::uint16_t>(0u);
	};
	return static_cast<std::uint16_t>(Byte(Offset)
		| static_cast<std::uint16_t>(Byte(Offset + 1u) << 8u));
}

/// @brief Reads one little-endian `uint32` out of an image.
[[nodiscard]] inline std::uint32_t PeekU32(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint32_t>(PeekU16(Bytes, Offset))
		| (static_cast<std::uint32_t>(PeekU16(Bytes, Offset + 2u)) << 16u);
}

/// @brief Reads one little-endian `uint64` out of an image.
[[nodiscard]] inline std::uint64_t PeekU64(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint64_t>(PeekU32(Bytes, Offset))
		| (static_cast<std::uint64_t>(PeekU32(Bytes, Offset + 4u)) << 32u);
}

/// @brief `true` when the words start with the SPIR-V magic and carry a plausible module header.
[[nodiscard]] inline bool IsValidSpirv(const std::vector<std::uint32_t>& Words) noexcept
{
	return Words.size() >= 5u && Words[0] == 0x07230203u;
}

/// @brief A copy of `Image` with `Value` written at `Offset` (the corruption primitives below).
[[nodiscard]] inline std::vector<std::byte> Patched(std::vector<std::byte> Image, std::size_t Offset,
	std::byte Value)
{
	if (Offset < Image.size())
	{
		Image[Offset] = Value;
	}
	return Image;
}

/// @brief A copy of `Image` with `Value` XORed into the byte at `Offset` (a tamper, not a truncation).
[[nodiscard]] inline std::vector<std::byte> Flipped(std::vector<std::byte> Image, std::size_t Offset)
{
	if (Offset < Image.size())
	{
		Image[Offset] = static_cast<std::byte>(static_cast<std::uint8_t>(Image[Offset]) ^ 0xFFu);
	}
	return Image;
}

/// @brief Composes a COMPLETE `.mcmat` image from a hand-written payload (used to reach the reader's
///        structural rules a well-behaved writer can never violate).
[[nodiscard]] inline std::vector<std::byte> ComposeImage(const FMaterialCooked& Record,
	std::span<const std::byte> Payload)
{
	FMaterialCookedHeader Header;
	Header.PlatformCount = static_cast<std::uint32_t>(Record.Platforms.size());
	Header.ContentHash   = Record.ContentHash;
	Header.PayloadBytes  = static_cast<std::uint64_t>(Payload.size());
	Header.PayloadHash64 = Maho::MaterialCookedDetail::ComputeMaterialCookedPayloadHash64(Payload);

	std::vector<std::byte> Image(Maho::KMaterialCookedHeaderBytes + Payload.size(), std::byte{ 0 });
	Maho::MaterialCookedDetail::SerializeCookedHeader(Header,
		std::span<std::byte>(Image.data(), Maho::KMaterialCookedHeaderBytes));
	for (std::size_t Index = 0; Index < Payload.size(); ++Index)
	{
		Image[Maho::KMaterialCookedHeaderBytes + Index] = Payload[Index];
	}
	return Image;
}

/// @brief One frozen slot + its authored default (the two halves every `.mcmat` carries per parameter).
struct FParamPair
{
	FMaterialParamSlot   Slot;
	FMaterialParamDefault Default;
};

/// @brief Builds a slot with the address the layout pass would give it.
[[nodiscard]] inline FMaterialParamSlot MakeSlot(std::string Name, Maho::EMaterialParamType Type,
	std::uint32_t Vec4Offset, std::uint32_t ComponentOffset,
	std::uint32_t TextureSlot = Maho::KMaterialInvalidSlot, std::uint32_t BoolBit = Maho::KMaterialInvalidSlot)
{
	FMaterialParamSlot Slot;
	Slot.Name            = std::move(Name);
	Slot.Type            = Type;
	Slot.SpaceType       = Maho::EMaterialParamSpaceType::Uniform;
	Slot.Vec4Offset      = Vec4Offset;
	Slot.ComponentOffset = ComponentOffset;
	Slot.TextureSlotIndex = TextureSlot;
	Slot.BoolBitIndex    = BoolBit;
	return Slot;
}

/// @brief The IN-MEMORY record Part A round-trips: two platforms, two passes, three parameters.
///
/// Hand-built rather than cooked on purpose: Part A must be a pure CPU test of the CONTAINER, so it may not
/// depend on a compiler plugin, a device or a shader library being installable on the machine running it.
[[nodiscard]] inline FMaterialCooked MakeFormatFixture()
{
	FMaterialCooked Cooked;
	Cooked.Name      = "M3_FormatFixture";
	Cooked.AssetGuid = Maho::FAssetGuid{ 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull };
	Cooked.ContentHash = FContentHash128{ 0xA1B2C3D4E5F60718ull, 0x1928374655647382ull };
	Cooked.Domain       = Maho::EMaterialDomainType::Surface;
	Cooked.BlendMode    = Maho::EMaterialBlendModeType::Masked;
	Cooked.ShadingModel = Maho::EShadingModelType::DefaultLit;
	Cooked.UsageFlags   = Maho::EMaterialUsageFlags::LocalMesh | Maho::EMaterialUsageFlags::SurfaceCache;
	Cooked.bTwoSided    = true;
	Cooked.bCastShadow  = true;
	Cooked.bReceiveShadow = false;
	Cooked.AlphaClipValue = 0.25f;

	Cooked.Outline.bEnabled           = true;
	Cooked.Outline.WidthMeters        = 0.0125f;
	Cooked.Outline.ColorLinear        = Maho::FVec4{ 0.1f, 0.2f, 0.3f, 1.0f };
	Cooked.Outline.NearDistanceScale  = 1.5f;
	Cooked.Outline.FarDistanceScale   = 0.4f;
	Cooked.Outline.FarDistanceMeters  = 180.0f;
	Cooked.Outline.bUseSmoothedNormal = false;
	Cooked.Outline.ScreenOutlineMaskId = 7u;

	Cooked.Analysis.bUsesWPO              = true;
	Cooked.Analysis.bUsesPixelDepthOffset = false;
	Cooked.Analysis.bReadsSceneColor      = true;
	Cooked.Analysis.bReadsSceneDepth      = false;
	Cooked.Analysis.bUsesAnisotropy       = true;
	Cooked.Analysis.bUsesClearCoat        = false;
	Cooked.Analysis.bUsesFuzz             = true;
	Cooked.Analysis.bUsesRvtTerrainBlend  = false;
	Cooked.Analysis.bUsesCustomData       = true;
	Cooked.Analysis.bNeedsDerivatives     = true;
	Cooked.Analysis.bUsesVirtualTexture   = false;
	Cooked.Analysis.bIsMasked             = true;
	Cooked.Analysis.bWritesEveryPixel     = false;
	Cooked.Analysis.UsedTexCoordMask       = 0b101u;
	Cooked.Analysis.RequiredVertexAttrMask = 0b11111u;
	Cooked.Analysis.ParamVec4Count         = 2u;
	Cooked.Analysis.TextureParamCount      = 1u;
	Cooked.Analysis.BoolParamCount         = 1u;

	Cooked.Layout.LayoutHash        = 0x1122334455667788ull;
	Cooked.Layout.ParamVec4Count    = 2u;
	Cooked.Layout.TextureParamCount = 1u;
	Cooked.Layout.BoolParamCount    = 1u;

	FParamPair Roughness;
	Roughness.Slot = MakeSlot("Roughness", Maho::EMaterialParamType::Float, 0u, 0u);
	Roughness.Default.DefaultFloat4 = Maho::FVec4{ 0.42f, 0.0f, 0.0f, 0.0f };
	FParamPair Albedo;
	Albedo.Slot = MakeSlot("AlbedoTexture", Maho::EMaterialParamType::Texture2D, 0u, 0u, 0u);
	FParamPair bFeature;
	bFeature.Slot = MakeSlot("bFeature", Maho::EMaterialParamType::Bool, 0u, 0u,
		Maho::KMaterialInvalidSlot, 0u);
	bFeature.Default.DefaultBool = true;
	FParamPair Tint;
	Tint.Slot = MakeSlot("Moss.Tint", Maho::EMaterialParamType::Float3, 1u, 0u);
	Tint.Default.DefaultFloat4 = Maho::FVec4{ 0.7f, 0.6f, 0.5f, 0.0f };

	for (const FParamPair& Pair : { Roughness, Albedo, bFeature, Tint })
	{
		Cooked.Layout.Slots.push_back(Pair.Slot);
		Cooked.Defaults.push_back(Pair.Default);
	}

	FMaterialCookedPlatformEntry Vulkan11;
	Vulkan11.Platform = EShaderPlatformType::Vulkan11;
	{
		FMaterialCookedPassProgram ComputePass;
		ComputePass.VertexFactoryType = EVertexFactoryType::LocalMesh;
		ComputePass.PassType          = EMaterialPassType::MaterialShading;
		ComputePass.bBindless         = false;
		ComputePass.ComputeKey        = FProgramKey{ 0x0102030405060708ull, 0x090A0B0C0D0E0F10ull };
		ComputePass.UniformBindings   = 1u;
		ComputePass.SampledBindings   = 5u;
		ComputePass.StorageBindings   = 1u;
		Vulkan11.Passes.push_back(ComputePass);
	}
	FMaterialCookedPlatformEntry Vulkan12;
	Vulkan12.Platform = EShaderPlatformType::Vulkan12;
	{
		FMaterialCookedPassProgram RasterPass;
		RasterPass.VertexFactoryType = EVertexFactoryType::GpuDrivenCluster;
		RasterPass.PassType          = EMaterialPassType::ForwardTranslucent;
		RasterPass.bBindless         = true;
		RasterPass.VertexKey         = FProgramKey{ 0x1112131415161718ull, 0x191A1B1C1D1E1F20ull };
		RasterPass.FragmentKey       = FProgramKey{ 0x2122232425262728ull, 0x292A2B2C2D2E2F30ull };
		RasterPass.UniformBindings   = 1u;
		RasterPass.SampledBindings   = 0u;
		RasterPass.StorageBindings   = 1u;
		Vulkan12.Passes.push_back(RasterPass);
	}
	Cooked.Platforms.push_back(Vulkan11);
	Cooked.Platforms.push_back(Vulkan12);
	return Cooked;
}

/// @brief `true` when every field of two cooked records is identical (the round-trip comparison).
[[nodiscard]] inline bool RecordsMatch(const FMaterialCooked& Lhs, const FMaterialCooked& Rhs)
{
	if (Lhs.Name != Rhs.Name || Lhs.AssetGuid != Rhs.AssetGuid || Lhs.ContentHash != Rhs.ContentHash)
	{
		return false;
	}
	if (Lhs.Domain != Rhs.Domain || Lhs.BlendMode != Rhs.BlendMode || Lhs.ShadingModel != Rhs.ShadingModel
		|| Lhs.UsageFlags != Rhs.UsageFlags || Lhs.bTwoSided != Rhs.bTwoSided
		|| Lhs.bCastShadow != Rhs.bCastShadow || Lhs.bReceiveShadow != Rhs.bReceiveShadow
		|| Lhs.AlphaClipValue != Rhs.AlphaClipValue)
	{
		return false;
	}
	const Maho::FMaterialOutlineDesc& Lo = Lhs.Outline;
	const Maho::FMaterialOutlineDesc& Ro = Rhs.Outline;
	if (Lo.bEnabled != Ro.bEnabled || Lo.WidthMeters != Ro.WidthMeters
		|| Lo.ColorLinear.X != Ro.ColorLinear.X || Lo.ColorLinear.Y != Ro.ColorLinear.Y
		|| Lo.ColorLinear.Z != Ro.ColorLinear.Z || Lo.ColorLinear.W != Ro.ColorLinear.W
		|| Lo.NearDistanceScale != Ro.NearDistanceScale || Lo.FarDistanceScale != Ro.FarDistanceScale
		|| Lo.FarDistanceMeters != Ro.FarDistanceMeters
		|| Lo.bUseSmoothedNormal != Ro.bUseSmoothedNormal
		|| Lo.ScreenOutlineMaskId != Ro.ScreenOutlineMaskId)
	{
		return false;
	}
	const FMaterialStaticAnalysisResult& La = Lhs.Analysis;
	const FMaterialStaticAnalysisResult& Ra = Rhs.Analysis;
	if (La.bUsesWPO != Ra.bUsesWPO || La.bUsesPixelDepthOffset != Ra.bUsesPixelDepthOffset
		|| La.bReadsSceneColor != Ra.bReadsSceneColor || La.bReadsSceneDepth != Ra.bReadsSceneDepth
		|| La.bUsesAnisotropy != Ra.bUsesAnisotropy || La.bUsesClearCoat != Ra.bUsesClearCoat
		|| La.bUsesFuzz != Ra.bUsesFuzz || La.bUsesRvtTerrainBlend != Ra.bUsesRvtTerrainBlend
		|| La.bUsesCustomData != Ra.bUsesCustomData || La.bNeedsDerivatives != Ra.bNeedsDerivatives
		|| La.bUsesVirtualTexture != Ra.bUsesVirtualTexture || La.bIsMasked != Ra.bIsMasked
		|| La.bWritesEveryPixel != Ra.bWritesEveryPixel
		|| La.UsedTexCoordMask != Ra.UsedTexCoordMask
		|| La.RequiredVertexAttrMask != Ra.RequiredVertexAttrMask
		|| La.ParamVec4Count != Ra.ParamVec4Count || La.TextureParamCount != Ra.TextureParamCount
		|| La.BoolParamCount != Ra.BoolParamCount)
	{
		return false;
	}
	if (Lhs.Layout.LayoutHash != Rhs.Layout.LayoutHash
		|| Lhs.Layout.ParamVec4Count != Rhs.Layout.ParamVec4Count
		|| Lhs.Layout.TextureParamCount != Rhs.Layout.TextureParamCount
		|| Lhs.Layout.BoolParamCount != Rhs.Layout.BoolParamCount
		|| Lhs.Layout.Slots.size() != Rhs.Layout.Slots.size()
		|| Lhs.Defaults.size() != Rhs.Defaults.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.Layout.Slots.size(); ++Index)
	{
		const FMaterialParamSlot& Ls = Lhs.Layout.Slots[Index];
		const FMaterialParamSlot& Rs = Rhs.Layout.Slots[Index];
		if (Ls.Name != Rs.Name || Ls.Type != Rs.Type || Ls.SpaceType != Rs.SpaceType
			|| Ls.Vec4Offset != Rs.Vec4Offset || Ls.ComponentOffset != Rs.ComponentOffset
			|| Ls.TextureSlotIndex != Rs.TextureSlotIndex || Ls.BoolBitIndex != Rs.BoolBitIndex)
		{
			return false;
		}
		const FMaterialParamDefault& Ld = Lhs.Defaults[Index];
		const FMaterialParamDefault& Rd = Rhs.Defaults[Index];
		if (Ld.DefaultFloat4.X != Rd.DefaultFloat4.X || Ld.DefaultFloat4.Y != Rd.DefaultFloat4.Y
			|| Ld.DefaultFloat4.Z != Rd.DefaultFloat4.Z || Ld.DefaultFloat4.W != Rd.DefaultFloat4.W
			|| Ld.DefaultInt != Rd.DefaultInt || Ld.DefaultBool != Rd.DefaultBool)
		{
			return false;
		}
	}
	if (Lhs.Platforms.size() != Rhs.Platforms.size())
	{
		return false;
	}
	for (std::size_t PlatformIndex = 0; PlatformIndex < Lhs.Platforms.size(); ++PlatformIndex)
	{
		const FMaterialCookedPlatformEntry& Lp = Lhs.Platforms[PlatformIndex];
		const FMaterialCookedPlatformEntry& Rp = Rhs.Platforms[PlatformIndex];
		if (Lp.Platform != Rp.Platform || Lp.Passes.size() != Rp.Passes.size())
		{
			return false;
		}
		for (std::size_t PassIndex = 0; PassIndex < Lp.Passes.size(); ++PassIndex)
		{
			const FMaterialCookedPassProgram& Lpass = Lp.Passes[PassIndex];
			const FMaterialCookedPassProgram& Rpass = Rp.Passes[PassIndex];
			if (Lpass.VertexFactoryType != Rpass.VertexFactoryType || Lpass.PassType != Rpass.PassType
				|| Lpass.bBindless != Rpass.bBindless || Lpass.VertexKey != Rpass.VertexKey
				|| Lpass.FragmentKey != Rpass.FragmentKey || Lpass.ComputeKey != Rpass.ComputeKey
				|| Lpass.UniformBindings != Rpass.UniformBindings
				|| Lpass.SampledBindings != Rpass.SampledBindings
				|| Lpass.StorageBindings != Rpass.StorageBindings)
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief An OPAQUE / LocalMesh material: exactly ONE legal permutation (`MaterialShading`, compute).
///
/// The permutation count is the point: a cook that compiles all eight legal passes x six vertex factories
/// would cost dozens of `shaderc` invocations, and this suite runs on every Sandbox execution. This shape
/// is chosen so the COOK costs exactly one compile -- and the suite still exercises the multi-platform
/// table, the key validation and the pipeline-shaped record.
[[nodiscard]] inline FMaterialAsset MakeOpaqueFixture()
{
	FMaterialAsset Asset;
	Asset.Name      = "M3_CookedOpaque";
	Asset.Guid      = Maho::FAssetGuid{ 0x1111222233334444ull, 0x5555666677778888ull };
	Asset.Domain    = Maho::EMaterialDomainType::Surface;
	Asset.BlendMode = Maho::EMaterialBlendModeType::Opaque;
	Asset.ShadingModel = Maho::EShadingModelType::DefaultLit;
	Asset.UsageFlags = Maho::EMaterialUsageFlags::LocalMesh;
	Asset.AlphaClipValue = 0.5f;
	Asset.bCastShadow    = true;

	Maho::FMaterialParamDesc Roughness;
	Roughness.Name = "Roughness";
	Roughness.Type = Maho::EMaterialParamType::Float;
	Roughness.DefaultFloat4 = Maho::FVec4{ 0.4f, 0.0f, 0.0f, 0.0f };
	Asset.Params.push_back(Roughness);

	Maho::FMaterialParamDesc Albedo;
	Albedo.Name = "AlbedoTexture";
	Albedo.Type = Maho::EMaterialParamType::Texture2D;
	Asset.Params.push_back(Albedo);

	Maho::FMaterialParamDesc Switch;
	Switch.Name = "bUseDetail";
	Switch.Type = Maho::EMaterialParamType::Bool;
	Switch.SpaceType = Maho::EMaterialParamSpaceType::StaticSwitch;
	Switch.DefaultBool = true;
	Asset.Params.push_back(Switch);
	return Asset;
}

/// @brief A TRANSLUCENT / Water material: exactly ONE legal permutation (`ForwardTranslucent`, VF+F).
///
/// The second shape exists because a cooked record must be proven for a RASTER pass too: the compute pass
/// only ever carries `ComputeKey`, so a suite that cooked one opaque material would never verify that a
/// vertex + fragment pair registers, resolves and acquires.
[[nodiscard]] inline FMaterialAsset MakeTranslucentFixture()
{
	FMaterialAsset Asset;
	Asset.Name      = "M3_CookedTranslucent";
	Asset.Guid      = Maho::FAssetGuid{ 0x9999AAAABBBBCCCCull, 0xDDDDEEEEFFFF0000ull };
	Asset.Domain    = Maho::EMaterialDomainType::Surface;
	Asset.BlendMode = Maho::EMaterialBlendModeType::Translucent;
	Asset.ShadingModel = Maho::EShadingModelType::DefaultLit;
	Asset.UsageFlags = Maho::EMaterialUsageFlags::Water;
	Asset.bDepthWrite = false;
	Asset.bCastShadow = false;

	Maho::FMaterialParamDesc Opacity;
	Opacity.Name = "Opacity";
	Opacity.Type = Maho::EMaterialParamType::Float;
	Opacity.DefaultFloat4 = Maho::FVec4{ 0.75f, 0.0f, 0.0f, 0.0f };
	Asset.Params.push_back(Opacity);
	return Asset;
}

/// @brief Builds an `MHSL` v1 image out of the cook's own blobs (the "cooked shader library" of this test).
///
/// The Sandbox writes the library with the FORMAT's public writer, i.e. the same code path a real cook uses,
/// so "the material's keys are in the library" is proven against the real container instead of a mock.
[[nodiscard]] inline bool BuildShaderLibrary(const std::vector<FMaterialCompiledBlob>& Blobs,
	std::uint64_t Revision, std::uint64_t ToolchainDigest64, std::vector<std::byte>& OutImage)
{
	Maho::FShaderLibraryWriter Writer;
	Writer.Reset(Revision, ToolchainDigest64, /*CompilerAbi=*/1u);
	for (const FMaterialCompiledBlob& Blob : Blobs)
	{
		if (!Writer.AddBlob(Blob.Platform, Blob.Key, Blob.Stage, Maho::EShaderProgramEntryType::Material,
				std::span<const std::uint32_t>(Blob.Words.data(), Blob.Words.size())))
		{
			return false;
		}
	}
	return Writer.Write(OutImage) && !OutImage.empty();
}

/// @brief `true` when EVERY non-empty key of `Record`'s section for `Platform` is in the loaded library.
[[nodiscard]] inline bool EveryKeyAcquires(IShaderProgramLibrary& Library, const FMaterialCooked& Record,
	EShaderPlatformType Platform, std::size_t& OutMissingCount)
{
	OutMissingCount = 0u;
	const FMaterialCookedPlatformEntry* const Entry = Record.FindPlatform(Platform);
	if (Entry == nullptr)
	{
		return false;
	}
	for (const FMaterialCookedPassProgram& Pass : Entry->Passes)
	{
		const FProgramKey Keys[3] = { Pass.VertexKey, Pass.FragmentKey, Pass.ComputeKey };
		for (const FProgramKey& Key : Keys)
		{
			if (!Key.IsValid())
			{
				continue;
			}
			std::span<const std::uint32_t> Words;
			if (!Library.Acquire(Key, Platform, Words) || Words.empty())
			{
				++OutMissingCount;
			}
		}
	}
	return OutMissingCount == 0u;
}

} // namespace M3Detail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Part A -- the `.mcmat` container (pure CPU: no plugin, no device, no file)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunMaterialCookedFormatTests()
{
	std::printf("[M3] `.mcmat` (MHMC v1): header, round trip, determinism, six corruption negatives\n");
	std::fflush(stdout);

	const FMaterialCooked Record = M3Detail::MakeFormatFixture();
	std::vector<std::byte> Image;
	EMaterialCookedErrorType EncodeError = EMaterialCookedErrorType::BadMagic;
	Expect(Maho::SerializeMaterialCooked(Record, Image, &EncodeError) && !Image.empty()
			&& EncodeError == EMaterialCookedErrorType::None,
		"M3.A1: SerializeMaterialCooked produced an image and reported no error");
	if (Image.size() <= Maho::KMaterialCookedHeaderBytes)
	{
		Expect(false, "M3.A1: HARD: the image is larger than its 64-byte header");
		return;
	}

	// ---- A2: the header, field by field -----------------------------------------------------------
	Expect(M3Detail::PeekU32(Image, 0u) == Maho::KMaterialCookedMagic,
		"M3.A2: header[0..4) is the 'MHMC' magic (0x434D484D)");
	Expect(M3Detail::PeekU16(Image, 4u) == Maho::KMaterialCookedVersion,
		"M3.A2: header[4..6) is the container version (1)");
	Expect(M3Detail::PeekU16(Image, 6u) == Maho::KMaterialCookedHeaderBytes,
		"M3.A2: header[6..8) is HeaderBytes (64) -- the payload's offset is not a guess");
	Expect(M3Detail::PeekU32(Image, 8u) == Maho::KMaterialCookedAbiVersion,
		"M3.A2: header[8..12) is the material ABI version");
	Expect(M3Detail::PeekU32(Image, 12u) == static_cast<std::uint32_t>(Record.Platforms.size()),
		"M3.A2: header[12..16) is PlatformCount and agrees with the record");
	Expect(M3Detail::PeekU64(Image, 16u) == Record.ContentHash.High
			&& M3Detail::PeekU64(Image, 24u) == Record.ContentHash.Low,
		"M3.A2: header[16..32) is the 128-bit content hash (High, then Low)");
	const std::uint64_t PayloadBytes = M3Detail::PeekU64(Image, 32u);
	Expect(PayloadBytes == static_cast<std::uint64_t>(Image.size()) - Maho::KMaterialCookedHeaderBytes,
		"M3.A2: header[32..40) is PayloadBytes and equals (image size - 64)");
	const std::span<const std::byte> Payload = std::span<const std::byte>(Image).subspan(
		Maho::KMaterialCookedHeaderBytes);
	Expect(M3Detail::PeekU64(Image, 40u)
			== Maho::MaterialCookedDetail::ComputeMaterialCookedPayloadHash64(Payload),
		"M3.A2: header[40..48) is SHA256_64 of the payload (the engine's ONE hash, truncated to 64 bits)");

	// ---- A3: the full round trip -----------------------------------------------------------------
	FMaterialCooked Decoded;
	EMaterialCookedErrorType DecodeError = EMaterialCookedErrorType::BadMagic;
	Expect(Maho::DeserializeMaterialCooked(Image, Decoded, &DecodeError)
			&& DecodeError == EMaterialCookedErrorType::None,
		"M3.A3: DeserializeMaterialCooked accepted the image it was given");
	Expect(M3Detail::RecordsMatch(Record, Decoded),
		"M3.A3: HARD: every field round-tripped (identity, classification, outline, analysis, the frozen "
		"layout WITH its authored defaults, and every pass's three FProgramKeys + binding counts)");
	Expect(Decoded.Defaults.size() == Decoded.Layout.Slots.size() && Decoded.Defaults.size() == 4u,
		"M3.A3: the authored defaults are index-aligned with the frozen slots (4 parameters)");
	Expect(Decoded.Defaults[0].DefaultFloat4.X == 0.42f && Decoded.Defaults[2].DefaultBool
			&& Decoded.Defaults[3].DefaultFloat4.Y == 0.6f,
		"M3.A3: HARD: the authored DEFAULT values survived (0.42, bFeature=true, Moss.Tint.y=0.6) -- a "
		"cooked material's instances must start from what the author wrote, not from zero");

	// ---- A4: determinism -------------------------------------------------------------------------
	std::vector<std::byte> ImageAgain;
	EMaterialCookedErrorType SecondError = EMaterialCookedErrorType::BadMagic;
	Expect(Maho::SerializeMaterialCooked(Record, ImageAgain, &SecondError) && ImageAgain == Image,
		"M3.A4: HARD: two serializations of one record are BYTE-IDENTICAL (no timestamp, no path, no "
		"unordered iteration)");

	FMaterialCooked ReversedPlatforms = Record;
	std::swap(ReversedPlatforms.Platforms[0], ReversedPlatforms.Platforms[1]);
	std::vector<std::byte> ImageReversed;
	Expect(ReversedPlatforms.Platforms[0].Platform == EShaderPlatformType::Vulkan12
			&& Maho::SerializeMaterialCooked(ReversedPlatforms, ImageReversed) && ImageReversed == Image,
		"M3.A4: HARD: a record whose platform vector is in the WRONG order serializes to the SAME bytes -- "
		"the writer sorts, so a cook is a pure function of its inputs");

	// ---- A5..A10: the six corruption negatives ---------------------------------------------------
	const auto ExpectRejected = [](const std::vector<std::byte>& Corrupt, EMaterialCookedErrorType Expected,
		const char* Label)
	{
		FMaterialCooked Rejected;
		EMaterialCookedErrorType Error = EMaterialCookedErrorType::None;
		const bool bAccepted = Maho::DeserializeMaterialCooked(Corrupt, Rejected, &Error);
		std::printf("[M3]   negative: %-22s -> %s\n", Maho::ToString(Expected), Maho::ToString(Error));
		Expect(!bAccepted && Error == Expected, Label);
	};

	ExpectRejected(M3Detail::Patched(Image, 0u, std::byte{ 0x00u }), EMaterialCookedErrorType::BadMagic,
		"M3.A5: a wrong magic (0x00) is refused as BadMagic, not reinterpreted");

	const std::vector<std::byte> BadVersion = M3Detail::Patched(
		M3Detail::Patched(Image, 4u, std::byte{ 0x02u }), 5u, std::byte{ 0x00u });
	ExpectRejected(BadVersion, EMaterialCookedErrorType::UnsupportedVersion,
		"M3.A6: container version 2 is refused as UnsupportedVersion (a newer file must never be guessed at)");

	const std::vector<std::byte> BadAbi = M3Detail::Patched(Image, 8u, std::byte{ 0xFEu });
	ExpectRejected(BadAbi, EMaterialCookedErrorType::AbiMismatch,
		"M3.A7: a different material ABI version is refused as AbiMismatch (the payload parses, the "
		"CONTENT is from another layout)");

	std::vector<std::byte> HeaderOnly = Image;
	HeaderOnly.resize(32u);
	ExpectRejected(HeaderOnly, EMaterialCookedErrorType::TruncatedHeader,
		"M3.A8a: an image shorter than its 64-byte header is refused as TruncatedHeader");

	std::vector<std::byte> ShortPayload = Image;
	ShortPayload.resize(ShortPayload.size() - 4u);
	ExpectRejected(ShortPayload, EMaterialCookedErrorType::PayloadBytesMismatch,
		"M3.A8b: an image four bytes shorter than PayloadBytes declares is refused as PayloadBytesMismatch");

	const std::vector<std::byte> Tampered = M3Detail::Flipped(Image, Maho::KMaterialCookedHeaderBytes + 8u);
	ExpectRejected(Tampered, EMaterialCookedErrorType::PayloadHashMismatch,
		"M3.A9: HARD: one flipped payload byte is caught by SHA256_64 -- a `.mcmat` is not trusted because "
		"it parsed");

	std::vector<std::byte> UnsortedPayload;
	EMaterialCookedErrorType WriteError = EMaterialCookedErrorType::None;
	Expect(Maho::MaterialCookedDetail::WriteMaterialCookedPayload(ReversedPlatforms, UnsortedPayload,
			/*bSortPlatforms=*/false, &WriteError),
		"M3.A10: a deliberately UNSORTED payload could be built (sorting disabled for this one probe)");
	const std::vector<std::byte> UnsortedImage = M3Detail::ComposeImage(ReversedPlatforms, UnsortedPayload);
	ExpectRejected(UnsortedImage, EMaterialCookedErrorType::PlatformTableUnsorted,
		"M3.A10: HARD: an out-of-order platform table is refused as PlatformTableUnsorted -- a file that "
		"claims an order and is not in it cannot be trusted for anything else either");

	ExpectRejected({}, EMaterialCookedErrorType::EmptyImage,
		"M3.A11: a zero-byte image is refused as EmptyImage (there is not even a header)");

	// ---- A12: the asset/default adapters --------------------------------------------------------
	const FMaterialAsset Rebuilt = Maho::MakeMaterialAssetFromCooked(Decoded);
	Expect(Rebuilt.Name == Record.Name && Rebuilt.Guid == Record.AssetGuid
			&& Rebuilt.BlendMode == Record.BlendMode && Rebuilt.ShadingModel == Record.ShadingModel
			&& Rebuilt.UsageFlags == Record.UsageFlags && Rebuilt.bTwoSided == Record.bTwoSided
			&& Rebuilt.Params.size() == Decoded.Layout.Slots.size(),
		"M3.A12: MakeMaterialAssetFromCooked rebuilt an addressable asset (identity, classification and the "
		"flattened schema) from the cooked tables alone");
	const Maho::FMaterialParamDesc* const RoughnessParam = Rebuilt.FindParam("Roughness");
	Expect(RoughnessParam != nullptr && RoughnessParam->DefaultFloat4.X == 0.42f,
		"M3.A12: HARD: the rebuilt schema carries the authored default (0.42), so an instance resolves the "
		"same values a source-registered material would");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// The module cycles: B (compiler installed) -> C (compiler unloaded) -> D (never installed)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

namespace M3Detail
{

/// @brief The dev / editor batch: everything a source material needs, INCLUDING the compiler.
inline constexpr std::array<std::string_view, 15> KDevBatch{ {
	"Log", "Paths", "Config", "Platform", "RHI", "VFS", "ShaderProgram", "ShaderProgramCompiler",
	"MaterialCompiler", "Material", "Archive", "Reflect", "Asset", "Name", "Transaction",
} };

/// @brief The SHIPPED batch: the same runtime chain with NO compiler plugin of ANY kind.
///
/// `ShaderProgramCompiler` is absent on purpose as well: a shipped process needs neither the `shaderc`
/// owner nor the material compiler, so Part D proves the cooked path in a state that has never seen
/// either. (`Material` names only `ShaderProgram`; every compiler reaches it by reverse registration, so
/// this batch is a legal install for the module manager rather than a "missing dependency" failure.)
inline constexpr std::array<std::string_view, 13> KShipBatch{ {
	"Log", "Paths", "Config", "Platform", "RHI", "VFS", "ShaderProgram",
	"Material", "Archive", "Reflect", "Asset", "Name", "Transaction",
} };

/// @brief The arbitrary shader revision this suite bakes its library with (M4 introduces the real one).
inline constexpr std::uint64_t KTestShaderRevision = 0x4D33000000000001ull;

/// @brief The arbitrary toolchain digest the library records (it is a fingerprint, not a check).
inline constexpr std::uint64_t KTestToolchainDigest64 = 0x1122334455667788ull;

} // namespace M3Detail

/// @brief Part B + C: cook with the compiler, then prove the cooked material loads WITHOUT it.
inline void RunCookedRegistrationTests()
{
	std::printf("[M3] cooked registration: dev-path delegation, cook, compiler unload, MHSL load\n");
	std::fflush(stdout);

	const FMaterialAsset Opaque      = M3Detail::MakeOpaqueFixture();
	const FMaterialAsset Translucent = M3Detail::MakeTranslucentFixture();

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	const bool bInstalled = Modules.InstallBatch(M3Detail::KDevBatch)
		&& Modules.IsInstalled("MaterialCompiler") && Modules.IsInstalled("Material")
		&& Modules.IsInstalled("ShaderProgram") && Modules.IsInstalled("ShaderProgramCompiler")
		&& Modules.IsInstalled("RHI");
	Expect(bInstalled, "M3.B1: MaterialCompiler + Material + ShaderProgram + ShaderProgramCompiler + RHI "
		"installed anonymously (zero .lib import from the Sandbox)");

	IMaterialService* const    Material  = Maho::GetMaterialService();
	IMaterialCompiler* const   Cook      = Maho::GetMaterialCompiler();
	IShaderProgramLibrary* const Library = Maho::GetShaderProgramLibrary();
	if (!bInstalled || Material == nullptr || Cook == nullptr || Library == nullptr)
	{
		std::printf("[M3] SKIP: the material pipeline could not be installed on this machine\n");
		std::fflush(stdout);
		Expect(false, "M3.B1: HARD: the three services resolved across the DLL boundaries");
		Modules.UninstallAll();
		return;
	}
	Expect(true, "M3.B1: IMaterialService + IMaterialCompiler + IShaderProgramLibrary all resolved");

	FMaterialServiceConfig Config;
	Config.MaxInstances = 8;
	Config.MaxParamVec4 = 128;
	Config.MaxTextureRefs = 32;
	// ONE permutation per pump: the dev-path probe must cost exactly one compile, not a burst of them.
	Config.MaxCompilesPerPump = 1;
	Expect(Material->Initialize(Config), "M3.B1: the material service initialized (CPU-only: no device)");
	Expect(Material->HasFallbackCompiler(),
		"M3.B1: HARD: the compiler reverse-registered itself into IMaterialService at ITS Startup()");
	Expect(!Material->IsGpuReady(), "M3.B1: no device -- every assertion below is pure CPU");

	// ---- B2: the dev-path delegation ---------------------------------------------------------------
	FMaterialCompileDiagnostic Diag;
	const FMaterialHandle DevHandle = Material->RegisterMaterial(Opaque, &Diag);
	Expect(DevHandle.IsValid() && Diag.bSuccess,
		"M3.B2: RegisterMaterial delegated the analysis to the compiler and accepted the source material");

	FMaterialStaticAnalysisResult Analysis;
	FMaterialParamLayout          Layout;
	Expect(Material->AnalyzeMaterial(Opaque, Analysis, Layout, Diag) && Diag.bSuccess
			&& Layout.FindSlot("Roughness") != nullptr,
		"M3.B2: AnalyzeMaterial delegated (the analyzer is a compiler-side pass since M3)");

	std::string Glsl;
	Expect(Material->CompileCheck(Opaque, EVertexFactoryType::LocalMesh, EMaterialPassType::MaterialShading,
			Diag, &Glsl) && Glsl.find("#version 460") != std::string::npos,
		"M3.B2: CompileCheck EMITTED a complete GLSL stage (a compiler-side text transform, no `shaderc`)");

	std::string SelfTestReport;
	std::uint32_t SelfTestFailures = 0;
	Expect(Material->RunCpuMathReferenceSelfTest(SelfTestReport, SelfTestFailures)
			&& SelfTestFailures == 0u,
		"M3.B2: HARD: RunCpuMathReferenceSelfTest delegated to the compiler and still reports ZERO failures "
		"(the CPU oracle moved without changing a constant)");

	// ---- B3: one real dev-path permutation compile through the unified ShaderDDC ---------------------
	//
	// The job TABLE is Runtime (`Material`), the COMPILE is not: the pump calls the compiler, which calls
	// `IShaderProgramCompiler::CompileGlsl`, which is the ONE ShaderDDC + `shaderc`. The opaque fixture has
	// exactly one legal permutation (`MaterialShading`), so "one pump, one attempt" is a precise claim.
	const std::uint32_t CompilesBefore = Material->GetStats().ShaderCompileCount;
	Material->PumpAsyncCompilations(0u);
	const Maho::FMaterialServiceStats AfterPump = Material->GetStats();
	std::printf("[M3] dev-path pump: attempts=%u (was %u) pending=%u\n", AfterPump.ShaderCompileCount,
		CompilesBefore, AfterPump.PendingCompiles);
	Expect(AfterPump.ShaderCompileCount == CompilesBefore + 1u && AfterPump.PendingCompiles == 0u,
		"M3.B3: HARD: the pump claimed EXACTLY the one permutation the pruning matrix allows and handed it "
		"to the compiler (the job table is Runtime, the emission and the `shaderc` call are not)");

	// ---- B4: the cook ------------------------------------------------------------------------------
	const std::array<EShaderPlatformType, 1> Vulkan11Only{ { EShaderPlatformType::Vulkan11 } };

	std::vector<std::byte>             OpaqueImage;
	std::vector<FMaterialCompiledBlob> OpaqueBlobs;
	Expect(Cook->CookMaterialToBytes(Opaque, {}, Vulkan11Only, OpaqueImage, OpaqueBlobs, &Diag),
		"M3.B4: CookMaterialToBytes(Opaque, {Vulkan11}) succeeded");
	Expect(OpaqueImage.size() > Maho::KMaterialCookedHeaderBytes && !OpaqueBlobs.empty(),
		"M3.B4: the cook produced a `.mcmat` image AND the SPIR-V blobs behind its keys");

	bool bEveryBlobIsReal = true;
	for (const FMaterialCompiledBlob& Blob : OpaqueBlobs)
	{
		bEveryBlobIsReal = bEveryBlobIsReal && M3Detail::IsValidSpirv(Blob.Words) && Blob.Key.IsValid()
			&& Blob.Platform == EShaderPlatformType::Vulkan11;
	}
	Expect(bEveryBlobIsReal,
		"M3.B4: HARD: every blob is a REAL SPIR-V module (0x07230203) filed under its content key for "
		"Vulkan11 -- these are the exact bytes a `MHSL` library stores");

	// ---- B5: the cook is deterministic --------------------------------------------------------------
	std::vector<std::byte>             OpaqueImageAgain;
	std::vector<FMaterialCompiledBlob> OpaqueBlobsAgain;
	Expect(Cook->CookMaterialToBytes(Opaque, {}, Vulkan11Only, OpaqueImageAgain, OpaqueBlobsAgain, &Diag)
			&& OpaqueImageAgain == OpaqueImage,
		"M3.B5: HARD: two cooks of one material are BYTE-IDENTICAL (a cook is a pure function of its "
		"inputs: no timestamp, no unordered iteration, no device probe)");

	// ---- B6: a RASTER (vertex + fragment) cook ------------------------------------------------------
	std::vector<std::byte>             TranslucentImage;
	std::vector<FMaterialCompiledBlob> TranslucentBlobs;
	Expect(Cook->CookMaterialToBytes(Translucent, {}, Vulkan11Only, TranslucentImage, TranslucentBlobs,
			&Diag),
		"M3.B6: the translucent material cooked (its one legal permutation is a RASTER pass)");

	FMaterialCooked OpaqueRecord;
	EMaterialCookedErrorType FormatError = EMaterialCookedErrorType::BadMagic;
	Expect(Maho::DeserializeMaterialCooked(OpaqueImage, OpaqueRecord, &FormatError),
		"M3.B6: the cooked OPAQUE image decodes back into a record");
	const FMaterialCookedPlatformEntry* const OpaqueSection = OpaqueRecord.FindPlatform(
		EShaderPlatformType::Vulkan11);
	bool bOpaquePassShaped = OpaqueSection != nullptr && !OpaqueSection->Passes.empty();
	if (bOpaquePassShaped)
	{
		const FMaterialCookedPassProgram& Pass = OpaqueSection->Passes.front();
		const Maho::FMaterialSet0BindingCounts ExpectedCounts =
			Maho::ResolveMaterialSet0BindingCounts(Pass.PassType, Pass.bBindless);
		bOpaquePassShaped = Pass.PassType == EMaterialPassType::MaterialShading && Pass.ComputeKey.IsValid()
			&& !Pass.VertexKey.IsValid() && !Pass.FragmentKey.IsValid()
			&& Pass.UniformBindings == ExpectedCounts.UniformBindings
			&& Pass.SampledBindings == ExpectedCounts.SampledBindings
			&& Pass.StorageBindings == ExpectedCounts.StorageBindings;
	}
	Expect(bOpaquePassShaped,
		"M3.B6: HARD: the opaque record has exactly the ONE permutation the pruning matrix allows (a "
		"compute-only `MaterialShading` pass whose Set 0 counts are the shared ABI's)");

	FMaterialCooked TranslucentRecord;
	Expect(Maho::DeserializeMaterialCooked(TranslucentImage, TranslucentRecord, &FormatError),
		"M3.B6: the cooked TRANSLUCENT image decodes back into a record");
	const FMaterialCookedPlatformEntry* const TranslucentSection =
		TranslucentRecord.FindPlatform(EShaderPlatformType::Vulkan11);
	bool bTranslucentPassShaped = TranslucentSection != nullptr && !TranslucentSection->Passes.empty();
	if (bTranslucentPassShaped)
	{
		bool bFoundRaster = false;
		for (const FMaterialCookedPassProgram& Pass : TranslucentSection->Passes)
		{
			if (Pass.PassType == EMaterialPassType::ForwardTranslucent && Pass.VertexKey.IsValid()
				&& Pass.FragmentKey.IsValid() && !Pass.ComputeKey.IsValid())
			{
				bFoundRaster = true;
			}
		}
		bTranslucentPassShaped = bFoundRaster;
	}
	Expect(bTranslucentPassShaped,
		"M3.B6: HARD: the translucent record carries a FORWARD-TRANSLUCENT pass with a vertex AND a "
		"fragment key (and no compute key) -- a raster permutation really is cookable");

	// ---- B7: the SERVICE-level negatives ------------------------------------------------------------
	std::vector<std::byte> BadImage = M3Detail::Patched(OpaqueImage, 0u, std::byte{ 0x00u });
	Expect(!Material->RegisterCookedMaterialBytes(BadImage, &Diag).IsValid() && !Diag.bSuccess
			&& !Diag.Message.empty(),
		"M3.B7: a corrupt `.mcmat` (bad magic) is REFUSED by the service with a diagnostic naming the error");

	// A record that ONLY carries a Vulkan12 section, produced by re-encoding the decoded record (no second
	// cook: the point of this negative is the PLATFORM CHECK, which comes before any key is looked at).
	FMaterialCooked Only12Record = OpaqueRecord;
	Only12Record.Platforms[0].Platform = EShaderPlatformType::Vulkan12;
	std::vector<std::byte> Only12Image;
	Expect(Maho::SerializeMaterialCooked(Only12Record, Only12Image),
		"M3.B7: a Vulkan12-only record could be encoded (the negative below needs such a file)");
	Expect(!Material->RegisterCookedMaterialBytes(Only12Image, &Diag).IsValid() && !Diag.bSuccess,
		"M3.B7: HARD: a `.mcmat` that has no section for THIS process's platform is refused (a material "
		"baked for another target must be re-cooked, never guessed at)");

	// No shader library is loaded yet, so every key necessarily misses: this is the "material and
	// ShaderLibrary.bin are out of sync" rejection, moved from the first frame to LOAD time.
	Expect(!Material->RegisterCookedMaterialBytes(OpaqueImage, &Diag).IsValid() && !Diag.bSuccess,
		"M3.B7: HARD: with NO shader library loaded, every `FProgramKey` misses and the material is refused "
		"(the contract's \"fail at load, never at the first draw\")");

	// ---- C1: unload the compiler -------------------------------------------------------------------
	Expect(Modules.Uninstall("MaterialCompiler") && !Modules.IsInstalled("MaterialCompiler")
			&& Maho::GetMaterialCompiler() == nullptr,
		"M3.C1: MaterialCompiler.dll unloaded (its IMaterialCompiler service and its fallback callback "
		"withdrawn)");
	Expect(!Material->HasFallbackCompiler(),
		"M3.C1: HARD: HasFallbackCompiler() is FALSE once the DLL is gone");

	Expect(!Material->RegisterMaterial(Opaque, &Diag).IsValid() && !Diag.bSuccess && !Diag.Message.empty(),
		"M3.C1: HARD: RegisterMaterial is refused with a readable diagnostic -- no crash and no hidden "
		"compile in a Runtime module");
	FMaterialStaticAnalysisResult UnusedAnalysis;
	FMaterialParamLayout          UnusedLayout;
	Expect(!Material->AnalyzeMaterial(Opaque, UnusedAnalysis, UnusedLayout, Diag) && !Diag.bSuccess,
		"M3.C1: AnalyzeMaterial is refused (the analyzer left with the compiler)");
	FMaterialCompileDiagnostic MappedDiag;
	Expect(!Material->MapCompilerDiagnostic("synthetic.log:10004: error: nope", "synthetic.frag", MappedDiag)
			&& !MappedDiag.bSuccess,
		"M3.C1: MapCompilerDiagnostic is refused (the `#line` mapper left with the emitter)");
	std::string   SelfTestAfterUnload;
	std::uint32_t FailuresAfterUnload = 99u;
	Expect(!Material->RunCpuMathReferenceSelfTest(SelfTestAfterUnload, FailuresAfterUnload)
			&& FailuresAfterUnload == 0u && !SelfTestAfterUnload.empty(),
		"M3.C1: RunCpuMathReferenceSelfTest reports the missing compiler instead of a fake PASS");
	Expect(Material->ComputeMaterialContentHash(Opaque) == Maho::FMaterialHash128{},
		"M3.C1: ComputeMaterialContentHash returns the INVALID hash instead of a plausible wrong one");
	Expect(Maho::EvaluateMaterialFoliageWrapNoL(-1.0f) > 0.0f,
		"M3.C1: the header-only CPU math in IMaterial.h still answers -- it never needed a compiler, and it "
		"did not move");

	// ---- C2: build + load the `MHSL` library from the cook's own blobs ------------------------------
	std::vector<FMaterialCompiledBlob> AllBlobs = OpaqueBlobs;
	AllBlobs.insert(AllBlobs.end(), TranslucentBlobs.begin(), TranslucentBlobs.end());
	std::vector<std::byte> LibraryImage;
	Expect(M3Detail::BuildShaderLibrary(AllBlobs, M3Detail::KTestShaderRevision,
			M3Detail::KTestToolchainDigest64, LibraryImage),
		"M3.C2: the format's own WRITER produced an `MHSL` v1 library from the cook's blobs");

	std::string LoadError;
	Expect(!Library->LoadLibraryFromBytes(LibraryImage, M3Detail::KTestShaderRevision + 1u, &LoadError)
			&& !LoadError.empty(),
		"M3.C2: a library baked for ANOTHER shader revision is refused (the extension cannot be ignored)");
	Expect(Library->LoadLibraryFromBytes(LibraryImage, M3Detail::KTestShaderRevision, &LoadError),
		"M3.C2: the library loaded against the revision it was baked for");

	// ---- C3: register the cooked materials with ZERO compiler in the process ------------------------
	EShaderPlatformType DevicePlatform{};
	Expect(Maho::GetDeviceShaderPlatform(DevicePlatform) && DevicePlatform == EShaderPlatformType::Vulkan11,
		"M3.C3: the process's SPIR-V target comes from the installed RHI service (Desktop -> Vulkan11)");

	const FMaterialHandle CookedHandle = Material->RegisterCookedMaterialBytes(OpaqueImage, &Diag);
	Expect(CookedHandle.IsValid() && Diag.bSuccess,
		"M3.C3: HARD: RegisterCookedMaterialBytes succeeded with NO MaterialCompiler.dll in the process");

	std::size_t MissingKeys = 0u;
	Expect(M3Detail::EveryKeyAcquires(*Library, OpaqueRecord, DevicePlatform, MissingKeys)
			&& MissingKeys == 0u,
		"M3.C3: HARD: every non-empty FProgramKey of the record is in the loaded library (a direct "
		"`Acquire` per key, not a claim)");

	Maho::FMaterialHash128 CookedHash;
	Expect(Material->GetMaterialContentHash(CookedHandle, CookedHash)
			&& CookedHash == OpaqueRecord.ContentHash,
		"M3.C3: the registered material reports the COOKED content hash (the `.mmat` / `.mcmat` match key)");
	FMaterialParamLayout CookedLayout;
	Expect(Material->GetMaterialParamLayout(CookedHandle, CookedLayout)
			&& CookedLayout.LayoutHash == OpaqueRecord.Layout.LayoutHash
			&& CookedLayout.Slots.size() == OpaqueRecord.Layout.Slots.size(),
		"M3.C3: HARD: the frozen layout came straight out of the record (same hash, same slot count) -- no "
		"analyzer ran");
	FMaterialAsset CookedAsset;
	Expect(Material->GetMaterial(CookedHandle, CookedAsset) && CookedAsset.Name == OpaqueRecord.Name
			&& !CookedAsset.Params.empty(),
		"M3.C3: the record rebuilt an addressable asset (name + flattened schema) for the instance writer");

	Maho::FMaterialInstanceAsset InstanceDesc;
	InstanceDesc.Name = "MI_M3_Cooked";
	InstanceDesc.ParentMaterialHandle = CookedHandle;
	const FMaterialInstanceHandle CookedInstance = Material->CreateInstance(InstanceDesc);
	Expect(CookedInstance.IsValid(), "M3.C3: an instance was created over the COOKED layout");
	Expect(Material->SetInstanceScalar(CookedInstance, "Roughness", 0.9f),
		"M3.C3: HARD: the cooked layout's parameter names are addressable (Roughness)");
	Expect(!Material->SetInstanceScalar(CookedInstance, "NotDeclared", 1.0f),
		"M3.C3: an undeclared parameter is still refused (the frozen schema is the authority)");

	Maho::FMaterialPipelineTargetDesc TargetDesc;
	Expect(!Material->GetOrFallbackGraphicsPipeline(CookedInstance, EVertexFactoryType::LocalMesh,
			EMaterialPassType::MaterialShading, TargetDesc).IsValid(),
		"M3.C3: with no device the pipeline call answers INVALID gracefully (a CPU-only process never "
		"faults on a draw request)");

	const FMaterialHandle TranslucentHandle = Material->RegisterCookedMaterialBytes(TranslucentImage, &Diag);
	Expect(TranslucentHandle.IsValid() && Diag.bSuccess,
		"M3.C3: HARD: the vertex + fragment cooked material registered too (both stage keys resolved)");
	Expect(Material->GetStats().MaterialCount >= 3u,
		"M3.C3: the service reports the source material and both cooked ones");

	// ---- C4: tear down -----------------------------------------------------------------------------
	Material->Shutdown();
	Modules.UninstallAll();
	Expect(Maho::GetMaterialService() == nullptr && Maho::GetMaterialCompiler() == nullptr
			&& Modules.InstalledCount() == 0u,
		"M3.C4: every plugin of the chain uninstalled cleanly (material, compiler, library, RHI, count 0)");

	// ════════════════════════════════════════════════════════════════════════════════════════════════
	// Part D -- a FRESH process state that NEVER installed a compiler (the SHIP shape)
	// ════════════════════════════════════════════════════════════════════════════════════════════════
	Maho::FModuleManager Ship;
	Ship.SetShadowCopyEnabled(true);
	const bool bShipInstalled = Ship.InstallBatch(M3Detail::KShipBatch)
		&& !Ship.IsInstalled("MaterialCompiler") && !Ship.IsInstalled("ShaderProgramCompiler")
		&& Ship.IsInstalled("Material") && Ship.IsInstalled("ShaderProgram");
	Expect(bShipInstalled,
		"M3.D1: the SHIPPED batch installed with NEITHER compiler plugin (no MaterialCompiler, no "
		"ShaderProgramCompiler) -- the exact runtime shape of a shipped process");

	IMaterialService* const      ShipMaterial = Maho::GetMaterialService();
	IShaderProgramLibrary* const ShipLibrary  = Maho::GetShaderProgramLibrary();
	Expect(ShipMaterial != nullptr && ShipLibrary != nullptr,
		"M3.D1: the ship process resolved IMaterialService and IShaderProgramLibrary");
	if (ShipMaterial != nullptr && ShipLibrary != nullptr && bShipInstalled)
	{
		Expect(ShipMaterial->Initialize(Config), "M3.D1: the ship process initialized the material service");
		Expect(!ShipMaterial->HasFallbackCompiler(),
			"M3.D1: HARD: NO fallback compiler exists in this process state -- not now, not ever");
		Expect(!ShipMaterial->RegisterMaterial(Translucent, &Diag).IsValid() && !Diag.bSuccess,
			"M3.D1: HARD: a source `.mmat` is refused in the ship shape (Ship never parses source)");

		std::string ShipLoadError;
		Expect(ShipLibrary->LoadLibraryFromBytes(LibraryImage, M3Detail::KTestShaderRevision, &ShipLoadError),
			"M3.D1: the baked `ShaderLibrary.bin` loaded in the ship process");
		const FMaterialHandle ShipHandle = ShipMaterial->RegisterCookedMaterialBytes(TranslucentImage, &Diag);
		Expect(ShipHandle.IsValid() && Diag.bSuccess,
			"M3.D2: HARD: a cooked material registered in a process that NEVER loaded MaterialCompiler.dll "
			"-- no emitter, no analyzer, no `shaderc`, no GLSL");

		std::size_t ShipMissing = 0u;
		Expect(M3Detail::EveryKeyAcquires(*ShipLibrary, TranslucentRecord, DevicePlatform, ShipMissing)
				&& ShipMissing == 0u,
			"M3.D2: HARD: the vertex + fragment keys really are in that library (`Acquire` per key)");

		ShipMaterial->Shutdown();
	}
	Ship.UninstallAll();
	Expect(Maho::GetMaterialService() == nullptr && Ship.InstalledCount() == 0u,
		"M3.D3: the ship process tore down to zero services and zero modules");

	std::printf("[M3] split verified: format / cook / no-compiler load / ship shape\n");
	std::fflush(stdout);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the M3 material-split suite (Part A is pure CPU; B..D install plugins ANONYMOUSLY).
inline void RunM3MaterialSplitTests()
{
	// The compile-time half, reported through the same `Expect` ledger (a build-time fact is still a fact
	// the log should show).
	Expect(Maho::KMaterialCookedHeaderBytes == 64u && CCarriesCookedMaterialApi<IMaterialService>,
		"M3.G0: the 64-byte header and the cooked-material service surface are compile-time facts "
		"(static_assert-enforced)");

	RunMaterialCookedFormatTests();
	RunCookedRegistrationTests();
}

} // namespace MahoSandboxM3Material