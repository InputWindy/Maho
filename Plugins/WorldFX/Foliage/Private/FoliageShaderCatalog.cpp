/// @file
/// @brief `Foliage`'s engine ShaderCatalog: the four programs of the meadow mechanism -- the two compute
///        kernels, the blade vertex stage (TWO variants: the `+Ground` seam) and the blade pixel stage.
///
/// | program id | stage | assembly | variants |
/// |---|---|---|---|
/// | `"Foliage.Generate"`     | `Compute`  | `BuildGenerateGlsl()`      | 1 (no defines) |
/// | `"Foliage.Interaction"`  | `Compute`  | `BuildInteractionGlsl()`   | 1 (no defines) |
/// | `"Foliage.BladeVertex"`  | `Vertex`   | `BuildVertexGlsl(GroundColor)` | 2 (`FOLIAGE_GROUND_COLOR`) |
/// | `"Foliage.BladePixel"`   | `Fragment` | `BuildFragmentGlsl()`      | 1 (no defines) |
///
/// ## Why the blade vertex stage is ONE program with TWO variants
///
/// `FoliageShaders.h` already declares the domain once (`KFoliageVertexVariantDomain`: one axis,
/// `GroundColor { Off, On }`, both legal) and resolves it with `ResolveFoliageVertexVariant`. The `On`
/// variant declares ONE MORE sampled texture (`uGroundColor`, binding 5), so the switch changes the
/// descriptor-set shape as well as the code -- which is exactly the kind of difference a `Defines` entry
/// exists to model. Registering ONE program with an `EnumerateVariants` callback (instead of two programs)
/// is what lets a cook bake both from the module's own resolver, and the `Assemble` thunk DECODES the same
/// switch back into `BuildVertexGlsl(bool)`: the enumeration and the assembly cannot name different
/// variants because they read the same axis table.
///
/// ## Why `DEPS` names only header-only interface targets
///
/// This translation unit is compiled INTO `ShaderProgramCompiler` (`TYPE Compiler`) by
/// `maho_register_shader_catalog`, never into `Foliage.dll`: the plugin keeps a PE import table of
/// `MahoCore.dll + CRT + KERNEL32.dll` and no compiler include path. Everything the file needs is
/// header-only -- `Foliage.Interfaces` (`<Foliage/IFoliage.h>`, `FoliageShaders.h`'s generated directories)
/// plus the `Render.Interfaces` / `RHI.Interfaces` / `Math` headers it propagates -- i.e. an `INTERFACE`
/// library and never a `.lib`. `Plugins/WorldFX/Foliage/CMakeLists.txt` states that attribution
/// and exports `Private/` for `FoliageShaders.h`.
///
/// ## What is refused
///
/// The two compute kernels and the pixel stage are FIXED part tables: a non-empty define set is refused
/// rather than dropped, because the content key covers the assembled bytes and an ignored define would file
/// the module under a key that claims a variant it is not. The blade vertex stage refuses anything that is
/// not exactly `FOLIAGE_GROUND_COLOR` with the value `0` or `1`, for the same reason plus one more: the
/// body reads it with `#if`, and "a misspelled switch" must never silently become "the seam is off".
#include <ShaderCompiler/IShaderProgramRegistry.h>

