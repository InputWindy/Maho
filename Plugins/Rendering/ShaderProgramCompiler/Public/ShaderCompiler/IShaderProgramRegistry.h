/// @file
/// @brief `IShaderProgramRegistry` -- the DECLARATIVE program catalog the `ShaderProgramCompiler`
///        (`TYPE Compiler`) owns, plus the one symbol the build generates to fill it.
///
/// ## Why a registry, and why it lives on the Compiler side
///
/// `IShaderProgramLibrary::AcquireProgram(Id, Stage, Defines, Platform, ...)` is the M1 terminal call
/// site: a Runtime system names the program it wants and never hands over GLSL. For that call to be
/// answerable, SOMETHING has to know, for each `FProgramId`, how to turn `(Defines)` into the complete
/// GLSL stage that program is. That "something" is this registry:
///
/// ```text
///   AcquireProgram("Render.GpuSkinCompute", Compute, {}, platform)
///        │
///        ├─ library hit?      -> the baked MHSL blob (a shipped build; no compiler involved)
///        └─ fallback (dev)    -> ShaderProgramCompiler::ResolveAndCompileById
///                                   └─ Registry.Find(Id, Stage)
///                                        └─ Entry.Assemble(Defines, &Glsl)   <- one std::function
///                                             └─ CompileGlsl(Glsl)          <- ShaderDDC + shaderc
/// ```
///
/// A program's `Assemble` is the thunk over its `FShaderProgramDesc`
/// (`Plugins/Rendering/Render/Public/Render/ShaderProgramDesc.h`): `AssembleShaderProgram(Desc)` for a static
/// program, a define-driven emitter for a varianted one. The registry stores the THUNK rather than the
/// desc so that both shapes are one type, and so `MahoShaderCook` (M4) can enumerate every program in
/// the build without knowing a single plugin's types.
///
/// ## HARD RULE: a `TYPE Runtime` target may NEVER include this header
///
/// Same rule as `IShaderProgramCompiler.h`, and enforced by the same configure-time gate: the registry is
/// a build-time catalog, and a Runtime module that could see it could also link the compiler. Runtime code
/// reaches a program through `IShaderProgramLibrary`, always.
///
/// ## Who fills it, and when
///
/// `maho_register_shader_catalog(OWNER <Name> ...)` (`cmake/MahoShaderCatalog.cmake`) records each
/// plugin's catalog declaration at configure time; `maho_finalize_shader_catalogs()` then generates
/// `Generated/ShaderCatalog/RegisterEngineShaderCatalogs.generated.cpp`, which calls every
/// `Register<OWNER>ShaderCatalog(IShaderProgramRegistry&)` in OWNER order, and links it into
/// `ShaderProgramCompiler`. That module calls it from `Startup()`, once, before any compile can happen --
/// which is what makes registration a "configure writes it, startup runs it" fact rather than a
/// registration race.
#pragma once

