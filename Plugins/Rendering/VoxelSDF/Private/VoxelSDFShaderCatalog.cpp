/// @file
/// @brief `VoxelSDF`'s engine ShaderCatalog: the two L1 compute kernels of the clipmap loop, registered by
///        ID so a caller can ask for them without ever holding GLSL.
///
/// | program id | stage | assembly |
/// |---|---|---|
/// | `"VoxelSDF.CullObjectsToClipmap"` | `Compute` | `BuildSdfCullKernelSource()` |
/// | `"VoxelSDF.CompositeObjects"`      | `Compute` | `BuildSdfCompositeKernelSource()` |
///
/// Both are the ONE assembler over the ONE desc (`KSdfCullProgramDesc` / `KSdfCompositeProgramDesc` in
/// `Private/VoxelSDFShaders.h`): the `#version` preamble plus the embedded `.glsl` with its three / four
/// generated block declarations at their part positions. Before this file existed the module handed those
/// bytes to `IRenderService::CompileGlslStageToSpirv`; the id-only path is the same bytes, keyed by the
/// same content hash, and now also cached in `/Saved/ShaderDDC`.
///
/// ## Why this file can reach a PRIVATE header
///
/// `VoxelSDFShaders.h` is `Private/` on purpose: the two kernels own descriptor bindings (three SSBOs, one
/// `image3D`, two push ranges), and exposing them through `Public/` would invite a second consumer to bind
/// the same slots with a different layout -- the "three copies of the ABI" failure the module's header
/// documents. This catalog therefore compiles with `Plugins/Rendering/VoxelSDF/Private` on its include path, which
/// `Plugins/Rendering/VoxelSDF/CMakeLists.txt` declares through `maho_register_shader_catalog(... INCLUDE_DIRS
/// Private)`. The alternative -- a `../../VoxelSDF/Private/...` relative include -- would work today and
/// break the first time either directory moved, and it would hide the dependency from the build system.
///
/// The generated headers those kernels splice (`SdfCullPush.generated.h` and friends,
/// `Shaders/KSdfCullObjectsGlsl.glsl.h`) arrive through `VoxelSDF.Interfaces`, which both generators
/// export their build-side directories through; `Render/ShaderProgramDesc.h` arrives through
/// `Render.Interfaces` -- both are the `DEPS` of the declaration in the plugin's `CMakeLists.txt`, both are
/// header-only, and neither is a `.lib`.
#include <ShaderCompiler/IShaderProgramRegistry.h>

#include <VoxelSDFShaders.h>

#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Maho::ShaderCompiler
{

namespace
{

/// @brief The assembly thunk of ONE VoxelSDF kernel: fixed part table, so defines are REFUSED.
///
/// Refusing rather than ignoring is the same decision as `Render.GpuSkinCompute`'s: the content key is
/// derived from the assembled bytes, so accepting a define set that the kernel does not read would file
/// the module under a key that claims a variant it is not.
/// @param IdName       the catalog name of the program (for the diagnostic -- the thunks are one function).
/// @param BuildSource  the production assembler of that kernel.
[[nodiscard]] bool AssembleSdfKernel(std::string_view IdName,
	std::string (*BuildSource)(), std::span<const FShaderDefineItem> Defines, std::string& OutGlsl,
	std::string* OutError)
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
				  "(Private/VoxelSDFShaders.h), so a non-empty define set is refused instead of being "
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

/// @brief The two program ids, each as ONE literal (see the `static_assert`s below).
inline constexpr const char* KVoxelSdfCullId      = "VoxelSDF.CullObjectsToClipmap";
inline constexpr const char* KVoxelSdfCompositeId = "VoxelSDF.CompositeObjects";

// The catalog id and the desc name are one program. `FProgramId` is a 128-bit hash of the name, so a
// divergence is invisible at run time -- it just makes the program unacquirable. Pinning the two spellings
// together at BUILD time is what keeps a rename honest.
static_assert(Maho::VoxelSdfDetail::KSdfCullProgramDesc.Id == std::string_view(KVoxelSdfCullId),
	"the registered id must be EXACTLY 'VoxelSdfDetail::KSdfCullProgramDesc.Id', or `AcquireProgram` "
	"would look up a program the desc calls something else");
static_assert(Maho::VoxelSdfDetail::KSdfCompositeProgramDesc.Id == std::string_view(KVoxelSdfCompositeId),
	"the registered id must be EXACTLY 'VoxelSdfDetail::KSdfCompositeProgramDesc.Id', or "
	"`AcquireProgram` would look up a program the desc calls something else");

/// @brief Registers ONE kernel, reading its `Name` / `Stage` from the desc it belongs to.
void RegisterSdfKernel(IShaderProgramRegistry& Registry, const char* IdName,
	const FShaderProgramDesc& Desc, std::string (*BuildSource)())
{
	FRegisteredShaderProgram Entry;
	Entry.Id   = FProgramId::FromName(IdName);
	Entry.Name = std::string(Desc.Id);
	Entry.Stage = Desc.Stage;
	Entry.Assemble = [IdName, BuildSource](std::span<const FShaderDefineItem> Defines,
		std::string& OutGlsl, std::string* OutError) -> bool
	{
		return AssembleSdfKernel(IdName, BuildSource, Defines, OutGlsl, OutError);
	};

	(void)Registry.RegisterProgram(std::move(Entry));
}

} // namespace

/// @brief Registers every `VoxelSDF` engine program with the build's catalog (see the file comment).
void RegisterVoxelSDFShaderCatalog(IShaderProgramRegistry& Registry)
{
	RegisterSdfKernel(Registry, KVoxelSdfCullId, Maho::VoxelSdfDetail::KSdfCullProgramDesc,
		&Maho::VoxelSdfDetail::BuildSdfCullKernelSource);
	RegisterSdfKernel(Registry, KVoxelSdfCompositeId, Maho::VoxelSdfDetail::KSdfCompositeProgramDesc,
		&Maho::VoxelSdfDetail::BuildSdfCompositeKernelSource);
}

} // namespace Maho::ShaderCompiler