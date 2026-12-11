/// @file
/// @brief W3-R3-R1: THE SHADER COMPILE SELF-PROOF for `GPUDriven.DeferredDecals`.
///
/// WHY THIS TEST EXISTS. Round 3 shipped a decal fragment stage that opened a `{` block containing the
/// `uDecalLights` loop WITHOUT the `#ifdef GD_DECAL_LOCAL_LIGHTS` that declares the buffer, and closed the
/// block with a bare `#endif`. `glslang` reported an unmatched `#endif`, so ALL FOUR variants of the stage
/// failed to compile, `EnsureDecalPipeline` returned `false` for every colour format, and the frame logged
/// `the decal pass could not build a pipeline ... the 1704 decal(s) are skipped this frame` for 25 frames
/// while drawing not one pixel. The unit suite passed, because every decal test it contained graded the CPU
/// twin of the projection arithmetic and NOT ONE of them ever handed the real GLSL to a real compiler.
///
/// This test closes that hole at the only level that can: it assembles the sources with the SAME two
/// builders the draw pass calls (`Detail::BuildDecalVertexSource` / `Detail::BuildDecalFragmentSource`) and
/// compiles them through the SAME `IShaderProgramLibrary::AcquireGlslStage` entry point `GPUDriven.dll`
/// uses at run time, asserting `true` AND a non-empty module for the vertex stage and for all EIGHT
/// fragment variants (`csm x localLights x modulate`). A GLSL syntax error therefore fails the Sandbox
/// instead of surviving into a capture.
///
/// ROUND 4 added the THIRD switch: `GD_DECAL_MODULATE` selects UE's `BLEND_Modulate` colour write
/// (`mix(vec3(1), Albedo.rgb, Opacity)`) and is drawn with `ERHIBlendModeType::Modulate`
/// (`DstColor / Zero`). It is compiled here for every `(csm, lights)` pair, exactly like the other two
/// bits, so the puddle recipe can never become the one variant nobody compiled.
///
/// It also grades the two statements that must hold for the SAME defect class:
///   * the four variants are DISTINCT sources (a `#define` that never reaches the compiler is invisible
///     otherwise), and only the `GD_DECAL_LOCAL_LIGHTS` sources declare `uDecalLights` -- i.e. the
///     declaration and the use really are inside one guarded region;
///   * every source carries exactly one `#version` and it is the first line (the round-2 defect: two
///     `#version` lines, `"'#version' : must occur first in shader"`, zero draws).
#pragma once

#include <GPUDriven/IGPUDriven.h>

// The PRIVATE header of `GPUDriven.dll`, included on purpose: the exact bytes the draw pass compiles are
// what this test has to compile, and a copy of the literals would grade the copy. It is header-only
// (`constexpr std::string_view` + `std::string` assembly), so nothing is linked and no plugin symbol is
// imported -- the same boundary the rest of this suite keeps.
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"

