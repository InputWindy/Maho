/// @file
/// @brief `Water`'s engine ShaderCatalog: the three programs of the optics mechanism, registered by ID so a
///        caller (or `MahoShaderCook`) can ask for them without ever holding GLSL.
///
/// | program id | stage | assembly | variants |
/// |---|---|---|---|
/// | `"Water.Vertex"`           | `Vertex`   | `BuildVertexGlsl()`           | 1 (no defines) |
/// | `"Water.QuadTreeVertex"`   | `Vertex`   | `BuildQuadTreeVertexGlsl()`   | 1 (no defines) |
/// | `"Water.Fragment"`         | `Fragment` | `BuildFragmentGlsl(ShoreSdf, SkyCube)` | 4 (`WATER_SHORE_SDF` x `WATER_SKY_CUBE`) |
///
/// ## Why the fragment stage is ONE program with FOUR variants, and not four programs
///
/// `WaterShaders.h` already declares the domain once (`KWaterFragmentVariantDomain`: two axes, `4`
/// candidates, all `Legal`) and resolves it with `ResolveWaterFragmentVariant`. The four combinations are
/// the same program compiled against different `#define`s -- the pre-F4b code spelled the difference as the
/// TEXT of four `Preamble` parts, which is exactly the shape that let the four bytes drift apart. So this
/// catalog registers ONE program and exposes the domain through
/// `FRegisteredShaderProgram::EnumerateVariants`: a cook enumerates `(ShoreSdf, SkyCube)` from the resolver
/// the module already uses, and the `Assemble` thunk below DECODES the same pair back into the exact
/// `BuildFragmentGlsl` call. Neither half can enumerate a variant the other cannot assemble.
///
/// ## Why `DEPS` names only header-only interface targets
///
/// This translation unit is compiled INTO `ShaderProgramCompiler` (`TYPE Compiler`) by
/// `maho_register_shader_catalog` -- it is not part of `Water.dll`'s source list, so `Water` never gains a
/// compiler include path and `Water.dll`'s PE import table is unchanged. What it needs is header-only:
/// `Water.Interfaces` (`<Water/IWater.h>`, `WaterShaders.h`'s generated block / `.glsl.h` directories),
/// which in turn propagates `Render.Interfaces` (the `FShaderProgramDesc` assembler),
/// `RHI.Interfaces` and `Math` -- every one an `INTERFACE` library, i.e. an include path and never a `.lib`.
/// `Plugins/WorldFX/Water/CMakeLists.txt` states that attribution and exports `Private/` for
/// `WaterShaders.h`.
///
/// ## What is refused, and why refusing is the only honest answer
///
/// The two vertex stages and every non-varianted program have a FIXED part table: their bytes cannot depend
/// on a define set, so a non-empty one is REFUSED rather than silently dropped. The content key covers the
/// assembled bytes, so accepting an ignored define would file the module under a key that claims a variant
/// it is not -- a `ShaderDDC` entry nothing can ever reproduce. The fragment stage is the mirror image: it
/// refuses a set that is not exactly its two macros with a `0` / `1` value, because `#if
/// WATER_SHORE_SDF` needs an integer and a typo would otherwise become "the variant with the switch off".
#include <ShaderCompiler/IShaderProgramRegistry.h>

#include <WaterShaders.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Maho::ShaderCompiler
{

namespace
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The assembly helpers (one per SHAPE of program)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The assembly thunk of ONE variant-free stage: the desc's fixed part table, through the renderer's
///        ONE assembler, with a non-empty define set REFUSED (see the file comment).
/// @param IdName      the catalog id of the program (for the diagnostic -- the thunks are one function).
/// @param BuildSource the production assembler of that stage (`WaterShaders::Build*Glsl`).
[[nodiscard]] bool AssembleFixedStage(std::string_view IdName, std::string (*BuildSource)(),
	std::span<const FShaderDefineItem> Defines, std::string& OutGlsl, std::string* OutError)
{
	OutGlsl.clear();
	if (OutError != nullptr)
	{
		OutError->clear();
	}

	if (!Defines.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = std::string("'") + std::string(IdName)
				+ "' has no define-driven variants: its assembly is a fixed part table "
				  "(Private/WaterShaders.h), so a non-empty define set is refused instead of being "
				  "silently dropped from the content key";
		}
		return false;
	}

	OutGlsl = BuildSource();
	if (OutGlsl.empty())
	{
		// `AssembleShaderProgram` only returns empty when the desc failed its contract check, which is a
		// `MAHO_CHECKF` in a checked build. Staying total keeps a shipping tool honest: the caller gets a
		// diagnostic instead of a zero-byte stage that reaches `shaderc`.
		if (OutError != nullptr)
		{
			*OutError = std::string("'") + std::string(IdName)
				+ "' assembled to zero bytes: its program description failed the assembly contract (see "
				  "Render/ShaderProgramDesc.h)";
		}
		return false;
	}
	return true;
}

