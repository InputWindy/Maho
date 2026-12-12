# ── Maho's LONG-LIVED mechanism regression suite (CTest) ────────────────────────────────────────
#
# WHAT THIS IS: the one entry point every future task appends its mechanism tests to. `ctest --preset
# editor-release --output-on-failure` (and the runtime preset) runs ONE PROCESS PER CASE, so a case
# starts from a clean service registry, a clean plugin set and a clean allocator, and a regression
# names the mechanism it broke instead of "the big test binary failed".
#
# ADDING A CASE (the whole recipe, no framework to install):
#   1. drop `<Mechanism>Tests.cpp` into `Tests/Private/` and give it a `MAHO_TEST_CASE("<Name>", ...)`;
#   2. append the file to `MAHO_TEST_SOURCES` below;
#   3. add ONE `maho_add_contract_test(<Name> <label>)` line -- the case name IS the CTest name.
# No central case table, no registration edit, no third-party test dependency.
#
# ── R3: ZERO PLUGIN `.lib`, and that is why the test is an executable and not a plugin ──────────
# The only import library this binary links is `MahoRuntime` (which imports `MahoCore`). Everything
# else named below is a header-only `*.Interfaces` target -- an include path, never a link edge --
# and every plugin DLL is installed ANONYMOUSLY at run time through `FEngineRuntime` /
# `FModuleManager::InstallBatch` (`Config.StartupModules`). `dumpbin /DEPENDENTS` must answer
#   MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll
# and `add_dependencies` below is BUILD ORDER ONLY: it guarantees the plugin DLLs land next to the
# executable before its first run, so not one of them contributes a PE import.
#
# ── Shipping carries no test binary ────────────────────────────────────────────────────────────
# The suite is a developer/CI artefact and must NOT be a product of the configuration that ships, so
# this target is `EXCLUDE_FROM_ALL`: it is absent from ALL_BUILD in EVERY configuration, and the four
# non-Shipping build presets in `CMakePresets.json` name it explicitly (`targets`) right next to
# `ALL_BUILD`. `runtime-shipping` names only `ALL_BUILD`, so the shipped shape builds no test binary
# at all -- not one that is built and then deleted, and not one that is merely hidden.
#
# `EXCLUDE_FROM_DEFAULT_BUILD_SHIPPING` is the same intent one level down (per-configuration, for the
# Visual Studio solution), kept as a second line of defence: with the target out of ALL_BUILD it has
# nothing left to remove, but a future generator that honours the property still sees the intent.
if(NOT BUILD_TESTING)
	# The root `CMakeLists.txt` normally never enters this directory with the option off; the guard
	# stays so this directory can never contribute a test target (or a CTest entry) by accident.
	message(STATUS "[Maho] Tests disabled (BUILD_TESTING=OFF): no test target, no CTest entries")
	return()
endif()

# The suite is only meaningful against the modules it installs: fail the CONFIGURE (not a build at
# 3am) if a future refactor removes one of them from the tree.
foreach(_maho_test_required_target MahoRuntime Math Log ECS)
	if(NOT TARGET ${_maho_test_required_target})
		message(FATAL_ERROR
			"Tests/ requires the target '${_maho_test_required_target}', which this configure does "
			"not define. The contract suite links MahoRuntime + header-only *.Interfaces and installs "
			"Log / ECS anonymously at run time; a tree that cannot provide them cannot be tested.")
	endif()
endforeach()

