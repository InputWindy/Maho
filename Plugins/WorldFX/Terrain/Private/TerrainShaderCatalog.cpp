/// @file
/// @brief `Terrain`'s engine ShaderCatalog: the five static stages of the CDLOD terrain mechanism, registered
///        by ID so a caller (or `MahoShaderCook`) can ask for them without ever holding GLSL.
///
/// | program id | stage | assembly |
/// |---|---|---|
/// | `"Terrain.Vertex"`         | `Vertex`   | `BuildVertexGlsl()`         (the CDLOD vertex stage, shared by the PBR and depth pipelines) |
/// | `"Terrain.Fragment"`       | `Fragment` | `BuildFragmentGlsl()`       (eight-layer Height-Lerp + triplanar) |
/// | `"Terrain.ShadowFragment"` | `Fragment` | `BuildShadowFragmentGlsl()` (the same surface, lit through a 4-cascade atlas) |
/// | `"Terrain.RvtFragment"`    | `Fragment` | `BuildRvtFragmentGlsl()`    (ONE virtual-texture sample) |
/// | `"Terrain.Bake"`           | `Compute`  | `BuildBakeGlsl()`           (one physical RVT tile, border included) |
///
/// ## Why these five have NO `EnumerateVariants`
///
/// Every one of them is a FIXED `FShaderProgramDesc` part table: the shadow / RVT variants are separate
/// BODIES (a `#define` inside the default body would change what `P4.4` grades, see `TerrainShaders.h`), and
/// the renderer selects one by calling the matching builder. Registering them as five programs -- instead of
/// one program with a "which body" axis -- is therefore the honest mapping: there is no define set a caller
/// could pass that changes the assembled bytes, so a non-empty define set is REFUSED rather than silently
/// dropped from the content key. `FRegisteredShaderProgram::EnumerateVariants` stays empty, which
/// `CollectProgramVariantDefines` reads as "exactly one variant, the empty define set".
///
/// ## Why `DEPS` names only header-only interface targets
///
/// This translation unit is compiled INTO `ShaderProgramCompiler` (`TYPE Compiler`) by
/// `maho_register_shader_catalog`, never into `Terrain.dll`: the plugin keeps a PE import table of
/// `MahoCore.dll + CRT + KERNEL32.dll` and no compiler include path. Everything the file needs is
/// header-only -- `Terrain.Interfaces` (`<Terrain/ITerrain.h>`, `TerrainShaders.h`'s generated directories)
/// plus the `Render.Interfaces` / `RHI.Interfaces` / `Math` / `VirtualTexture.Interfaces` /
/// `Physics.Interfaces` headers it propagates -- i.e. `INTERFACE` libraries and never a `.lib`.
/// `Plugins/WorldFX/Terrain/CMakeLists.txt` states that attribution and exports `Private/` for
/// `TerrainShaders.h`.
#include <ShaderCompiler/IShaderProgramRegistry.h>

#include <TerrainShaders.h>