/// @brief The value token of the define whose NAME token is `Name`, or `nullptr` when the set has none.
///
/// A catalog thunk is handed `FShaderDefineItem`s -- 16-byte IDENTITY tokens, not text (see
/// `Shader/ShaderProgramKey.h`) -- so the only way to decode a variant is to compare tokens against the
/// tokens the program's OWN resolver produces. That is what keeps the enumeration and the assembly one
/// declaration: both sides build the tokens from the same `ResolveWaterFragmentVariant` texts.
[[nodiscard]] const FShaderDefineToken* FindDefineValue(std::span<const FShaderDefineItem> Defines,
	std::string_view Name) noexcept
{
	const FShaderDefineToken NameToken = FShaderDefineToken::FromText(Name);
	for (const FShaderDefineItem& Item : Defines)
	{
		if (Item.Name == NameToken)
		{
			return &Item.Value;
		}
	}
	return nullptr;
}

/// @brief What one `#if` switch decoded to.
enum class EDefinesSwitchType : std::uint8_t
{
	/// @brief The macro is not in the define set at all.
	Missing = 0,
	/// @brief The macro is present but its value is neither `0` nor `1`.
	Malformed = 1,
	/// @brief `#define <Name> 0`.
	Off = 2,
	/// @brief `#define <Name> 1`.
	On = 3,
};

/// @brief Decodes one define's VALUE token as an `#if` switch (`"0"` / `"1"`, nothing else).
[[nodiscard]] EDefinesSwitchType DecodeSwitch(const FShaderDefineToken* Value) noexcept
{
	if (Value == nullptr)
	{
		return EDefinesSwitchType::Missing;
	}
	if (*Value == FShaderDefineToken::FromText("1"))
	{
		return EDefinesSwitchType::On;
	}
	if (*Value == FShaderDefineToken::FromText("0"))
	{
		return EDefinesSwitchType::Off;
	}
	return EDefinesSwitchType::Malformed;
}

/// @brief `true` for the two decodes that can be assembled.
[[nodiscard]] constexpr bool IsDecoded(EDefinesSwitchType Value) noexcept
{
	return Value == EDefinesSwitchType::Off || Value == EDefinesSwitchType::On;
}

/// @brief The assembly thunk of `Water.Fragment`: the optics variant the define set names.
[[nodiscard]] bool AssembleWaterFragment(std::span<const FShaderDefineItem> Defines, std::string& OutGlsl,
	std::string* OutError)
{
	OutGlsl.clear();
	if (OutError != nullptr)
	{
		OutError->clear();
	}

	// The variant IS the two macros, so a set of any other SHAPE has no assembly here. Both names are
	// required and both values must be `0` / `1`: the body reads them with `#if`, and an undefined
	// identifier is `0` in the preprocessor but a typo is not -- refusing is what stops a misspelled
	// switch from silently becoming "the variant with that feature off".
	const EDefinesSwitchType ShoreSdf = DecodeSwitch(FindDefineValue(Defines, "WATER_SHORE_SDF"));
	const EDefinesSwitchType SkyCube  = DecodeSwitch(FindDefineValue(Defines, "WATER_SKY_CUBE"));
	if (Defines.size() != 2u || !IsDecoded(ShoreSdf) || !IsDecoded(SkyCube))
	{
		if (OutError != nullptr)
		{
			*OutError = std::string("'Water.Fragment' implements exactly the two-axis domain '")
				+ std::string(WaterShaders::KWaterFragmentVariantDomain.Name)
				+ "' -- the define set must be exactly {WATER_SHORE_SDF, WATER_SKY_CUBE}, each with the "
				  "value 0 or 1; the one that was passed cannot be assembled into any of the program's "
				  "four optics variants";
		}
		return false;
	}

	OutGlsl = WaterShaders::BuildFragmentGlsl(ShoreSdf == EDefinesSwitchType::On,
		SkyCube == EDefinesSwitchType::On);
	if (OutGlsl.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = "'Water.Fragment' assembled to zero bytes: the selected optics desc failed the "
				"assembly contract (see Render/ShaderProgramDesc.h)";
		}
		return false;
	}
	return true;
}