set(MAHO_TEST_SOURCES
	Private/Main.cpp
	Private/TestFramework.cpp
	# MahoCore: FMemory tag accounting + the cross-DLL service registry.
	Private/CoreMemoryContractTests.cpp
	# Math: matrix / quaternion conventions and every documented degenerate fallback.
	Private/MathGeometryTests.cpp
	# FEngineRuntime: anonymous plugin install, service discovery, clean unload, refusal of a
	# missing module and of a batch with a missing declared dependency.
	Private/RuntimePluginLifecycleTests.cpp
	# ECS: entity / component lifetime and the generational handle that invalidates stale copies.
	Private/WorldEntityLifecycleTests.cpp
	# T08: the persistent identity of an imported logical instance (deterministic GUID derivation, the
	# duplicate-id refusal) and the edit revision an OCC write is admitted against (`GameWorld`).
	Private/EntityIdentityContractTests.cpp
	# D3: the physical sky's radiometric contract -- `sky radiance = transfer * sun illuminance` -- graded
	# against the CPU mirror, the physical twilight it must produce, and the SkyViewLUT kernel LITERAL
	# that is compiled (so a kernel that stops reading the sun is a red row, not a black picture).
	Private/AtmosphereSkyIlluminanceTests.cpp
	# Round 9B (S1): the sky-view LUT's LOWER HEMISPHERE. A ground-hitting view ray terminates on the
	# planet's own Lambertian bounce (UE `SkyAtmosphere.usf:766-777`), so a downward direction is a real
	# radiance -- positive in every channel, and never brighter than the lit ground it stands for -- for
	# every camera pose, altitude and sun elevation. Before this round that half of the LUT carried only the
	# aerial perspective of a few hundred metres of air, i.e. pure (0,0,0) after any authored exposure
	# window: a hard black band wherever a level's geometry stops short of the horizon.
	Private/AtmosphereGroundRayTests.cpp
	# R6B: the parse-side contract for `worldFx.skyAtmosphere` (the eleven physical atmosphere fields) and
	# `intensityUnit: "Lux"` -- authored values arrive verbatim, a bundle that predates both fields keeps the
	# `FAtmosphereParams` / pre-F4 defaults, and hostile numbers (negative, `1e999`, a degenerate shell) never
	# become a NaN. Reached through `IProjectImporter::LoadWorldManifest`, the manifest-only door.
	Private/ManifestAtmosphereAndLuxTests.cpp
	# R7A: the unified `MaterialParamSSBO` capacity contract -- >= 1024 instances (it used to stop at 64),
	# the CPU region map and the emitted `std430` declaration as ONE set of numbers, the per-instance quota
	# floor, and "the N+1-th instance is the first one refused". Header-only, so no device is involved.
	Private/MaterialSsboCapacityTests.cpp
	# R7C: the debug view's MEASUREMENT contract -- `--debug-view` resolves `clamp(linear) -> sRGB` and
	# nothing else, so the bytes it writes are independent of the authored `minEv100/maxEv100` window, while
	# the scene path keeps publishing its own exposure multiplier bit for bit. Grades the CPU mirror in
	# `RenderKit/IRenderKit.h` AND the compiled kernel literal (`Shaders/KHdrResolveFragmentBody.glsl.h`),
	# so a resolve that moves the exposure multiply into the measurement branch is a red row.
	Private/DebugViewExposureTests.cpp
	# Round 7B: the two virtual-shadow-map contracts the sun shadow rests on -- the local-light page MIP the
	# marker and the sampler must agree on (D2), and the clipmap / mip propagation DIRECTION that decides
	# whether the sampler ever reaches the page that exists (D3). Graded against `VirtualShadowMap/VsmMath.h`
	# with no device at all; the GPU page-marking coverage contract is NOT here (see the file header).
	Private/VsmSunShadowContractTests.cpp
	# Round 8A: the O6 page -> caster BUCKET contract -- conservativeness (no caster a page can reach is
	# dropped), `[FirstIndex, IndexCount)` range consistency (the records partition the flat caster list, the
	# shape a page draw command reads) and page coverage >= 99 % for a caster set that blankets the footprint.
	# Graded against `VirtualShadowMap/VsmMath.h` §3d with no device and no service.
	Private/VsmGpuPageChainContractTests.cpp
	# Round 9C: the DEPTH SPACE of the page pool -- the value the page raster writes (`gl_FragCoord.z`)
	# and the value the sampler compares (`ShadowUvz.z`) must be one quantity, a receiver must not shadow
	# itself, `ZNear` / `ZFar` must map to 1 / 0 in both spaces, and a re-rendered page must end up with the
	# SAME depth it had in frame 1 (a per-page init that resets only the pool colour leaves the depth
	# attachment stale and the page permanently reading "far"). Graded against `VirtualShadowMap/VsmMath.h`
	# §1b and §3c-2 with no device at all.
	Private/VsmSamplingDepthSpaceTests.cpp
)

# `EXCLUDE_FROM_ALL`: not part of ANY configuration's ALL_BUILD (see the header comment). The four
# non-Shipping build presets name this target explicitly, so `cmake --build --preset editor-release`
# still produces it before `ctest --preset editor-release` runs.
add_executable(MahoEngineContractTests EXCLUDE_FROM_ALL
	${MAHO_TEST_SOURCES}
	Private/TestFramework.h
)

# Every self-built EXE allocates through MahoCore's `FMemory` like every DLL in the process: this one
# especially, because it frees objects a plugin DLL created (and the registry instances the `ECS`
# plugin allocates are destroyed through ITS `delete`, which resolves to the same `FMemory`).
maho_attach_global_new(MahoEngineContractTests)
maho_group_sources(MahoEngineContractTests)