#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Maho::ShaderCompiler
{

namespace
{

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
				  "(Private/TerrainShaders.h), so a non-empty define set is refused instead of being "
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The program identities -- ONE literal each, pinned against the descs at BUILD time
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The stable catalog ids. Each is the desc's own `Id` (`"Terrain.Vertex"`, ...), and the
///        `static_assert`s below pin the two spellings together: `FProgramId` is a 128-bit hash of the name,
///        so a divergence would be invisible at run time -- it would just make the program unacquirable.
inline constexpr const char* KTerrainVertexId         = "Terrain.Vertex";
inline constexpr const char* KTerrainFragmentId       = "Terrain.Fragment";
inline constexpr const char* KTerrainShadowFragmentId = "Terrain.ShadowFragment";
inline constexpr const char* KTerrainRvtFragmentId    = "Terrain.RvtFragment";
inline constexpr const char* KTerrainBakeId           = "Terrain.Bake";

static_assert(TerrainShaders::KTerrainVertexProgramDesc.Id == std::string_view(KTerrainVertexId),
	"the registered id must be EXACTLY `KTerrainVertexProgramDesc.Id`, or `AcquireProgram` would look up a "
	"program the desc calls something else");
static_assert(TerrainShaders::KTerrainFragmentProgramDesc.Id == std::string_view(KTerrainFragmentId),
	"the registered id must be EXACTLY `KTerrainFragmentProgramDesc.Id`");
static_assert(TerrainShaders::KTerrainShadowFragmentProgramDesc.Id
		== std::string_view(KTerrainShadowFragmentId),
	"the registered id must be EXACTLY `KTerrainShadowFragmentProgramDesc.Id`");
static_assert(TerrainShaders::KTerrainRvtFragmentProgramDesc.Id == std::string_view(KTerrainRvtFragmentId),
	"the registered id must be EXACTLY `KTerrainRvtFragmentProgramDesc.Id`");
static_assert(TerrainShaders::KTerrainBakeProgramDesc.Id == std::string_view(KTerrainBakeId),
	"the registered id must be EXACTLY `KTerrainBakeProgramDesc.Id`");

// The stage of every registered program is the DESC's stage, never inferred from the id text. The bake
// kernel is the one COMPUTE stage of this plugin; the other four are raster stages.
static_assert(TerrainShaders::KTerrainVertexProgramDesc.Stage == EShaderStageType::Vertex,
	"`Terrain.Vertex` compiles as the vertex stage");
static_assert(TerrainShaders::KTerrainFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"`Terrain.Fragment` compiles as the fragment stage");
static_assert(TerrainShaders::KTerrainShadowFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"`Terrain.ShadowFragment` compiles as the fragment stage");
static_assert(TerrainShaders::KTerrainRvtFragmentProgramDesc.Stage == EShaderStageType::Fragment,
	"`Terrain.RvtFragment` compiles as the fragment stage");
static_assert(TerrainShaders::KTerrainBakeProgramDesc.Stage == EShaderStageType::Compute,
	"`Terrain.Bake` compiles as a compute kernel");

// Every terrain stage declares the frame block from the shared snippet and NOTHING conditional: five descs
// with an empty `Defines` list is what makes "a non-empty define set is refused" the correct answer.
static_assert(TerrainShaders::KTerrainVertexProgramDesc.Defines.empty()
		&& TerrainShaders::KTerrainFragmentProgramDesc.Defines.empty()
		&& TerrainShaders::KTerrainShadowFragmentProgramDesc.Defines.empty()
		&& TerrainShaders::KTerrainRvtFragmentProgramDesc.Defines.empty()
		&& TerrainShaders::KTerrainBakeProgramDesc.Defines.empty(),
	"no terrain stage is define-driven: its variants are separate BODIES selected by the caller, so the "
	"catalog refuses a non-empty define set rather than filing a key that claims a variant it is not");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The registration helper
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Registers ONE stage, reading its `Name` / `Stage` from the desc it belongs to.
void RegisterStage(IShaderProgramRegistry& Registry, const char* IdName,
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

/// @brief Registers every `Terrain` engine program with the build's catalog (see the file comment).
void RegisterTerrainShaderCatalog(IShaderProgramRegistry& Registry)
{
	RegisterStage(Registry, KTerrainVertexId, TerrainShaders::KTerrainVertexProgramDesc,
		&TerrainShaders::BuildVertexGlsl);
	RegisterStage(Registry, KTerrainFragmentId, TerrainShaders::KTerrainFragmentProgramDesc,
		&TerrainShaders::BuildFragmentGlsl);
	RegisterStage(Registry, KTerrainShadowFragmentId, TerrainShaders::KTerrainShadowFragmentProgramDesc,
		&TerrainShaders::BuildShadowFragmentGlsl);
	RegisterStage(Registry, KTerrainRvtFragmentId, TerrainShaders::KTerrainRvtFragmentProgramDesc,
		&TerrainShaders::BuildRvtFragmentGlsl);
	RegisterStage(Registry, KTerrainBakeId, TerrainShaders::KTerrainBakeProgramDesc,
		&TerrainShaders::BuildBakeGlsl);
}

} // namespace Maho::ShaderCompiler