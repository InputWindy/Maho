/// @file
/// @brief `MaterialCompiler`'s engine ShaderCatalog: the two FALLBACK stages of the material system,
///        registered by ID so a shipped `Material.dll` can acquire their SPIR-V without owning a byte of
///        GLSL text.
///
/// | program id | stage | assembly |
/// |---|---|---|
/// | `"Material.Fallback.Vertex"`   | `Vertex`   | `BuildFallbackVertexGlsl()`   |
/// | `"Material.Fallback.Fragment"` | `Fragment` | `BuildFallbackFragmentGlsl()` |
///
/// ## Why this file is the LAST piece of the M3 split
///
/// Before M3 the two checkerboard stages were embedded in `Material.dll` (as `.glsl` -> `.glsl.h`) and
/// compiled through `IShaderProgramLibrary::AcquireGlslStage`, i.e. the SHIPPED Runtime module carried a
/// complete GLSL stage plus a compile request. After M3 the Runtime only names them:
///
/// ```cpp
///   ShaderLib->AcquireProgramForDevice(FProgramId::FromLiteral("Material.Fallback.Vertex"),
///                                      EShaderStageType::Vertex, {}, FallbackVertexSpirv, &Key, &Diag);
/// ```
///
/// so a DEV build answers from this catalog (assemble -> ShaderDDC -> `shaderc`) and a SHIPPED build
/// answers from the baked `ShaderLibrary.bin` with no compiler present -- and `Material.dll` is a few
/// hundred KiB smaller, with zero `#version` text in its image.
///
/// ## Where it is compiled, and why that is legal
///
/// It lives next to the desc it registers (`Plugins/Rendering/MaterialCompiler/Private/`) but it is compiled INTO
/// `ShaderProgramCompiler` by `maho_register_shader_catalog(...)` (`Plugins/Rendering/MaterialCompiler/CMakeLists.txt`),
/// never into `MaterialCompiler.dll` itself. A catalog is a BUILD-time artefact: it holds one
/// `std::function` per program, and it must be visible to the aggregator that owns `shaderc`. Compiler ->
/// Compiler is the legal direction of the inversion (`maho_finalize_module_manifest()` forbids only
/// Runtime -> Compiler), and `MaterialCompiler.Interfaces` -- the target that carries the generated
/// `Shaders/*.glsl.h` include path -- is an INTERFACE library, so nothing links a DLL here.
///
/// ## Why a non-empty define set is REFUSED rather than ignored
///
/// Both stages assemble from a FIXED part table (there is nothing conditional in them), and a program key
/// is derived from the assembled bytes. Accepting `#define`s the stage never reads would file the module
/// under a key that claims a variant it is not -- so the thunk refuses, exactly like `Render.GpuSkinCompute`
/// and the two `VoxelSDF` kernels do.
#include <ShaderCompiler/IShaderProgramRegistry.h>

#include <MaterialFallbackShaders.h>

#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Maho::ShaderCompiler
{

namespace
{

/// @brief The assembly thunk of ONE fallback stage: fixed part table, so defines are REFUSED.
/// @param IdName      the catalog name of the program (for the diagnostic -- both thunks are one function).
/// @param BuildSource the production assembler of that stage (`AssembleShaderProgram` over its desc).
[[nodiscard]] bool AssembleFallbackStage(std::string_view IdName, std::string (*BuildSource)(),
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
				  "(Plugins/MaterialCompiler/Private/MaterialFallbackShaders.h), so a non-empty define set "
				  "is refused instead of being silently dropped from the content key";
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

/// @brief The two program ids, each as ONE literal (see the `static_assert`s below).
inline constexpr const char* KMaterialFallbackVertexId   = "Material.Fallback.Vertex";
inline constexpr const char* KMaterialFallbackFragmentId = "Material.Fallback.Fragment";

// The catalog id and the desc's name are one program. `FProgramId` is a 128-bit hash of the name, so a
// divergence is invisible at run time -- it just makes the program unacquirable, and a shipped material
// would silently never find its checkerboard proxy. Pinning the two spellings together at BUILD time is
// what keeps a rename honest.
static_assert(Maho::MaterialFallbackShaders::KFallbackVertexProgramDesc.Id
		== std::string_view(KMaterialFallbackVertexId),
	"the registered id must be EXACTLY 'KFallbackVertexProgramDesc.Id', or `AcquireProgram` would look up "
	"a program the desc calls something else");
static_assert(Maho::MaterialFallbackShaders::KFallbackFragmentProgramDesc.Id
		== std::string_view(KMaterialFallbackFragmentId),
	"the registered id must be EXACTLY 'KFallbackFragmentProgramDesc.Id', or `AcquireProgram` would look "
	"up a program the desc calls something else");

/// @brief Registers ONE fallback stage, reading its `Name` / `Stage` from the desc it belongs to.
void RegisterFallbackStage(IShaderProgramRegistry& Registry, const char* IdName,
	const FShaderProgramDesc& Desc, std::string (*BuildSource)())
{
	FRegisteredShaderProgram Entry;
	Entry.Id    = FProgramId::FromName(IdName);
	Entry.Name  = std::string(Desc.Id);
	Entry.Stage = Desc.Stage;
	Entry.Assemble = [IdName, BuildSource](std::span<const FShaderDefineItem> Defines,
		std::string& OutGlsl, std::string* OutError) -> bool
	{
		return AssembleFallbackStage(IdName, BuildSource, Defines, OutGlsl, OutError);
	};

	// The registry logs (and refuses) an invalid / duplicate / thunk-less entry, so a `false` here is
	// already a diagnosed startup error. It is discarded only because this function has no error channel:
	// its signature is fixed by the generated dispatcher.
	(void)Registry.RegisterProgram(std::move(Entry));
}

} // namespace

/// @brief Registers the material fallback stages with the build's catalog (see the file comment).
void RegisterMaterialCompilerShaderCatalog(IShaderProgramRegistry& Registry)
{
	RegisterFallbackStage(Registry, KMaterialFallbackVertexId,
		Maho::MaterialFallbackShaders::KFallbackVertexProgramDesc,
		&Maho::MaterialFallbackShaders::BuildFallbackVertexGlsl);
	RegisterFallbackStage(Registry, KMaterialFallbackFragmentId,
		Maho::MaterialFallbackShaders::KFallbackFragmentProgramDesc,
		&Maho::MaterialFallbackShaders::BuildFallbackFragmentGlsl);
}

} // namespace Maho::ShaderCompiler