#include <Core/MahoCore.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
// M1: the anonymous shader-program library. `AcquireGlslStage` derives the platform from the headless
// device this probe creates and hands back the module -- the only shader-compilation surface a Runtime
// consumer names. `Render.Interfaces` re-exports `ShaderProgram.Interfaces`, so this is an include path the
// Sandbox already owns: `ShaderProgram.dll` is installed anonymously, never linked.
#include <Shader/IShaderProgramLibrary.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxRound3R1
{

using Maho::EShaderStageType;

/// @brief How many times `Needle` occurs in `Haystack` (a plain count, no regex).
[[nodiscard]] inline std::uint32_t CountOccurrences(std::string_view Haystack, std::string_view Needle)
{
	std::uint32_t Count = 0u;
	std::size_t   At    = 0u;
	while (true)
	{
		At = Haystack.find(Needle, At);
		if (At == std::string_view::npos)
		{
			return Count;
		}
		++Count;
		At += Needle.size();
	}
}

/// @brief The FIRST non-empty line of a source (the `#version` line, if the source is well formed).
[[nodiscard]] inline std::string_view FirstNonEmptyLine(const std::string& Source)
{
	std::size_t Begin = 0u;
	while (Begin < Source.size())
	{
		std::size_t End = Source.find('\n', Begin);
		if (End == std::string::npos)
		{
			End = Source.size();
		}
		std::string_view Line(Source.data() + Begin, End - Begin);
		while (!Line.empty() && (Line.back() == '\r' || Line.back() == ' ' || Line.back() == '\t'))
		{
			Line.remove_suffix(1u);
		}
		if (!Line.empty())
		{
			return Line;
		}
		Begin = End + 1u;
	}
	return std::string_view();
}

/// @brief `true` when EVERY occurrence of `Needle` sits inside an active `#ifdef GD_DECAL_LOCAL_LIGHTS`
///        region of `Source`.
///
/// THIS is the structural statement the round-3 defect violated, and it cannot be tested by "does the text
/// mention the buffer": the text ALWAYS mentions it -- whether it survives to `glslang` is the
/// preprocessor's answer. What the source must guarantee is that the DECLARATION (`binding = 13`) and the
/// USE (`uDecalLights[Index]`) live inside ONE guarded region, so the variants that do not define the macro
/// compile the buffer out instead of referencing an undeclared identifier (and the variants that do define
/// it cannot reference a descriptor the CPU did not size). The compiler below then grades that the answer
/// really is "compiles either way".
[[nodiscard]] inline bool EveryOccurrenceGuarded(std::string_view Source, std::string_view Needle)
{
	int         Depth      = 0;
	int         GuardDepth = -1; // the preprocessor depth at which `GD_DECAL_LOCAL_LIGHTS` was opened
	std::size_t LineStart  = 0u;
	while (LineStart <= Source.size())
	{
		std::size_t LineEnd = Source.find('\n', LineStart);
		if (LineEnd == std::string_view::npos)
		{
			LineEnd = Source.size();
		}
		const std::string_view Line = Source.substr(LineStart, LineEnd - LineStart);
		// A `//` line is prose, not code: the doc comments above the guard legitimately discuss the
		// buffer by name, and only the TOKENS the compiler sees can violate the invariant.
		std::size_t FirstToken = 0u;
		while (FirstToken < Line.size() && (Line[FirstToken] == ' ' || Line[FirstToken] == '\t'))
		{
			++FirstToken;
		}
		const bool bComment = (FirstToken + 1u < Line.size() && Line[FirstToken] == '/'
			&& Line[FirstToken + 1u] == '/');
		if (Line.starts_with("#ifdef") || Line.starts_with("#if "))
		{
			++Depth;
			if (Line.find("GD_DECAL_LOCAL_LIGHTS") != std::string_view::npos)
			{
				GuardDepth = Depth;
			}
		}
		else if (Line.starts_with("#endif"))
		{
			if (GuardDepth == Depth)
			{
				GuardDepth = -1;
			}
			--Depth;
		}
		else if (!bComment && GuardDepth < 0 && Line.find(Needle) != std::string_view::npos)
		{
			std::printf("[W3-R3-R1] unguarded '%.*s' outside GD_DECAL_LOCAL_LIGHTS\n",
				static_cast<int>(Needle.size()), Needle.data());
			std::fflush(stdout);
			return false;
		}
		if (LineEnd >= Source.size())
		{
			return true;
		}
		LineStart = LineEnd + 1u;
	}
	return true;
}

/// @brief The static half: the sources are structurally what the pass needs (no device required).
inline void TestDecalShaderSources()
{
	const std::string Vertex = Maho::GPUDriven::Detail::BuildDecalVertexSource();
	Expect(!Vertex.empty(), "W3-R3-R1 decal: the vertex source builder returns a non-empty string");
	Expect(FirstNonEmptyLine(Vertex) == std::string_view("#version 450"),
		"W3-R3-R1 decal: HARD: the vertex source's FIRST line is `#version 450`");
	Expect(CountOccurrences(Vertex, "#version") == 1u,
		"W3-R3-R1 decal: HARD: the vertex source carries exactly ONE `#version` line (two is "
		"'#version' : must occur first in shader, i.e. no draw at all)");
	Expect(Vertex.find("uDecals[gl_InstanceIndex]") != std::string::npos,
		"W3-R3-R1 decal: the vertex stage places the OBB of `gl_InstanceIndex` out of the decal table");

	struct FVariant
	{
		bool                                                                     bCsm = false;
		bool                                                                     bLights = false;
		bool                                                                     bModulate = false;
		std::string                                                              Source;
	};
	FVariant Variants[8];
	for (std::uint32_t Index = 0u; Index < 8u; ++Index)
	{
		Variants[Index].bCsm      = (Index & 1u) != 0u;
		Variants[Index].bLights   = (Index & 2u) != 0u;
		Variants[Index].bModulate = (Index & 4u) != 0u;
		Variants[Index].Source    = Maho::GPUDriven::Detail::BuildDecalFragmentSource(
            Variants[Index].bCsm, Variants[Index].bLights, Variants[Index].bModulate);
	}

	bool bAllDistinct = true;
	for (std::uint32_t Left = 0u; Left < 8u; ++Left)
	{
		const FVariant& Variant = Variants[Left];
		Expect(!Variant.Source.empty(),
			"W3-R3-R1 decal: the fragment source builder returns a non-empty string for every variant");
		Expect(FirstNonEmptyLine(Variant.Source) == std::string_view("#version 450"),
			"W3-R3-R1 decal: HARD: every variant's FIRST line is `#version 450`");
		Expect(CountOccurrences(Variant.Source, "#version") == 1u,
			"W3-R3-R1 decal: HARD: every variant carries exactly ONE `#version` line");
		// THE BALANCE ITSELF: a negative depth would have been the round-3 defect (a bare `#endif`), and a
		// non-zero final depth is an unterminated guard. Both are syntax errors `glslang` rejects, and both
		// are reachable from a one-line edit -- which is exactly why they are graded here as well as by the
		// compiler below.
		int      Depth    = 0;
		int      MinDepth = 0;
		std::size_t Line = 0u;
		while (Line < Variant.Source.size())
		{
			std::size_t End = Variant.Source.find('\n', Line);
			if (End == std::string::npos)
			{
				End = Variant.Source.size();
			}
			const std::string_view Text(Variant.Source.data() + Line, End - Line);
			if (Text.starts_with("#if"))
			{
				++Depth;
			}
			else if (Text.starts_with("#endif"))
			{
				--Depth;
				MinDepth = (Depth < MinDepth) ? Depth : MinDepth;
			}
			Line = End + 1u;
		}
		Expect(Depth == 0 && MinDepth == 0,
			"W3-R3-R1 decal: HARD: the preprocessor guards of every variant are balanced (an unmatched "
			"`#endif` is the round-3 P0 that killed all four variants)");
		// The light table's DECLARATION and its USE must live inside one guarded region. This is the exact
		// shape the round-3 revision got wrong: the block was opened unconditionally and closed with a bare
		// `#endif`, i.e. the use was outside the guard while the declaration was inside it -- an unmatched
		// `#endif` for the compile-out variants and an undeclared identifier for the others.
		Expect(EveryOccurrenceGuarded(Variant.Source, "uDecalLights"),
			"W3-R3-R1 decal: HARD: every `uDecalLights` use sits inside `#ifdef GD_DECAL_LOCAL_LIGHTS` "
			"(the round-3 P0 was a use OUTSIDE the guard with a stray `#endif`)");
		Expect(EveryOccurrenceGuarded(Variant.Source, "binding = 13"),
			"W3-R3-R1 decal: HARD: the clustered light table's `binding = 13` declaration sits inside the "
			"same guard, so a variant without the define declares no unbound descriptor");
		Expect((Variant.Source.find("uDecalLights") != std::string::npos),
			"W3-R3-R1 decal: the decal stage really does shade with the local-light table (the region exists "
			"in every source, it is the preprocessor that compiles it in or out)");
		Expect(CountOccurrences(Variant.Source, "#define GD_DECAL_CSM_SHADOW 1")
					== (Variant.bCsm ? 1u : 0u)
				&& CountOccurrences(Variant.Source, "#define GD_DECAL_LOCAL_LIGHTS 1")
					== (Variant.bLights ? 1u : 0u)
				&& CountOccurrences(Variant.Source, "#define GD_DECAL_MODULATE 1")
					== (Variant.bModulate ? 1u : 0u),
			"W3-R3-R1 decal: each source defines exactly the three switches it was asked for");
		if (Variant.bModulate)
		{
			Expect(Variant.Source.find("mix(vec3(1.0), Albedo.rgb, Opacity)") != std::string::npos,
				"R4 decal: HARD: the `Modulate` variant writes `mix(vec3(1), Albedo.rgb, Opacity)` (UE "
				"`BLEND_Modulate`: 0 coverage is the identity, full coverage is the authored absorption)");
		}
		// The text exists in EVERY source (it is one literal); the preprocessor selects it. The assertion
		// therefore grades the REGION: the write must sit between `#ifdef GD_DECAL_MODULATE` and its
		// `#else`, so the alpha-blend variants really compile the LIT write and only the multiply PSO
		// executes the absorption.
		{
			const std::size_t ModulateBegin = Variant.Source.find("#ifdef GD_DECAL_MODULATE");
			const std::size_t ModulateElse  = Variant.Source.find("#else", ModulateBegin);
			const std::size_t ModulateExpr =
				Variant.Source.find("mix(vec3(1.0), Albedo.rgb, Opacity)", ModulateBegin);
			Expect(ModulateBegin != std::string::npos && ModulateElse != std::string::npos
					&& ModulateExpr != std::string::npos && ModulateBegin < ModulateExpr
					&& ModulateExpr < ModulateElse,
				"R4 decal: HARD: `mix(vec3(1), Albedo.rgb, Opacity)` sits between `#ifdef "
				"GD_DECAL_MODULATE` and its `#else` (only the modulate PSO multiplies the frame)");
		}

		for (std::uint32_t Other = Left + 1u; Other < 8u; ++Other)
		{
			bAllDistinct = bAllDistinct && (Variant.Source != Variants[Other].Source);
		}
	}
	Expect(bAllDistinct,
		"W3-R3-R1 decal: HARD: the eight variant sources are pairwise DISTINCT (a `#define` that never "
		"reaches the compiler would otherwise be invisible)");
}

/// @brief The dynamic half: compile all nine sources through `IShaderProgramLibrary`.
inline void TestDecalShaderCompiles()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// `Render` declares `RHI` / `Platform` / `Log`, and `RHI` declares `Config` (which resolves through
	// `Paths`), so the batch names the whole chain: `InstallBatch` refuses a module whose dependency is
	// absent instead of installing it half-wired.
	const std::array<std::string_view, 8> Batch{ "Render", "RHI", "Platform", "Log", "Config", "Paths",
		"ShaderProgram", "ShaderProgramCompiler" };
	const bool bInstalled = Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI")
		&& Modules.IsInstalled("Render") && Modules.IsInstalled("Platform");
	Maho::IRHI* const           RHI      = Maho::GetRHI();
	Maho::IRenderService* const Render   = Maho::GetRenderService();
	Maho::IPlatform* const      Platform = Maho::GetPlatform();
	if (!bInstalled || RHI == nullptr || Render == nullptr || Platform == nullptr)
	{
		// A machine with no Vulkan loader has no device to acquire a shader FOR either (the service refuses
		// with "cannot acquire shader without a device"). The suite says so LOUDLY rather than pretending
		// the shaders compiled -- the static half above already ran and is device-free.
		std::printf("[W3-R3-R1] SKIP: no headless Vulkan device / renderer (RHI=%p Render=%p Platform=%p)\n",
			static_cast<const void*>(RHI), static_cast<const void*>(Render),
			static_cast<const void*>(Platform));
		std::fflush(stdout);
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W3-R3-R1 decal shader compile probe";
	WindowDesc.Width     = 256u;
	WindowDesc.Height    = 256u;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc) && Platform->IsHeadless(),
		"W3-R3-R1 decal: a headless Platform window was created for the shader compile probe");

	Maho::FWorkerPool Pool(2);
	Expect(RHI->InitializeForPlatform(2u, Pool.GetParallelSlotCount()),
		"W3-R3-R1 decal: IRHI::InitializeForPlatform created a REAL headless Vulkan device");
	if (!RHI->IsInitialized())
	{
		std::printf("[W3-R3-R1] SKIP: the Vulkan device could not be initialized on this machine\n");
		std::fflush(stdout);
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}

	Expect(Render->Initialize(Pool, 2u),
		"W3-R3-R1 decal: IRenderService initialized (it owns the headless device the platform is read off)");

	// The ONE compile surface this probe is allowed to name. `ShaderProgram.dll` is installed by the batch
	// above and resolved anonymously, so the probe never reaches a compiler type nor `Render`'s internals.
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	Expect(ShaderLib != nullptr,
		"W3-R3-R1 decal: IShaderProgramLibrary resolved anonymously (ShaderProgram.dll)");

	// ── the vertex stage ────────────────────────────────────────────────────────────────────────────
	{
		const std::string          VertexSource = Maho::GPUDriven::Detail::BuildDecalVertexSource();
		std::vector<std::uint32_t> VertexSpirv;
		const bool bCompiled = ShaderLib != nullptr
			&& ShaderLib->AcquireGlslStage(VertexSource, EShaderStageType::Vertex,
				"GPUDriven.DeferredDecals.Vertex", VertexSpirv);
		Expect(bCompiled,
			"W3-R3-R1 decal: HARD: `BuildDecalVertexSource()` compiles through "
			"`IShaderProgramLibrary::AcquireGlslStage`");
		Expect(!VertexSpirv.empty(), "W3-R3-R1 decal: HARD: the vertex module is non-empty SPIR-V");
	}

	// ── the eight fragment variants ────────────────────────────────────────────────────────────────
	for (std::uint32_t Index = 0u; Index < 8u; ++Index)
	{
		const bool bCsm      = (Index & 1u) != 0u;
		const bool bLights   = (Index & 2u) != 0u;
		const bool bModulate = (Index & 4u) != 0u;
		const std::string FragmentSource =
			Maho::GPUDriven::Detail::BuildDecalFragmentSource(bCsm, bLights, bModulate);
		std::vector<std::uint32_t> FragmentSpirv;
		const bool bCompiled = ShaderLib != nullptr
			&& ShaderLib->AcquireGlslStage(FragmentSource, EShaderStageType::Fragment,
				"GPUDriven.DeferredDecals.Fragment", FragmentSpirv);
		if (!bCompiled)
		{
			// The exact line the production log used to repeat 100 times per run.
			std::printf("[W3-R3-R1] the decal fragment stage failed to compile (csm=%d localLights=%d "
						"modulate=%d)\n",
				bCsm ? 1 : 0, bLights ? 1 : 0, bModulate ? 1 : 0);
			std::fflush(stdout);
		}
		if (bCsm && bLights && bModulate)
		{
			Expect(bCompiled,
				"R4 decal: HARD: the FULL variant (csm=1 localLights=1 modulate=1) compiles -- this is the "
				"recipe the `M_DecalMap_Puddles` decals render with");
		}
		else
		{
			Expect(bCompiled, "W3-R3-R1 decal: HARD: every fragment variant compiles through "
							  "`IShaderProgramLibrary`");
		}
		Expect(!FragmentSpirv.empty(), "W3-R3-R1 decal: HARD: every fragment variant yields non-empty SPIR-V");
	}

	Render->Shutdown();
	RHI->WaitIdle();
	const std::uint64_t Errors   = RHI->GetValidationErrorCount();
	const std::uint64_t Warnings = RHI->GetValidationWarningCount();
	Expect(Errors == 0u && Warnings == 0u,
		"W3-R3-R1 decal: 0 Vulkan validation errors / warnings across the nine compiles");
	RHI->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
}

/// @brief The suite entry point the host calls once.
inline void RunRound3R1DecalShaderCompileTests()
{
	TestDecalShaderSources();
	TestDecalShaderCompiles();
	std::printf("[W3-R3-R1] decal shader compile self-proof done\n");
	std::fflush(stdout);
}

} // namespace MahoSandboxRound3R1