/// @brief The variant enumerator of `Water.Fragment`: the domain's `4` legal combinations, in its own
///        mixed-radix order, each as the `(Name, Value)` pair `AssembleWaterFragment` decodes.
void EnumerateWaterFragmentVariants(EShaderPlatformType Platform,
	const std::function<void(std::span<const FShaderDefineItem>)>& OnVariant)
{
	// Both axes are pure descriptor-shape switches (declare the sampler or not), so all four combinations
	// are legal on BOTH platforms -- the domain declares no `Classify` function at all. The parameter
	// exists so a future platform-gated axis can be added WITHOUT changing the enumerator's signature.
	(void)Platform;

	(void)EnumerateVariantDomain(WaterShaders::KWaterFragmentVariantDomain,
		[&OnVariant](std::span<const std::uint32_t> Values, EVariantLegalityType Legality,
			std::string_view Reason)
		{
			(void)Reason;
			if (Legality != EVariantLegalityType::Legal || Values.size() != 2u)
			{
				// `IllegalByDesign` / `IllegalOnPlatform` are NOT baked: the cook would have to assemble a
				// combination the family itself refuses. `HasNoLegalVariant` is impossible in this domain
				// (all four are legal), so an empty report here would be a real defect, not a skip.
				return;
			}

			const WaterShaders::FWaterFragmentVariantResolution Resolution =
				WaterShaders::ResolveWaterFragmentVariant(
					(Values[0] == 0u) ? WaterShaders::EWaterShoreSdfType::Off
									 : WaterShaders::EWaterShoreSdfType::On,
					(Values[1] == 0u) ? WaterShaders::EWaterSkyCubeType::Off
									 : WaterShaders::EWaterSkyCubeType::On);

			// `ResolveWaterFragmentVariant` always fills BOTH entries (the body needs both macros), so the
			// loop bound is the resolver's own `DefineCount` rather than a number written here.
			std::array<FShaderDefineItem, 2> Items{};
			std::size_t Count = 0u;
			for (std::size_t Index = 0; Index < Items.size() && Index < Resolution.DefineCount; ++Index)
			{
				Items[Index] = FShaderDefineItem::Make(Resolution.Defines[Index].Name,
					Resolution.Defines[Index].Value);
				++Count;
			}
			OnVariant(std::span<const FShaderDefineItem>(Items.data(), Count));
		});
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The program identities -- ONE literal each, pinned against the descs at BUILD time
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The stable catalog ids (what a caller passes to `AcquireProgram` / `Resolve`).
///
/// They differ from the descs' own `Id` strings (`"Water.VertexStage"`, `"Water.FragmentStage.ShoreSdf"`,
/// ...): the desc `Id` is the historical PIPELINE `DebugName` -- one per stage AND per variant -- while the
/// catalog keys on program IDENTITY, and the optics variants are one program with four define sets. `Name`
/// therefore carries the desc's name (what a log line and the cook manifest print) and `Id` carries the
/// stable id, and the `static_assert`s below pin the two so a rename cannot silently part them.
inline constexpr const char* KWaterVertexId         = "Water.Vertex";
inline constexpr const char* KWaterQuadTreeVertexId = "Water.QuadTreeVertex";
inline constexpr const char* KWaterFragmentId       = "Water.Fragment";

// The four optics variants are ONE program: the domain's size and the desc table's size must agree, or the
// enumerator would bake a combination with no desc (or leave a desc unreachable from the catalog).
static_assert(WaterShaders::KWaterFragmentVariantProgramDescs.size()
		== WaterShaders::KWaterFragmentVariantResolutions.size(),
	"the production desc table and the resolution table must have one entry per variant, in the same "
	"mixed-radix order");
static_assert(WaterShaders::KWaterFragmentVariantDomain.MaxCandidates
		== static_cast<std::uint64_t>(WaterShaders::KWaterFragmentVariantResolutions.size()),
	"the optics domain's declared upper bound must be the number of descs actually assembled");
static_assert(WaterShaders::KWaterFragmentAxes.size() == 2u,
	"`Water.Fragment` is a TWO-axis domain (`ShoreSdf` x `SkyCube`); `EnumerateWaterFragmentVariants` "
	"indexes `Values[0]` / `Values[1]` and would read past a shorter axis table");

// The stage of every registered program is the DESC's stage, never inferred from the id text.
static_assert(WaterShaders::KWaterVertexProgramDesc.Stage == EShaderStageType::Vertex,
	"`Water.Vertex` compiles as the vertex stage");
static_assert(WaterShaders::KWaterQuadTreeVertexProgramDesc.Stage == EShaderStageType::Vertex,
	"`Water.QuadTreeVertex` compiles as the vertex stage");
static_assert(WaterShaders::KWaterFragmentVariantProgramDescs[0u].Stage == EShaderStageType::Fragment,
	"`Water.Fragment` compiles as the fragment stage");

// The desc names this catalog reports (`Name`) are the historical pipeline debug names: pinning them here
// means a rename in `WaterShaders.h` fails THIS file's build instead of producing a program whose manifest
// row, log line and desc disagree.
static_assert(WaterShaders::KWaterVertexProgramDesc.Id == std::string_view("Water.VertexStage"),
	"`Water.Vertex` reports `KWaterVertexProgramDesc.Id`; a rename there must be reflected here");
static_assert(WaterShaders::KWaterQuadTreeVertexProgramDesc.Id
		== std::string_view("Water.QuadTreeVertexStage"),
	"`Water.QuadTreeVertex` reports `KWaterQuadTreeVertexProgramDesc.Id`; a rename there must be "
	"reflected here");
static_assert(WaterShaders::KWaterFragmentVariantProgramDescs[0u].Id
		== std::string_view("Water.FragmentStage.NoOptional"),
	"`Water.Fragment` reports the FIRST optics variant's desc name (the plain one); a rename there must be "
	"reflected here");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The registration helper
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Registers ONE variant-free stage, reading its `Name` / `Stage` from the desc it belongs to.
void RegisterFixedStage(IShaderProgramRegistry& Registry, const char* IdName,
	const FShaderProgramDesc& Desc, std::string (*BuildSource)())
{
	FRegisteredShaderProgram Entry;
	Entry.Id       = FProgramId::FromName(IdName);
	Entry.Name     = std::string(Desc.Id);
	Entry.Stage    = Desc.Stage;
	Entry.Assemble = [IdName, BuildSource](std::span<const FShaderDefineItem> Defines, std::string& OutGlsl,
		std::string* OutError) -> bool
	{
		return AssembleFixedStage(IdName, BuildSource, Defines, OutGlsl, OutError);
	};
	// `EnumerateVariants` stays EMPTY: this program has exactly one variant, the empty define set.

	// The registry logs (and refuses) an invalid / duplicate / thunk-less entry, so a `false` here is
	// already a diagnosed startup error. It is discarded only because THIS function has no error channel:
	// its signature is fixed by the generated dispatcher.
	(void)Registry.RegisterProgram(std::move(Entry));
}

} // namespace

/// @brief Registers every `Water` engine program with the build's catalog (see the file comment).
void RegisterWaterShaderCatalog(IShaderProgramRegistry& Registry)
{
	RegisterFixedStage(Registry, KWaterVertexId, WaterShaders::KWaterVertexProgramDesc,
		&WaterShaders::BuildVertexGlsl);
	RegisterFixedStage(Registry, KWaterQuadTreeVertexId, WaterShaders::KWaterQuadTreeVertexProgramDesc,
		&WaterShaders::BuildQuadTreeVertexGlsl);

	// The optics: ONE program, FOUR define sets, enumerated from the module's own domain.
	FRegisteredShaderProgram Fragment;
	Fragment.Id       = FProgramId::FromName(KWaterFragmentId);
	Fragment.Name     = std::string(WaterShaders::KWaterFragmentVariantProgramDescs[0u].Id);
	Fragment.Stage    = WaterShaders::KWaterFragmentVariantProgramDescs[0u].Stage;
	Fragment.Assemble = &AssembleWaterFragment;
	Fragment.EnumerateVariants = &EnumerateWaterFragmentVariants;
	(void)Registry.RegisterProgram(std::move(Fragment));
}

} // namespace Maho::ShaderCompiler