# Build-order only (see the header comment): the DLLs `Config.StartupModules` names must exist next to
# the executable before its first run. Not one of these becomes a PE import.
#
# `GameWorld` / `Asset` / `StandardAssets` are here because `World.EntityIdentityAndRevision` boots the
# project world to exercise the identity + revision contract; `Name` is `Asset`'s own declared dependency.
# None of them is linked: the case reaches the world through `Maho::GetGameWorld()`.
#
# `ProjectImporter` is here for the same reason on the R6B side: `Importer.ManifestAtmosphereAndLux` installs
# it anonymously and reaches it through `Maho::GetProjectImporter()`, so not one byte of its DLL becomes a PE
# import either.
add_dependencies(MahoEngineContractTests Paths Config Log ECS Name Asset StandardAssets GameWorld
	Atmosphere ProjectImporter
	# R7C: BUILD ORDER ONLY, for the same reason as `Atmosphere` above -- `maho_embed_shaders(RenderKit)`
	# GENERATES `Shaders/KHdrResolveFragmentBody.glsl.h` at build time, and this suite includes that literal
	# to grade the bytes the GPU stage really compiles. Link-wise the case uses `RenderKit.Interfaces`
	# (header-only), so not one byte of `RenderKit.dll` becomes a PE import.
	RenderKit
	# Round 7B: BUILD ORDER ONLY as well -- the `VirtualShadowMap` service must exist before the suite
	# boots it, and its `.Interfaces` are header-only, so no plugin `.lib` becomes a PE import.
	VirtualShadowMap)

# Header-only interface targets ONLY: `MahoRuntime` is the one import library (R3).
#
# `Atmosphere` is in `add_dependencies` (above/below) for the same BUILD-ORDER reason every other plugin
# is, plus one of its own: the `Shaders/KSkyViewBody.glsl.h` literal this suite grades is GENERATED at
# build time by that target's `maho_embed_shaders` driver, so the header must exist before this
# translation unit compiles. The dependency is ordering only -- not one byte of `Atmosphere.dll` becomes a
# PE import (the case reaches every service anonymously or not at all).
target_link_libraries(MahoEngineContractTests PRIVATE
	MahoRuntime
	# Pure header-only math (`Math/IMath.h`): no DLL, no import library, no MahoCore coupling.
	Math
	# `Log/ILog.h` -- include path only; `Log.dll` is installed from `StartupModules`.
	Log.Interfaces
	# `ECS/IECS.h` (+ `EntityQuery.h` / `EntityCommandBuffer.h`) -- include path only; `ECS.dll` is
	# installed from `StartupModules`, and the factory arrives through `Maho::GetECSService()`.
	ECS.Interfaces
	# T08: `GameWorld/IGameWorld.h` (the identity + revision contract), `GameWorld/EntityEditContract.h`
	# (the pure OCC rule) and `ProjectImporter/InstanceIdentity.h` (the deterministic GUID derivation).
	# All three are `*.Interfaces` include paths; the services behind them are reached anonymously, so
	# `dumpbin /DEPENDENTS` on this binary still reports no plugin import library.
	GameWorld.Interfaces
	ProjectImporter.Interfaces
	# D3: `Atmosphere/IAtmosphere.h` -- the physical-sky contract (`FAtmosphereParams`, the radiance scale)
	# plus the generated Kernel literals it exports (`Shaders/KSkyViewBody.glsl.h`). Header-only, so this
	# is an include path: `Atmosphere.dll` is never imported, and the case runs with no device at all.
	Atmosphere.Interfaces
	# R7A: `Material/MaterialSsboCapacity.h` -- the capacity ABI, the four region byte offsets, the emitted
	# `std430` declaration text and the slot allocator. Header-only (`Material` is `TYPE Runtime`, so its
	# `.Interfaces` carries no compiler and no `.lib`), which is exactly why the capacity contract can be
	# graded with no device and no `Material.dll` in the process.
	Material.Interfaces
	# R7C: `RenderKit/IRenderKit.h` (the measurement contract: `ERenderKitResolveType`,
	# `SelectRenderKitResolveType`, `ResolveRenderKitExposureScale`, `RenderKitMeasurementDisplayByte`) plus
	# the GENERATED kernel literal `Shaders/KHdrResolveFragmentBody.glsl.h` that target exports. Header-only:
	# `RenderKit.dll` is never imported (`dumpbin /DEPENDENTS` on this binary stays MahoRuntime.dll +
	# MahoCore.dll + CRT + KERNEL32.dll).
	RenderKit.Interfaces
	# Round 7B: `VirtualShadowMap/VsmMath.h` (the CPU reference the two sun-shadow contracts are graded
	# against) and `VirtualShadowMap/VsmTypes.h`. Header-only, so this is an include path and NOT a link
	# edge: `VirtualShadowMap.dll` is never imported, and `dumpbin /DEPENDENTS` on this binary still
	# reports no plugin `.lib`.
	VirtualShadowMap.Interfaces
)
target_compile_features(MahoEngineContractTests PRIVATE cxx_std_20)

