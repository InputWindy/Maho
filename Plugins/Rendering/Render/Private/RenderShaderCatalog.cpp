/// @file
/// @brief `Render`'s engine ShaderCatalog: the ONE program this milestone registers by ID, so that
///        `IShaderProgramLibrary::AcquireProgram("Render.GpuSkinCompute", Compute, {}, ...)` stops being
///        an honest refusal and becomes a real `ShaderCatalog -> assembled GLSL -> ShaderDDC -> SPIR-V`
///        compile.
///
/// ## Where this file is COMPILED, and why it is not in `Render`'s source list
///
/// It lives next to the program it describes (`Private/RenderShaderCatalog.cpp`) but it is compiled into
/// `ShaderProgramCompiler`, the `TYPE Compiler` module that owns `shaderc`. `Render` itself never sees
/// `IShaderProgramRegistry`, never gains a compiler include path and never imports the compiler DLL: the
/// dependency stays Runtime -> (nothing) with the compiler reaching DOWN into this catalog at build time.
/// `Plugins/Rendering/Render/CMakeLists.txt` states the attribution with one `maho_register_shader_catalog(...)`
/// call, and `cmake/MahoShaderCatalog.cmake` does the rest.
///
/// ## What is registered, and what the thunk does
///
/// | field | value |
/// |---|---|
/// | `Id` | `"Render.GpuSkinCompute"` -- what a caller passes to `AcquireProgram` |
/// | `Name` | `KGpuSkinComputeProgramDesc.Id` -- the SAME text, taken from the desc instead of re-spelled |
/// | `Stage` | `KGpuSkinComputeProgramDesc.Stage` (`Compute`) -- a field of the desc, never inferred |
/// | `Assemble` | `AssembleShaderProgram(KGpuSkinComputeProgramDesc)` -- the ONE assembler |
///
/// `Name` / `Stage` are READ FROM THE DESC rather than written out a second time: the desc is the single
/// source of truth for the program's identity, and a hand-copied `"Compute"` here would be a second place
/// a rename or a stage change could miss. `entry.Id` is the one value the desc cannot supply today (its
/// `Id` is a `std::string_view` name, and the registry keys on the 16-byte `FProgramId` token), so it is
/// built from the SAME literal -- and the `static_assert` below pins the two spellings together at BUILD
/// time, which is what turns "somebody renamed one of them" into a compile error instead of a program
/// nobody can acquire.
///
/// ## Why a non-empty define set is REFUSED rather than ignored
///
/// `Render.GpuSkinCompute` has no define-driven variants: its bytes are `MakeMarkedProgramParts(...)`
/// spliced with the generated push-constant declaration, with nothing conditional in between. A caller
/// that passed `#define`s would otherwise get a module that silently ignored them -- and, because the
/// content key covers the assembled bytes, it would also get a CACHE ENTRY under a key that claims a
/// variant the module is not. Refusing here is the only answer that cannot lie; when M2 gives the kernel
/// real variants, this thunk becomes a real emitter and the id-space is unchanged.
#include <ShaderCompiler/IShaderProgramRegistry.h>

#include <Render/GpuSkinning.h>

#include <span>
#include <string>
#include <utility>

namespace Maho::ShaderCompiler
{

namespace
{

/// @brief The assembly thunk of `Render.GpuSkinCompute`.
///
/// The `static_assert` below is the build-time proof that the id this catalog registers and the id the
/// desc declares are the SAME text: `FProgramId` is a hash, so nothing at run time can compare them, and
/// a silent divergence would present as "the program exists but `AcquireProgram` says it does not".
[[nodiscard]] bool AssembleRenderGpuSkinCompute(std::span<const FShaderDefineItem> Defines,
	std::string& OutGlsl, std::string* OutError)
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
			*OutError = "'Render.GpuSkinCompute' has no define-driven variants: its assembly is a fixed "
				"part table (Render/GpuSkinning.h: KGpuSkinComputeProgramDesc), so a non-empty define set "
				"is refused instead of being silently dropped from the content key";
		}
		return false;
	}

	OutGlsl = BuildGpuSkinComputeSource();
	if (OutGlsl.empty())
	{
		// `AssembleShaderProgram` only returns empty when the desc failed its contract check, which is a
		// `MAHO_CHECKF` (fatal in a checked build). Staying total here keeps a shipping build honest: the
		// caller gets a diagnostic instead of a zero-byte stage that reaches glslang.
		if (OutError != nullptr)
		{
			*OutError = "'Render.GpuSkinCompute' assembled to zero bytes: the program description failed "
				"its assembly contract (see Render/ShaderProgramDesc.h)";
		}
		return false;
	}
	return true;
}

/// @brief The id this catalog registers, as ONE literal.
inline constexpr const char* KRenderGpuSkinComputeId = "Render.GpuSkinCompute";

// The catalog's id and the desc's name are one program: pin them together at BUILD time.
static_assert(KGpuSkinComputeProgramDesc.Id == std::string_view(KRenderGpuSkinComputeId),
	"the id 'RenderShaderCatalog.cpp' registers must be EXACTLY the name "
	"'KGpuSkinComputeProgramDesc.Id' declares, or `AcquireProgram` would look up a program that the "
	"desc (and therefore the ShaderDDC key and every log line) calls something else");

} // namespace

/// @brief Registers every `Render` engine program with the build's catalog (see the file comment).
void RegisterRenderShaderCatalog(IShaderProgramRegistry& Registry)
{
	FRegisteredShaderProgram Entry;
	Entry.Id   = FProgramId::FromLiteral(KRenderGpuSkinComputeId);
	Entry.Name = std::string(KGpuSkinComputeProgramDesc.Id);
	Entry.Stage = KGpuSkinComputeProgramDesc.Stage;
	Entry.Assemble = &AssembleRenderGpuSkinCompute;

	// The registry logs (and refuses) an invalid / duplicate / thunk-less entry, so a `false` here is
	// already a diagnosed startup error. It is discarded only because THIS function has no error channel:
	// its signature is fixed by the generated dispatcher.
	(void)Registry.RegisterProgram(std::move(Entry));
}

} // namespace Maho::ShaderCompiler