#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace Maho
{

/// @brief ONE registered program: its identity, its human name and the thunk that assembles it.
struct FRegisteredShaderProgram
{
	/// @brief The stable program id a caller passes to `AcquireProgram` (`"Render.GpuSkinCompute"`).
	FProgramId Id{};

	/// @brief The diagnostic / cook name of the program (the `FShaderProgramDesc::Id` it was declared
	///        with). It is what a log line and a `MahoShaderCook` manifest print, and what the compiler
	///        receives as `DebugName`, so a shaderc error can be traced back to one program.
	std::string Name;

	/// @brief The stage these bytes compile as. A field and never an inference from `Id`: a rename must
	///        not be able to change the stage.
	EShaderStageType Stage = EShaderStageType::Compute;

	/// @brief The assembly thunk: `(Defines) -> complete GLSL stage`, or `false` + the reason.
	///
	/// `OutError` may be `nullptr` (a caller that only needs the verdict); a non-empty `OutGlsl` with a
	/// `true` return is the only success shape the compiler accepts.
	std::function<bool(std::span<const FShaderDefineItem> Defines, std::string& OutGlsl,
		std::string* OutError)> Assemble;

	/// @brief OPTIONAL variant enumerator: the define sets this program really implements on `Platform`,
	///        reported through `OnVariant` as the exact `(Name, Value)` pairs the program was designed for.
	///
	/// EMPTY means "this program has no define-driven variants": exactly ONE variant, the empty define set,
	/// which is what every static program (`Render.GpuSkinCompute`, all five `Terrain.*` stages, ...)
	/// registers and how they stay zero-maintenance. A program that DOES vary (`Water.Fragment`'s
	/// `(ShoreSdf, SkyCube)`, `Foliage.BladeVertex`'s `GroundColor`) fills this in from its OWN variant
	/// resolver, so the cook and the acceptance suite enumerate the domain the desc was built from instead
	/// of a second, hand-maintained list that could drift.
	///
	/// Contract:
	///   - every emitted set must be one the program's `Assemble` accepts, and assembling it must produce
	///     the stage the program declares -- a cook writes these sets into a `MHSL` catalog, so a set that
	///     cannot be assembled is an unbuildable library;
	///   - the sets are emitted in the program's OWN order (for the engine's variant framework that is the
	///     domain's strict mixed-radix order), but a consumer must not depend on it: `MahoShaderCook`
	///     sorts by `(Id, Stage, Defines)` and `FShaderLibraryWriter` sorts again, because the byte-for-byte
	///     determinism of two cooks is the hard requirement;
	///   - emitting NOTHING means "no legal variant on this platform" (`IllegalOnPlatform`); the cook then
	///     SKIPS the program for that platform instead of baking a combination the family refuses;
	///   - it must be safe to call for any thread once `Startup()` has finished, and it must not touch the
	///     registry (a callback that registered a program would invalidate the iteration it runs inside).
	std::function<void(EShaderPlatformType Platform,
		const std::function<void(std::span<const FShaderDefineItem>)>& OnVariant)> EnumerateVariants;
};

/// @brief The define sets ONE program contributes to a catalog on `Platform` (see
///        `FRegisteredShaderProgram::EnumerateVariants`).
///
/// The two shapes a consumer has to get right, distilled into ONE function so `MahoShaderCook` and the
/// acceptance suite cannot disagree about them:
///   - an entry with NO enumerator yields exactly one EMPTY set (`{{}}`), i.e. "one variant, no defines";
///   - an entry that emits nothing yields NO set at all, i.e. "not applicable on this platform" -- the
///     caller skips the program rather than baking an empty define set the assembler would refuse.
[[nodiscard]] inline std::vector<std::vector<FShaderDefineItem>> CollectProgramVariantDefines(
	const FRegisteredShaderProgram& Program, EShaderPlatformType Platform)
{
	std::vector<std::vector<FShaderDefineItem>> Sets;
	if (!Program.EnumerateVariants)
	{
		Sets.emplace_back();
		return Sets;
	}
	Program.EnumerateVariants(Platform,
		[&Sets](std::span<const FShaderDefineItem> Defines)
		{
			Sets.emplace_back(Defines.begin(), Defines.end());
		});
	return Sets;
}

/// @brief The program catalog: register, look up by `(Id, Stage)`, enumerate.
///
/// ### Thread contract
///
/// `RegisterProgram` is expected to run to completion during module `Startup()` (the generated
/// `RegisterAllEngineShaderCatalogs`), i.e. BEFORE the first `Find`. Implementations must nevertheless be
/// safe for concurrent `Find` / `GetRegisteredCount` / `ForEachProgram` from any number of threads, and
/// must keep a `Find` result valid for the lifetime of the registry (registering a NEW program may not
/// invalidate a pointer a compilation in flight is holding).
class IShaderProgramRegistry
{
public:
	virtual ~IShaderProgramRegistry() = default;

	/// @brief Adds one program. `false` (with a log line) for an invalid id, an empty thunk, or a
	///        duplicate `(Id, Stage)` -- a second catalog claiming one program is a defect, not an
	///        override, because two thunks for one key would let the ShaderDDC answer from the wrong one.
	[[nodiscard]] virtual bool RegisterProgram(FRegisteredShaderProgram Entry) = 0;

	/// @brief The program registered for `(Id, Stage)`, or `nullptr`. The pointer stays valid for the
	///        lifetime of the registry.
	[[nodiscard]] virtual const FRegisteredShaderProgram* Find(const FProgramId& Id,
		EShaderStageType Stage) const = 0;

	/// @brief How many programs are registered (what `MahoShaderCook` prints and the Sandbox asserts).
	[[nodiscard]] virtual std::size_t GetRegisteredCount() const = 0;

	/// @brief Visits every registered program, in registration order (which is OWNER order, because the
	///        generated aggregation calls the catalogs alphabetically).
	virtual void ForEachProgram(const std::function<void(const FRegisteredShaderProgram&)>& Fn) const = 0;
};

namespace ShaderCompiler
{

/// @brief Registers every ENGINE catalog of this build into `Registry`.
///
/// DEFINED BY THE BUILD, not by hand: `cmake/MahoShaderCatalog.cmake` generates
/// `${CMAKE_BINARY_DIR}/Generated/ShaderCatalog/RegisterEngineShaderCatalogs.generated.cpp` and links it
/// into `ShaderProgramCompiler`. Its body is one call per `LAYER Engine` catalog, in OWNER order:
///
/// ```cpp
/// void RegisterAllEngineShaderCatalogs(IShaderProgramRegistry& Registry)
/// {
///     RegisterRenderShaderCatalog(Registry);
///     RegisterVoxelSDFShaderCatalog(Registry);
/// }
/// ```
///
/// A build with no catalog declared still gets the symbol (an empty body), so this declaration never
/// becomes an unresolved external: "no programs are registered" is a supported, count-zero state.
void RegisterAllEngineShaderCatalogs(IShaderProgramRegistry& Registry);

} // namespace ShaderCompiler

} // namespace Maho