if(MSVC)
	# Tests are a developer/CI artefact, never a shipped product: the Shipping configuration of the
	# `runtime` preset builds no test binary at all.
	set_target_properties(MahoEngineContractTests PROPERTIES EXCLUDE_FROM_DEFAULT_BUILD_SHIPPING TRUE)
endif()

# ── CTest registration: one test per case ──────────────────────────────────────────────────────
#
# The CTest test name and the `MAHO_TEST_CASE` name are THE SAME STRING on purpose: one source of
# truth, so `ctest -R World` and `MahoEngineContractTests World.EntityLifecycle` always agree, and a
# renamed case cannot leave a stale CTest row pointing at a name the binary no longer has.
#
# `noTestsAction = "error"` in `CMakePresets.json` closes the "empty suite" hole one level up; these
# entries are what an empty filter or a silently-disabled assertion cannot get past at THIS level.
#
# Usage: maho_add_contract_test(<case name> [<extra label>])
function(maho_add_contract_test case_name)
	set(_maho_labels "engine-contract")
	if(ARGC GREATER 1)
		list(APPEND _maho_labels ${ARGV1})
	endif()

	add_test(NAME ${case_name}
		COMMAND "$<TARGET_FILE:MahoEngineContractTests>" ${case_name})
	set_tests_properties(${case_name} PROPERTIES LABELS "${_maho_labels}")
endfunction()

maho_add_contract_test(Core.MemoryAndServices  core)
maho_add_contract_test(Math.GeometryBoundaries math)
maho_add_contract_test(Runtime.PluginLifecycle runtime)
maho_add_contract_test(World.EntityLifecycle   world)
maho_add_contract_test(World.EntityIdentityAndRevision world)
maho_add_contract_test(Atmosphere.SunIlluminanceScaling atmosphere)
maho_add_contract_test(Atmosphere.GroundRayRadiance atmosphere)
maho_add_contract_test(Importer.ManifestAtmosphereAndLux importer)
maho_add_contract_test(Material.SsboCapacityContract material)
maho_add_contract_test(RenderKit.DebugViewBypassesExposure renderkit)
maho_add_contract_test(Vsm.SunShadowContract vsm)
maho_add_contract_test(Vsm.GpuPageChainContract vsm)
# Round 9C: the one depth quantity a virtual shadow map has (write == read), the self-shadow floor and the
# `ZNear` / `ZFar` ends of the range, plus the two-storage invariant a re-rendered page depends on.
maho_add_contract_test(Vsm.SamplingDepthSpaceContract vsm)

# ── The two negative controls that keep the suite from ever "passing quietly" ───────────────────
#
# 1. NO CASE SELECTED must exit non-zero. An empty filter (a renamed case, a lost case, a mistyped
#    CTest command line) can therefore never be reported as a pass -- the failure mode that makes a
#    regression suite worthless is silence, not a red row.
add_test(NAME Guard.EmptySelectionFails COMMAND "$<TARGET_FILE:MahoEngineContractTests>")
set_tests_properties(Guard.EmptySelectionFails PROPERTIES
	LABELS "engine-contract;guard"
	WILL_FAIL TRUE)

# 2. A BROKEN ASSERTION must exit non-zero. `--self-test-assertion` deliberately records two failing
#    checks; `WILL_FAIL` inverts it, so this test FAILS the moment the assertion macros stop
#    reporting. That is the proof that the green rows above are real assertions and not no-ops.
add_test(NAME Guard.AssertionFailureIsReported
	COMMAND "$<TARGET_FILE:MahoEngineContractTests>" --self-test-assertion)
set_tests_properties(Guard.AssertionFailureIsReported PROPERTIES
	LABELS "engine-contract;guard"
	WILL_FAIL TRUE)