#include <FoliageShaders.h>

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
				  "(Private/FoliageShaders.h), so a non-empty define set is refused instead of being "
				  "silently dropped from the content key";
		}
		return false;
	}

	OutGlsl = BuildSource();
	if (OutGlsl.empty())
	{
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
/// A catalog thunk is handed `FShaderDefineItem`s -- 16-byte IDENTITY tokens, not text -- so the variant is
/// decoded by comparing the tokens `ResolveFoliageVertexVariant` produces, which is what keeps the
/// enumeration and the assembly one declaration.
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

/// @brief The assembly thunk of `Foliage.BladeVertex`: the `(GroundColor)` variant the define set names.
[[nodiscard]] bool AssembleFoliageVertex(std::span<const FShaderDefineItem> Defines, std::string& OutGlsl,
	std::string* OutError)
{
	OutGlsl.clear();
	if (OutError != nullptr)
	{
		OutError->clear();
	}

	const FShaderDefineToken* const GroundColor = FindDefineValue(Defines, "FOLIAGE_GROUND_COLOR");
	bool bGroundColor = false;
	bool bDecoded     = false;
	if (Defines.size() == 1u && GroundColor != nullptr)
	{
		// `"0"` / `"1"` are the only two values `ResolveFoliageVertexVariant` can produce, and the only two
		// the body's `#if FOLIAGE_GROUND_COLOR` accepts. Anything else has no assembly here.
		bGroundColor = (*GroundColor == FShaderDefineToken::FromText("1"));
		bDecoded     = bGroundColor || (*GroundColor == FShaderDefineToken::FromText("0"));
	}
	if (!bDecoded)
	{
		if (OutError != nullptr)
		{
			*OutError = std::string("'Foliage.BladeVertex' implements exactly the one-axis domain '")
				+ std::string(FoliageShaders::KFoliageVertexVariantDomain.Name)
				+ "' -- the define set must be exactly {FOLIAGE_GROUND_COLOR} with the value 0 or 1; the one "
				  "that was passed cannot be assembled into either of the program's two variants";
		}
		return false;
	}

	OutGlsl = FoliageShaders::BuildVertexGlsl(bGroundColor);
	if (OutGlsl.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = "'Foliage.BladeVertex' assembled to zero bytes: the selected blade-vertex desc failed "
				"the assembly contract (see Render/ShaderProgramDesc.h)";
		}
		return false;
	}
	return true;
}

/// @brief The variant enumerator of `Foliage.BladeVertex`: the domain's `2` legal values, each as the
///        `{FOLIAGE_GROUND_COLOR 0|1}` pair `AssembleFoliageVertex` decodes.
void EnumerateFoliageVertexVariants(EShaderPlatformType Platform,
	const std::function<void(std::span<const FShaderDefineItem>)>& OnVariant)
{
	// `GroundColor` is a descriptor-shape switch (the `On` variant declares one more sampler), not a
	// capability: both values are legal on BOTH platforms, so the domain declares no `Classify` function.
	// The parameter exists so a future platform-gated axis can be added without changing this signature.
	(void)Platform;

	(void)EnumerateVariantDomain(FoliageShaders::KFoliageVertexVariantDomain,
		[&OnVariant](std::span<const std::uint32_t> Values, EVariantLegalityType Legality,
			std::string_view Reason)
		{
			(void)Reason;
			if (Legality != EVariantLegalityType::Legal || Values.size() != 1u)
			{
				// A combination the family refuses is NOT baked: the cook would have to assemble a variant
				// that is illegal by design or impossible on the platform.
				return;
			}

			const FoliageShaders::FFoliageVertexVariantResolution Resolution =
				FoliageShaders::ResolveFoliageVertexVariant(Values[0] == 0u
						? FoliageShaders::EFoliageGroundColorType::Off
						: FoliageShaders::EFoliageGroundColorType::On);

			// `ResolveFoliageVertexVariant` always fills its single entry; the loop bound is the resolver's
			// own `DefineCount` rather than a number repeated here.
			std::array<FShaderDefineItem, 1> Items{};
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
/// `Foliage.BladeVertex` is ONE program with TWO define sets: the desc table declares two descs
/// (`FOLIAGE_GROUND_COLOR 0` and `1`) because that is how the renderer assembles a variant, while the
/// catalog keys on program IDENTITY. `Name` therefore reports the plain desc's name and the `static_assert`
/// below pins it.
inline constexpr const char* KFoliageGenerateId    = "Foliage.Generate";
inline constexpr const char* KFoliageInteractionId = "Foliage.Interaction";
inline constexpr const char* KFoliageBladeVertexId = "Foliage.BladeVertex";
inline constexpr const char* KFoliageBladePixelId  = "Foliage.BladePixel";

// The blade vertex domain's size and its axis table must agree with what this file enumerates.
static_assert(FoliageShaders::KFoliageVertexVariantDomain.MaxCandidates == 2u,
	"`Foliage.BladeVertex` is a TWO-value domain (`GroundColor Off / On`)");
static_assert(FoliageShaders::KFoliageVertexAxes.size() == 1u,
	"`EnumerateFoliageVertexVariants` reads `Values[0]` and would read past a domain with no axis");
static_assert(FoliageShaders::KFoliageVertexAxes[0u].ValueCount == 2u,
	"the `GroundColor` axis has exactly two values, so the enumerator reports exactly two define sets");

// The stage of every registered program is the DESC's stage, never inferred from the id text.
static_assert(FoliageShaders::KFoliageGenerateProgramDesc.Stage == EShaderStageType::Compute,
	"`Foliage.Generate` compiles as a compute kernel");
static_assert(FoliageShaders::KFoliageInteractionProgramDesc.Stage == EShaderStageType::Compute,
	"`Foliage.Interaction` compiles as a compute kernel");
static_assert(FoliageShaders::KFoliageVertexNoGroundVariantProgramDesc.Stage == EShaderStageType::Vertex,
	"`Foliage.BladeVertex` compiles as the vertex stage");
static_assert(FoliageShaders::KFoliageVertexGroundVariantProgramDesc.Stage == EShaderStageType::Vertex,
	"both blade-vertex variants compile as the vertex stage (they differ in `Defines`, not in stage)");
static_assert(FoliageShaders::KFoliageFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"`Foliage.BladePixel` compiles as the fragment stage");

// The reported names are the descs' own debug names: pinning them here turns a rename in
// `FoliageShaders.h` into a build failure of THIS file instead of a manifest row that disagrees.
static_assert(FoliageShaders::KFoliageGenerateProgramDesc.Id == std::string_view("Foliage.Generate"),
	"`Foliage.Generate` reports `KFoliageGenerateProgramDesc.Id`");
static_assert(FoliageShaders::KFoliageInteractionProgramDesc.Id
		== std::string_view("Foliage.Interaction"),
	"`Foliage.Interaction` reports `KFoliageInteractionProgramDesc.Id`");
static_assert(FoliageShaders::KFoliageVertexNoGroundVariantProgramDesc.Id
		== std::string_view("Foliage.BladeVertex"),
	"`Foliage.BladeVertex` reports the PLAIN blade-vertex desc's name");
static_assert(FoliageShaders::KFoliageFragmentProgramDesc.Id == std::string_view("Foliage.BladePixel"),
	"`Foliage.BladePixel` reports `KFoliageFragmentProgramDesc.Id`");

// The two blade-vertex descs are ONE program: they must differ in their `Defines` and nothing else, which
// is exactly the "one body, one switch" property the domain exists to make mechanical.
static_assert(FoliageShaders::KFoliageVertexNoGroundVariantProgramDesc.Defines.size() == 1u
		&& FoliageShaders::KFoliageVertexGroundVariantProgramDesc.Defines.size() == 1u,
	"both blade-vertex variants carry exactly ONE define (`FOLIAGE_GROUND_COLOR`)");
static_assert(FoliageShaders::KFoliageVertexNoGroundVariantProgramDesc.Defines[0u].Value == "0"
		&& FoliageShaders::KFoliageVertexGroundVariantProgramDesc.Defines[0u].Value == "1",
	"the plain desc defines the switch as 0 and the seam desc as 1 -- the enumerator produces exactly "
	"these two define sets");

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
	// already a diagnosed startup error; it is discarded only because this function's signature is fixed
	// by the generated dispatcher.
	(void)Registry.RegisterProgram(std::move(Entry));
}

} // namespace

/// @brief Registers every `Foliage` engine program with the build's catalog (see the file comment).
void RegisterFoliageShaderCatalog(IShaderProgramRegistry& Registry)
{
	RegisterFixedStage(Registry, KFoliageGenerateId, FoliageShaders::KFoliageGenerateProgramDesc,
		&FoliageShaders::BuildGenerateGlsl);
	RegisterFixedStage(Registry, KFoliageInteractionId, FoliageShaders::KFoliageInteractionProgramDesc,
		&FoliageShaders::BuildInteractionGlsl);

	// The blade vertex stage: ONE program, TWO define sets, enumerated from the module's own domain.
	FRegisteredShaderProgram BladeVertex;
	BladeVertex.Id       = FProgramId::FromName(KFoliageBladeVertexId);
	BladeVertex.Name     = std::string(FoliageShaders::KFoliageVertexNoGroundVariantProgramDesc.Id);
	BladeVertex.Stage    = FoliageShaders::KFoliageVertexNoGroundVariantProgramDesc.Stage;
	BladeVertex.Assemble = &AssembleFoliageVertex;
	BladeVertex.EnumerateVariants = &EnumerateFoliageVertexVariants;
	(void)Registry.RegisterProgram(std::move(BladeVertex));

	RegisterFixedStage(Registry, KFoliageBladePixelId, FoliageShaders::KFoliageFragmentProgramDesc,
		&FoliageShaders::BuildFragmentGlsl);
}

} // namespace Maho::ShaderCompiler