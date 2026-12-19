# Maho -- the LONG-LIVED CTest contract & acceptance suite (ME-01 Phase 6).
#
# ONE target, ONE binary, ONE case per CTest row. Adding a mechanism test is exactly two steps:
#   1. drop `Tests/Private/<Mechanism>Tests.cpp` into the tree (it registers itself with `MAHO_TEST_CASE`);
#   2. add ONE `maho_add_contract_test(<Case.Name> Private/<Mechanism>Tests.cpp)` line below.
# There is no central case table, no test framework to install and no second test project -- that is the
# whole reason `Tests/Private/TestFramework.h` exists.
#
# WHY `EXCLUDE_FROM_ALL` (hard requirement, not a preference):
#   `MahoEngineContractTests.exe` is an acceptance instrument, not a shipped artefact. The `runtime-shipping`
#   preset builds `ALL_BUILD` only, so a target excluded from it can never appear in a distribution
#   directory. The `runtime-debug` and `runtime-release` presets name it explicitly in their
#   `buildPresets.targets`. If it were built by default, a shipped game would carry a test binary whose
#   presence silently contradicts "the presentation build has no acceptance harness in it".
#
# WHY THE LINK LINE IS DELIBERATELY BORING (R3: zero cross-plugin `.lib`):
#   The binary links `MahoRuntime` (which imports `MahoCore`) plus HEADER-ONLY `*.Interfaces` targets and
#   `Math`. Not one plugin import library is named, so this executable cannot mask a dependency-inversion
#   bug: every plugin a case drives is installed at RUN time through `FEngineRuntime::InstallBatch` and
#   reached through `Maho::GetService<T>()`, exactly like a shipped host does it.
#
# WHY THE GLOBAL `operator new` OVERRIDE IS ATTACHED:
#   `Engine/Core/Private/Memory/GlobalNewOverride.cpp` reroutes this module's `new` / `delete` onto
#   `MahoCore.dll`'s `FMemory`. Every DLL in a Maho process carries it (`maho_add_plugin` does that
#   automatically); an executable left out would be the one module allocating on the CRT heap while the
#   plugins release on `FMemory`'s -- a `0xC0000005` heap corruption, not a build error.
#
# WHY THE SHADER LIBRARY IS A BUILD DEPENDENCY (added by the root `CMakeLists.txt`):
#   `RenderKit.DebugViewBypassesExposure` and the importer / player cases read a real `ShaderLibrary.bin`
#   sibling and a real device, so the suite must be built AFTER `MahoOfflineShaderLibrary`.

if(NOT TARGET MahoRuntime)
	message(FATAL_ERROR
		"Tests/ must be added AFTER Engine/Runtime and Plugins/: `MahoEngineContractTests` links "
		"MahoRuntime and resolves every plugin at run time.")
endif()

# ── The one binary ───────────────────────────────────────────────────────────────────────────────
#
# `Main.cpp` (the case selector + exit-code contract) and `TestFramework.cpp` (the failure sink and the
# static case registry) are ALWAYS part of the target; each case's own translation unit is attached by
# `maho_add_contract_test` below, so a case's source file and its CTest row can never drift apart.
add_executable(MahoEngineContractTests EXCLUDE_FROM_ALL
	Private/Main.cpp
	Private/TestFramework.cpp
)

maho_attach_global_new(MahoEngineContractTests)

# Compile the image ordering probe only for the test executable. The shipped
# shader library and renderer never depend on acceptance fixtures.
maho_embed_shaders(TARGET MahoEngineContractTests)
set(_rdg_source "${CMAKE_CURRENT_SOURCE_DIR}/Private/Shaders/KRDGSubmissionGlsl.glsl")
set(_rdg_probe "${CMAKE_CURRENT_BINARY_DIR}/Shaders/KRDGSubmissionSpirv.h")
add_custom_command(OUTPUT "${_rdg_probe}"
	COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/Shaders"
	COMMAND "${MAHO_GLSLANG_VALIDATOR}" -V --target-env vulkan1.1 -S comp
		--vn KRDGSubmissionSpirv -o "${_rdg_probe}" "${_rdg_source}"
	DEPENDS "${_rdg_source}"
	VERBATIM)
target_sources(MahoEngineContractTests PRIVATE "${_rdg_probe}")

# Loaded anonymously by the simulation suite. Do not link the backend import library.
add_dependencies(MahoEngineContractTests PhysicsPhysX SceneMirror VirtualTexture Terrain)

target_compile_features(MahoEngineContractTests PRIVATE cxx_std_20)

target_include_directories(MahoEngineContractTests PRIVATE
	"${CMAKE_CURRENT_SOURCE_DIR}/Private"
)

# The suite's own `/W4` posture comes from `MahoBuildConfig` (carried transitively by `MahoRuntime`), so a
# warning in a TEST fails the build exactly like a warning in a plugin. A test that is allowed to warn is a
# test that will be ignored the day the warning is the bug.
target_link_libraries(MahoEngineContractTests PRIVATE
	# The ONLY import library: the thin host shell (`Engine/Runtime`), which imports `MahoCore.dll`.
	MahoRuntime

	# Header-only value / interface targets: include paths and inline code only, never a `.lib`.
	Math
	BinaryData
	VirtualResource
	TextureBuilder
	GeometryBuilder
	PageStreaming
	Components
	Log.Interfaces
	Config.Interfaces
	Paths.Interfaces
	ECS.Interfaces
	Asset.Interfaces
	StandardAssets.Interfaces
	WorldPartition.Interfaces
	Physics.Interfaces
	GameWorld.Interfaces
	SceneMirror.Interfaces
	GeometryGpu.Interfaces
	TextureGpu.Interfaces
	GpuScene.Interfaces
	RHI.Interfaces
	Render.Interfaces
	ShaderProgram.Interfaces
	Material.Interfaces
	VirtualTexture.Interfaces
	Terrain.Interfaces
	RenderKit.Interfaces
	Atmosphere.Interfaces
	PostProcess.Interfaces
	Platform.Interfaces
	Script.Interfaces
	ScriptBindings.Interfaces
	# `Projects/DefaultGame` sits ABOVE `Plugins/` in the five-layer dependency order, which is exactly
	# where `Tests/` may look at it from (R2). The importer's Public headers are values + one interface.
	ProjectImporter.Interfaces
)

# `add_test` needs `enable_testing()`; the root `CMakeLists.txt` includes `CTest` before this directory, but
# naming it here keeps the module self-contained for a tool that adds `Tests/` on its own.
if(NOT BUILD_TESTING)
	message(FATAL_ERROR "Tests/ was added with BUILD_TESTING=OFF: an unregistrable suite is a silent pass.")
endif()

# `enable_testing()` (NOT `include(CTest)`): the module is already included once by the root list, and
# including it again would re-run its `option()` / toolchain probes for no gain. This call only makes the
# directory registrable when `Tests/` is added by a tool of its own.
enable_testing()

# ── How long a case may take ─────────────────────────────────────────────────────────────────────
#
# A mechanism case is milliseconds; the two ACCEPTANCE cases are real processes / real GPU work:
#   * `Importer.ProjectIntegrity` boots a Vulkan device and runs ~15 import attempts;
#   * `GamePlayer.HonestReporting` spawns `MahoGamePlayer.exe` a dozen times, one of them a 30-frame
#     640x360 render.
# A timeout that is too tight turns a slow CI machine into a red suite, and one that is too loose turns a
# hung device into a hung pipeline. These two budgets are the honest upper bounds for those two shapes.
set(MAHO_CONTRACT_TEST_TIMEOUT 120 CACHE STRING "Timeout (seconds) for one mechanism contract case")
set(MAHO_CONTRACT_IMPORT_TEST_TIMEOUT 900 CACHE STRING
	"Timeout (seconds) for `Importer.ProjectIntegrity` (boots a device, runs the whole refusal matrix)")
set(MAHO_CONTRACT_PLAYER_TEST_TIMEOUT 900 CACHE STRING
	"Timeout (seconds) for `GamePlayer.HonestReporting` (spawns the player, incl. a 30-frame capture)")

# ── The registration verb ───────────────────────────────────────────────────────────────────────
#
# `maho_add_contract_test(<Case.Name> <Source>)`
#   * adds the case's translation unit to the ONE binary;
#   * registers exactly ONE CTest row, named after the case the C++ file actually registers.
#
# ONE CASE PER PROCESS is the framework's design (`Tests/Private/Main.cpp`): every case starts from a clean
# service registry, a clean plugin set and a clean allocator, so no case can pass on state another left
# behind. It is also what makes a red CTest row NAME the mechanism it broke.
function(maho_add_contract_test CaseName SourceFile)
	if(NOT TARGET MahoEngineContractTests)
		message(FATAL_ERROR "maho_add_contract_test: the test target does not exist")
	endif()
	if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${SourceFile}")
		message(FATAL_ERROR
			"maho_add_contract_test(${CaseName}): '${SourceFile}' does not exist under Tests/.")
	endif()

	target_sources(MahoEngineContractTests PRIVATE "${SourceFile}")

	# A case name containing a space or a shell metacharacter is a quoting bug waiting to happen in every
	# CTest invocation; the framework's own names are `Domain.Mechanism`, so the rule is enforced here.
	if(NOT CaseName MATCHES "^[A-Za-z][A-Za-z0-9_]*(\\.[A-Za-z][A-Za-z0-9_]*)+$")
		message(FATAL_ERROR
			"maho_add_contract_test: '${CaseName}' is not a `Domain.Mechanism` case name.")
	endif()

	add_test(NAME "${CaseName}" COMMAND MahoEngineContractTests "${CaseName}")

	# The case name is matched LITERALLY: `Engine.SomeCase` must not be satisfied by `EngineXSomeCase`.
	string(REPLACE "." "\\." _maho_case_pattern "${CaseName}")

	set_tests_properties("${CaseName}" PROPERTIES
		TIMEOUT "${MAHO_CONTRACT_TEST_TIMEOUT}"
		# A case that printed nothing at all is indistinguishable from a case that never ran, so the
		# framework's own `[ RUN      ]` / `[       OK ]` pair is required in the output of every row.
		PASS_REGULAR_EXPRESSION "\\[       OK \\] ${_maho_case_pattern} \\(failures=0\\)"
	)
	unset(_maho_case_pattern)
endfunction()

# ── The long-lived mechanism cases (baseline contracts retained by ME-01) ───────────────────────
maho_add_contract_test("Math.GeometryBoundaries"            Private/MathGeometryTests.cpp)
maho_add_contract_test("Simulation.Character"               Private/SimulationGameplayTests.cpp)
maho_add_contract_test("World.CharacterMotion"              Private/CharacterMotionTests.cpp)
maho_add_contract_test("Simulation.RigidBackend"            Private/RigidBackendTests.cpp)
maho_add_contract_test("Simulation.RigidMechanisms"         Private/RigidMechanismTests.cpp)
maho_add_contract_test("World.CharacterPoseMotion"          Private/CharacterPoseMotionTests.cpp)
maho_add_contract_test("World.MotionMix"                    Private/MotionMixTests.cpp)
maho_add_contract_test("Simulation.Camera"                  Private/SimulationGameplayTests.cpp)
maho_add_contract_test("Simulation.StepCommands"            Private/SimulationCommandTests.cpp)
maho_add_contract_test("World.ControlAuthority"             Private/ControlAuthorityTests.cpp)
maho_add_contract_test("World.ControlValues"                Private/ControlValuesTests.cpp)
maho_add_contract_test("World.SimulationSchedule"           Private/SimulationScheduleTests.cpp)
maho_add_contract_test("World.DoorMotion"                   Private/DoorMotionTests.cpp)
maho_add_contract_test("World.RigidAnimation"               Private/RigidAnimationTests.cpp)
maho_add_contract_test("World.RigidAnimationScale"          Private/RigidAnimationTests.cpp)
maho_add_contract_test("World.ObjectPlayback"               Private/ObjectPlaybackTests.cpp)
maho_add_contract_test("World.ScheduleScale"                Private/SimulationScheduleTests.cpp)
maho_add_contract_test("World.SimulationLOD"                Private/SimulationLODTests.cpp)
maho_add_contract_test("World.SimulationLODScale"           Private/SimulationLODTests.cpp)
maho_add_contract_test("World.SceneStep"                    Private/SceneStep3dTests.cpp)
maho_add_contract_test("World.ControlCommands"              Private/ControlCommandsTests.cpp)
maho_add_contract_test("World.SkillExecution"               Private/SkillExecutionTests.cpp)
maho_add_contract_test("World.SkillGroup"                   Private/SkillGroupTests.cpp)
maho_add_contract_test("World.ControlStep"                  Private/ControlStepTests.cpp)
maho_add_contract_test("World.FeedbackStep"                 Private/WorldFeedbackTests.cpp)
maho_add_contract_test("World.RootMotionWorld"              Private/RootMotionWorldTests.cpp)
maho_add_contract_test("World.Locomotion"                   Private/LocomotionTests.cpp)
maho_add_contract_test("World.PoseReplication"              Private/PoseReplicationTests.cpp)
maho_add_contract_test("World.RigidBodyWorld"               Private/RigidBodyWorldTests.cpp)
maho_add_contract_test("World.AutomationLine"               Private/AutomationLineTests.cpp)
maho_add_contract_test("World.RenderProxy"                  Private/RenderProxyTests.cpp)
maho_add_contract_test("World.RenderProxyScale"             Private/RenderProxyTests.cpp)
maho_add_contract_test("World.EvolutionIntegration"         Private/EvolutionIntegrationTests.cpp)
maho_add_contract_test("World.AbilityIntegration"           Private/AbilityIntegrationTests.cpp)
maho_add_contract_test("World.TimedAttribute"               Private/TimedAttributeTests.cpp)
maho_add_contract_test("World.EventMachine"                 Private/EventMachineTests.cpp)
maho_add_contract_test("World.ScheduleIntegration"          Private/ScheduleIntegrationTests.cpp)
maho_add_contract_test("World.ScheduleMillion"              Private/ScheduleMillionTests.cpp)
maho_add_contract_test("World.EvolutionBatches"             Private/EvolutionBatchesTests.cpp)
maho_add_contract_test("World.ControlScale"                 Private/ControlScaleTests.cpp)
maho_add_contract_test("World.ECSPublication"               Private/ECSPublicationTests.cpp)
maho_add_contract_test("World.SpatialSave"                  Private/WorldSpatialSaveTests.cpp)
maho_add_contract_test("World.ShapeQueries"                 Private/WorldShapeQueriesTests.cpp)
maho_add_contract_test("World.DynamicTree"                  Private/WorldDynamicTreeTests.cpp)
maho_add_contract_test("World.SpaceScale"                   Private/WorldSpaceScaleTests.cpp)
maho_add_contract_test("World.CapacityScale"                Private/WorldCapacityScaleTests.cpp)
maho_add_contract_test("World.QueryScale"                   Private/WorldQueryScaleTests.cpp)
maho_add_contract_test("World.BatchScale"                   Private/WorldBatchScaleTests.cpp)
maho_add_contract_test("World.ColumnGrouping"               Private/WorldColumnGroupingTests.cpp)
maho_add_contract_test("World.ColumnScale"                  Private/WorldColumnScaleTests.cpp)
maho_add_contract_test("World.EvolutionScale"               Private/EvolutionScaleTests.cpp)
maho_add_contract_test("World.AbilityScale"                 Private/AbilityScaleTests.cpp)
maho_add_contract_test("World.ActiveScale"                  Private/WorldActiveScaleTests.cpp)
maho_add_contract_test("World.WorldActivity"                Private/WorldActivityTests.cpp)
maho_add_contract_test("World.Migration"                    Private/WorldMigrationTests.cpp)
maho_add_contract_test("World.SceneProxy"                   Private/SceneProxyTests.cpp)
maho_add_contract_test("World.SceneEntities"                Private/SceneEntities3dTests.cpp)
maho_add_contract_test("World.SceneEntitiesScale"           Private/SceneEntities3dTests.cpp)
maho_add_contract_test("World.SceneDomains"                 Private/SceneDomains3dTests.cpp)
maho_add_contract_test("World.SceneDomainsScale"            Private/SceneDomains3dTests.cpp)
maho_add_contract_test("World.RouteScale"                   Private/WorldRouteScaleTests.cpp)
maho_add_contract_test("Simulation.TaskTrace"               Private/SimulationTraceTests.cpp)
maho_add_contract_test("World.SimulationBudget"             Private/SimulationBudgetTests.cpp)
maho_add_contract_test("Core.MemoryAndServices"             Private/CoreMemoryContractTests.cpp)
maho_add_contract_test("Runtime.PluginLifecycle"            Private/RuntimePluginLifecycleTests.cpp)
maho_add_contract_test("World.Observation"                  Private/WorldObservationTests.cpp)
maho_add_contract_test("World.EntityLifecycle"              Private/WorldEntityLifecycleTests.cpp)
maho_add_contract_test("World.ChunkReuse"                   Private/WorldChunkReuseTests.cpp)
maho_add_contract_test("World.IdentityAccess"               Private/WorldIdentityAccessTests.cpp)
maho_add_contract_test("World.ActiveSet"                    Private/WorldActiveSetTests.cpp)
maho_add_contract_test("World.SharedDispatch"               Private/WorldSharedDispatchTests.cpp)
maho_add_contract_test("World.ColumnTraversal"              Private/WorldColumnTraversalTests.cpp)
maho_add_contract_test("World.ColumnKernel"                 Private/WorldColumnKernelTests.cpp)
maho_add_contract_test("World.ColumnBatches"                Private/WorldColumnBatchesTests.cpp)
maho_add_contract_test("World.QueryStorage"                 Private/WorldQueryStorageTests.cpp)
maho_add_contract_test("World.IdentityDirectory"            Private/WorldIdentityDirectoryTests.cpp)
maho_add_contract_test("World.ChunkCapacity"                Private/WorldChunkCapacityTests.cpp)
maho_add_contract_test("World.WorldSpace"                   Private/WorldSpaceTests.cpp)
maho_add_contract_test("World.SparsePartition"              Private/SparsePartitionTests.cpp)
maho_add_contract_test("World.SparsePartitionScale"         Private/SparsePartitionScaleTests.cpp)
maho_add_contract_test("World.Streaming3d"                  Private/WorldStreaming3dTests.cpp)
maho_add_contract_test("World.StreamingBudget"              Private/WorldStreaming3dTests.cpp)
maho_add_contract_test("World.StreamPublication"            Private/WorldStreaming3dTests.cpp)
maho_add_contract_test("World.StreamingScale"               Private/WorldStreamingScaleTests.cpp)
maho_add_contract_test("World.SpatialScale"                 Private/WorldSpatialScaleTests.cpp)
maho_add_contract_test("World.SceneProxyScale"              Private/SceneProxyScaleTests.cpp)
maho_add_contract_test("World.ProxyResources"               Private/SceneProxyResourceTests.cpp)
maho_add_contract_test("Importer.ManifestAtmosphereAndLux"  Private/ManifestAtmosphereAndLuxTests.cpp)
maho_add_contract_test("RenderKit.DebugViewBypassesExposure" Private/DebugViewExposureTests.cpp)
maho_add_contract_test("Atmosphere.GroundRayRadiance"       Private/AtmosphereGroundRayTests.cpp)
maho_add_contract_test("Atmosphere.SunIlluminanceScaling"   Private/AtmosphereSkyIlluminanceTests.cpp)
maho_add_contract_test("Material.SsboCapacityContract"      Private/MaterialSsboCapacityTests.cpp)

# ── ME-01 new mechanisms (R15: a new mechanism ships with its own case) ─────────────────────────
#
# `World.EntityIdentity`      the stable 128-bit identity: derivation, the bidirectional table, duplicate
#                             refusal and preservation across a partition switch.
# `Importer.ProjectIntegrity` the ME-01 §5 matrix: document refusal + binary payload refusal + a full
#                             `ReleaseWorld` rollback (GPU live handles AND entities back to baseline).
# `Script.GameplayContract`   Lua gameplay through `Script` + `LuaScript` + `ScriptBindings`: a real input
#                             snapshot, a fixed timestep, spawn/move/destroy, the save/load round trip and
#                             clean teardown.
# `Simulation.Player`         Isolated CPU-only Lua 3C recording, replay and first-difference diagnosis.
# `GamePlayer.HonestReporting` `MahoGamePlayer.exe` as a child process: the honest-failure and
#                             input-protection matrix, end to end, with the shipped CLI.
maho_add_contract_test("BinaryData.ByteLayout"         Private/BinaryDataTests.cpp)
maho_add_contract_test("BinaryData.BitStream"          Private/BinaryDataTests.cpp)
maho_add_contract_test("BinaryData.Morton"             Private/BinaryDataTests.cpp)
maho_add_contract_test("BinaryData.DerivedKey"         Private/BinaryDataTests.cpp)
maho_add_contract_test("Log.StartupOptions"            Private/LogStartupOptionsTests.cpp)
maho_add_contract_test("VirtualResource.Storage"       Private/VirtualResourceTests.cpp)
maho_add_contract_test("VirtualResource.RangeSource"   Private/VirtualResourceTests.cpp)
maho_add_contract_test("VirtualResource.Cache"         Private/VirtualResourceTests.cpp)
maho_add_contract_test("GamePlayer.RenderAssetCli"     Private/RenderAssetCliTests.cpp)
maho_add_contract_test("Importer.DerivedRenderInputs"  Private/RenderAssetInputTests.cpp)
maho_add_contract_test("Importer.RenderAssetInputs"    Private/RenderAssetInputTests.cpp)
maho_add_contract_test("TextureBuilder.Resident"       Private/TextureBuilderTests.cpp)
maho_add_contract_test("TextureBuilder.Virtual"        Private/TextureBuilderTests.cpp)
maho_add_contract_test("TextureBuilder.Validation"     Private/TextureBuilderTests.cpp)
maho_add_contract_test("TextureBuilder.AlphaCoverageBoundaries" Private/TextureBuilderTests.cpp)
maho_add_contract_test("GeometryBuilder.Topology"      Private/GeometryBuilderTests.cpp)
maho_add_contract_test("GeometryBuilder.Capacity"      Private/GeometryBuilderTests.cpp)
maho_add_contract_test("GeometryBuilder.Storage"       Private/GeometryBuilderTests.cpp)
maho_add_contract_test("GeometryCut.Atomic"             Private/GeometryCutTests.cpp)
maho_add_contract_test("GeometryCut.Error"              Private/GeometryCutTests.cpp)
maho_add_contract_test("GeometryCut.Exhaustive"         Private/GeometryCutTests.cpp)
maho_add_contract_test("GeometryHierarchy.RoundTrip"    Private/GeometryHierarchyTests.cpp)
maho_add_contract_test("GeometryHierarchy.Validation"   Private/GeometryHierarchyTests.cpp)
maho_add_contract_test("GeometryHierarchy.PreserveArea" Private/GeometryHierarchyTests.cpp)
maho_add_contract_test("GeometryHierarchy.Continuity"   Private/GeometryContinuityTests.cpp)
maho_add_contract_test("GeometrySimplify.Topology"      Private/GeometrySimplifyTests.cpp)
maho_add_contract_test("GeometrySimplify.Attributes"    Private/GeometrySimplifyTests.cpp)
maho_add_contract_test("GeometrySimplify.Numerics"      Private/GeometrySimplifyTests.cpp)
maho_add_contract_test("GeometrySimplify.PreserveArea"  Private/GeometrySimplifyTests.cpp)
maho_add_contract_test("GeometryClusterCodec.Exact"     Private/GeometryClusterCodecTests.cpp)
maho_add_contract_test("GeometryClusterCodec.Canonical" Private/GeometryClusterCodecTests.cpp)
maho_add_contract_test("GeometryClusterCodec.Layout"    Private/GeometryClusterCodecTests.cpp)
maho_add_contract_test("GeometryClusterCodec.Capacity"  Private/GeometryClusterCodecTests.cpp)
maho_add_contract_test("GeometryPages.Decode"           Private/GeometryPagesTests.cpp)
maho_add_contract_test("GeometryPages.Packing"          Private/GeometryPagesTests.cpp)
maho_add_contract_test("GeometryPages.Traversal"        Private/GeometryPagesTests.cpp)
maho_add_contract_test("GeometryPages.Corrupt"          Private/GeometryPagesTests.cpp)
maho_add_contract_test("GeometryPages.Closure"          Private/GeometryPagesTests.cpp)
maho_add_contract_test("GeometryPageInstall.Groups"     Private/GeometryPageInstallTests.cpp)
maho_add_contract_test("GeometryPageInstall.Generations" Private/GeometryPageInstallTests.cpp)
maho_add_contract_test("GeometryPageInstall.Roots"      Private/GeometryPageInstallTests.cpp)
maho_add_contract_test("GeometryDag.MicroIslands"       Private/GeometryDagConvergenceTests.cpp)
maho_add_contract_test("GeometryDag.Fragments"          Private/GeometryDagConvergenceTests.cpp)
maho_add_contract_test("GeometryDag.Seams"              Private/GeometryDagConvergenceTests.cpp)
maho_add_contract_test("GeometryDag.LockedHierarchy"    Private/GeometryDagConvergenceTests.cpp)
maho_add_contract_test("GeometryDag.Budget"             Private/GeometryDagConvergenceTests.cpp)
maho_add_contract_test("RDGSubmission.Image" Private/RDGSubmissionTests.cpp)
maho_add_contract_test("RDGSubmission.Refusal" Private/RDGSubmissionTests.cpp)
maho_add_contract_test("RDGSubmission.Capacity" Private/RDGSubmissionTests.cpp)
maho_add_contract_test("GpuTiming.Arithmetic" Private/GpuTimingTests.cpp)
maho_add_contract_test("GpuTiming.Admission" Private/GpuTimingTests.cpp)
maho_add_contract_test("GpuTiming.Snapshot" Private/GpuTimingTests.cpp)
maho_add_contract_test("GpuTiming.Graph" Private/GpuTimingTests.cpp)
maho_add_contract_test("GpuTiming.Refusal" Private/GpuTimingTests.cpp)
maho_add_contract_test("PageStreaming.IO" Private/PageStreamingTests.cpp)
maho_add_contract_test("PageStreaming.Tickets" Private/PageStreamingTests.cpp)
maho_add_contract_test("PageStreaming.Transfer" Private/PageStreamingTests.cpp)
maho_add_contract_test("RHISubmission.Receipt" Private/RHISubmissionTests.cpp)
maho_add_contract_test("RHISubmission.Atomic" Private/RHISubmissionTests.cpp)
maho_add_contract_test("RHISubmission.Transfer" Private/RHISubmissionTests.cpp)
maho_add_contract_test("RHISubmission.BufferLimits" Private/RHISubmissionTests.cpp)
maho_add_contract_test("GeometryGpu.Fetch"               Private/GeometryGpuTests.cpp)
maho_add_contract_test("GeometryGpu.Reject"              Private/GeometryGpuTests.cpp)
maho_add_contract_test("GeometryResidency.Roots"         Private/GeometryResidencyInspectionTests.cpp)
maho_add_contract_test("GeometryResidency.Stream"        Private/GeometryResidencyInspectionTests.cpp)
maho_add_contract_test("GeometryStream.Registry"         Private/GeometryStreamTests.cpp)
maho_add_contract_test("GeometryStream.Priority"         Private/GeometryStreamTests.cpp)
maho_add_contract_test("GeometryStream.Retire"           Private/GeometryStreamTests.cpp)
maho_add_contract_test("GeometryStream.Cancel"           Private/GeometryStreamTests.cpp)
maho_add_contract_test("GeometryResidencyGpu.Sparse"     Private/GeometryResidencyGpuTests.cpp)
maho_add_contract_test("GeometryResidencyGpu.Reject"     Private/GeometryResidencyGpuTests.cpp)
maho_add_contract_test("GeometryResidencyGpu.Capacity"   Private/GeometryResidencyGpuTests.cpp)
maho_add_contract_test("GeometryResidencyGpu.HighSlot"   Private/GeometryResidencyGpuTests.cpp)
maho_add_contract_test("TextureGpu.Sampling"             Private/TextureGpuTests.cpp)
maho_add_contract_test("TextureGpu.Feedback"             Private/TextureGpuTests.cpp)
maho_add_contract_test("TextureGpu.Submission"           Private/TextureGpuTests.cpp)
maho_add_contract_test("TextureStream.Registration"      Private/TextureStreamTests.cpp)
maho_add_contract_test("TextureStream.Budget"            Private/TextureStreamTests.cpp)
maho_add_contract_test("TextureStream.Retirement"        Private/TextureStreamTests.cpp)
maho_add_contract_test("TextureStream.Cancellation"      Private/TextureStreamTests.cpp)
maho_add_contract_test("TextureInspection.Deployment"    Private/TextureInspectionTests.cpp)
maho_add_contract_test("TextureInspection.Rejection"     Private/TextureInspectionTests.cpp)
maho_add_contract_test("VertexFactory.Attributes"        Private/VertexFactoryTests.cpp)
maho_add_contract_test("VertexFactory.Submission"        Private/VertexFactoryTests.cpp)
maho_add_contract_test("VertexFactory.Reject"            Private/VertexFactoryTests.cpp)
maho_add_contract_test("VertexFactory.Dispatch"          Private/VertexFactoryTests.cpp)
maho_add_contract_test("ViewCulling.Projection"          Private/ViewCullingTests.cpp)
maho_add_contract_test("ViewCulling.Levels"              Private/ViewCullingTests.cpp)
maho_add_contract_test("ViewCulling.Frustum"             Private/ViewCullingTests.cpp)
maho_add_contract_test("ViewCulling.Reject"              Private/ViewCullingTests.cpp)
maho_add_contract_test("ViewCulling.CutCapacity"          Private/ViewCutCapacityTests.cpp)
maho_add_contract_test("ViewCulling.CutOverflow"          Private/ViewCutCapacityTests.cpp)
maho_add_contract_test("ViewCulling.StreamReport"         Private/ViewCutCapacityTests.cpp)
maho_add_contract_test("DepthRaster.Boundaries"          Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.Coverage"            Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.Clip"                Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.Mask"                Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.Submission"          Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.Capabilities"        Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.Deployment"          Private/DepthRasterInspectionTests.cpp)
maho_add_contract_test("DepthRaster.Occlusion"           Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.OcclusionCoverage"   Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.OcclusionEdges"      Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.OcclusionHistory"    Private/DepthRasterTests.cpp)
maho_add_contract_test("DepthRaster.OcclusionRetirement" Private/DepthRasterTests.cpp)
maho_add_contract_test("HybridRaster.Partition"           Private/HybridRasterTests.cpp)
maho_add_contract_test("HybridRaster.Boundaries"          Private/HybridRasterTests.cpp)
maho_add_contract_test("HybridRaster.Perspective"         Private/HybridRasterTests.cpp)
maho_add_contract_test("HybridRaster.Coverage"            Private/HybridRasterTests.cpp)
maho_add_contract_test("HybridRaster.Temporal"            Private/HybridRasterTests.cpp)
maho_add_contract_test("HybridRaster.Submission"          Private/HybridRasterTests.cpp)
maho_add_contract_test("HybridRaster.Deployment"          Private/DepthRasterInspectionTests.cpp)
maho_add_contract_test("VisibilityOrder.Ties"              Private/VisibilityOrderTests.cpp)
maho_add_contract_test("VisibilityOrder.Merge"             Private/VisibilityOrderTests.cpp)
maho_add_contract_test("VisibilityOrder.DepthPriority"     Private/VisibilityOrderTests.cpp)
maho_add_contract_test("VisibilityOrder.Temporal"          Private/VisibilityOrderTests.cpp)
maho_add_contract_test("VisibilityOrder.Capacity"          Private/VisibilityOrderTests.cpp)
maho_add_contract_test("RasterDepthAgreement.Fold"             Private/RasterDepthAgreementTests.cpp)
maho_add_contract_test("RasterDepthAgreement.FoldReversed"     Private/RasterDepthAgreementTests.cpp)
maho_add_contract_test("RasterDepthAgreement.Domains"          Private/RasterDepthAgreementTests.cpp)
maho_add_contract_test("RasterDepthAgreement.Adjacent"         Private/RasterDepthAgreementTests.cpp)
maho_add_contract_test("RasterDepthAgreement.Oblique"          Private/RasterDepthAgreementTests.cpp)
maho_add_contract_test("SurfaceResolve.Winners"             Private/SurfaceResolveTests.cpp)
maho_add_contract_test("SurfaceResolve.Attributes"          Private/SurfaceResolveTests.cpp)
maho_add_contract_test("SurfaceResolve.Perspective"         Private/SurfaceResolveTests.cpp)
maho_add_contract_test("SurfaceResolve.Thin"                Private/SurfaceResolveTests.cpp)
maho_add_contract_test("SurfaceResolve.Batches"             Private/SurfaceResolveTests.cpp)
maho_add_contract_test("SurfaceResolve.Submission"          Private/SurfaceResolveTests.cpp)
maho_add_contract_test("SurfaceResolve.Deployment"          Private/DepthRasterInspectionTests.cpp)
maho_add_contract_test("DirectLighting.Units"               Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.Cones"               Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.Radius"              Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.Facing"              Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.MissingNormal"       Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.Domain"              Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.Overflow"            Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.Submission"          Private/DirectLightingTests.cpp)
maho_add_contract_test("DirectLighting.Deployment"          Private/DepthRasterInspectionTests.cpp)
maho_add_contract_test("ShadowVisibility.Directional"     Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.Local"           Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.Movement"        Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.Facing"          Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.Mask"            Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.MaskWords"       Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.Reuse"           Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.Submission"      Private/ShadowVisibilityTests.cpp)
maho_add_contract_test("ShadowVisibility.Deployment"      Private/DepthRasterInspectionTests.cpp)
maho_add_contract_test("ShadowHierarchy.Capacity"         Private/ShadowHierarchyTests.cpp)
maho_add_contract_test("ShadowHierarchy.Sparse"           Private/ShadowHierarchyTests.cpp)
maho_add_contract_test("ShadowHierarchy.Overlap"          Private/ShadowHierarchyTests.cpp)
maho_add_contract_test("ShadowHierarchy.Order"            Private/ShadowHierarchyTests.cpp)
maho_add_contract_test("ShadowHierarchy.Boundary"         Private/ShadowHierarchyTests.cpp)
maho_add_contract_test("ShadowHierarchy.Submission"       Private/ShadowHierarchyTests.cpp)
maho_add_contract_test("VirtualShadowMap.Pages"          Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.Coverage"       Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.Mask"           Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.Submission"     Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.Budget"         Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.SmrtPenumbra"   Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.SmrtBoundary"   Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.SmrtParameters" Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.NormalBias"     Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.DynamicCacheIsolation"  Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.PerBoundsOldAndNew"     Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("VirtualShadowMap.DynamicRoamCombination" Private/VirtualShadowMapTests.cpp)
maho_add_contract_test("IndirectLighting.Hemisphere"     Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Facing"         Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Pole"           Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Mask"           Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.MissingNormal"  Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Composition"    Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Submission"     Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Production"     Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Fault"          Private/IndirectLightingTests.cpp)
maho_add_contract_test("IndirectLighting.Deployment"     Private/DepthRasterInspectionTests.cpp)
maho_add_contract_test("LightScene.Publication"          Private/LightSceneTests.cpp)
maho_add_contract_test("LightScene.Validation"           Private/LightSceneTests.cpp)
maho_add_contract_test("LightScene.Submission"           Private/LightSceneTests.cpp)
maho_add_contract_test("LightGrid.Candidates"            Private/LightGridTests.cpp)
maho_add_contract_test("LightGrid.Overflow"              Private/LightGridTests.cpp)
maho_add_contract_test("LightGrid.Submission"            Private/LightGridTests.cpp)
maho_add_contract_test("LightGrid.Deployment"            Private/LightGridInspectionTests.cpp)
maho_add_contract_test("ViewStreaming.Batches"           Private/ViewStreamingTests.cpp)
maho_add_contract_test("ViewStreaming.Pending"           Private/ViewStreamingTests.cpp)
maho_add_contract_test("ViewStreaming.Supersede"         Private/ViewStreamingTests.cpp)
maho_add_contract_test("ViewStreaming.Heat"              Private/ViewStreamingTests.cpp)
maho_add_contract_test("ViewStreaming.Cancel"            Private/ViewStreamingTests.cpp)
maho_add_contract_test("ViewStreaming.Weights"           Private/ViewStreamingTests.cpp)
maho_add_contract_test("ViewStreaming.Reject"            Private/ViewStreamingTests.cpp)
maho_add_contract_test("GpuScene.Submission"             Private/GpuSceneTests.cpp)
maho_add_contract_test("GpuScene.Validation"             Private/GpuSceneTests.cpp)
maho_add_contract_test("GpuScene.World"                  Private/GpuSceneWorldTests.cpp)
maho_add_contract_test("GpuScene.Changes"                Private/GpuSceneWorldTests.cpp)
maho_add_contract_test("GpuScene.Catalog"                Private/GpuSceneWorldTests.cpp)
maho_add_contract_test("GpuScene.Deployment"             Private/GpuSceneInspectionTests.cpp)
maho_add_contract_test("GpuScene.NoTextures"             Private/GpuSceneInspectionTests.cpp)
maho_add_contract_test("GpuScene.JitterPackAndViewContract" Private/GpuSceneJitterTests.cpp)
maho_add_contract_test("GpuScene.JitterRasterAndReconstruct" Private/GpuSceneJitterTests.cpp)
maho_add_contract_test("PostProcess.TaaStaticReprojectionZeroMotion" Private/PostProcessTaaTests.cpp)
maho_add_contract_test("PostProcess.TaaMotionReprojectionAnalytic" Private/PostProcessTaaTests.cpp)
maho_add_contract_test("PostProcess.TaaHaltonAndVarianceClip" Private/PostProcessTaaTests.cpp)
maho_add_contract_test("PostProcess.TaaGpuEdgeConvergenceAndMultiView" Private/PostProcessTaaTests.cpp)
maho_add_contract_test("Importer.RenderSceneIndex"       Private/RenderSceneIndexTests.cpp)
maho_add_contract_test("Importer.RenderSceneIndexFields" Private/RenderSceneIndexTests.cpp)
maho_add_contract_test("Importer.RenderSceneIndexReferences" Private/RenderSceneIndexTests.cpp)
maho_add_contract_test("Importer.RenderSceneIndexWire"   Private/RenderSceneIndexTests.cpp)
maho_add_contract_test("Importer.RenderSceneDeployment"  Private/RenderSceneDeploymentTests.cpp)
maho_add_contract_test("GamePlayer.RenderSceneDeployment" Private/RenderSceneDeploymentTests.cpp)
maho_add_contract_test("GamePlayer.RenderDerivation"   Private/RenderDerivationTests.cpp)
maho_add_contract_test("Importer.RenderDerivationUsage" Private/RenderDerivationTests.cpp)
maho_add_contract_test("Importer.RenderDerivationBatch" Private/RenderDerivationTests.cpp)
maho_add_contract_test("World.EntityIdentity"          Private/EntityIdentityContractTests.cpp)
maho_add_contract_test("World.PartitionQuery"          Private/WorldPartitionQueryTests.cpp)
maho_add_contract_test("Simulation.Spatial"            Private/SimulationSpatialTests.cpp)
maho_add_contract_test("Importer.SimulationOnly"       Private/ProjectImporterIntegrityTests.cpp)
maho_add_contract_test("Importer.ProjectIntegrity"     Private/ProjectImporterIntegrityTests.cpp)
maho_add_contract_test("Simulation.StepMetrics"       Private/SimulationMetricsTests.cpp)
maho_add_contract_test("World.CommandOrder"            Private/WorldCommandOrderTests.cpp)
maho_add_contract_test("World.HierarchyCommit"         Private/WorldHierarchyCommitTests.cpp)
maho_add_contract_test("Script.GameplayContract"       Private/ScriptGameplayContractTests.cpp)
maho_add_contract_test("Simulation.Player"             Private/GamePlayerHonestReportingTests.cpp)
maho_add_contract_test("GamePlayer.HonestReporting"    Private/GamePlayerHonestReportingTests.cpp)

# The two acceptance cases own the long budget; everything else keeps the mechanism budget.
if(TEST "Importer.ProjectIntegrity")
	set_tests_properties("Importer.ProjectIntegrity" PROPERTIES
		TIMEOUT "${MAHO_CONTRACT_IMPORT_TEST_TIMEOUT}")
endif()
if(TEST "GamePlayer.HonestReporting")
	set_tests_properties("GamePlayer.HonestReporting" PROPERTIES
		TIMEOUT "${MAHO_CONTRACT_PLAYER_TEST_TIMEOUT}")
endif()

# ── Screen-space occlusion: GTAO with a bent normal and contact shadows ──────────────────────────
maho_add_contract_test("ScreenSpaceOcclusion.GtaoOpenPlaneAndCorner"     Private/ScreenSpaceOcclusionTests.cpp)
maho_add_contract_test("ScreenSpaceOcclusion.ContactShadowOccluderAndOpen" Private/ScreenSpaceOcclusionTests.cpp)
maho_add_contract_test("ScreenSpaceOcclusion.DisabledEquivalence"        Private/ScreenSpaceOcclusionTests.cpp)
maho_add_contract_test("ScreenSpaceOcclusion.IndirectAndContactCompose"  Private/ScreenSpaceOcclusionTests.cpp)
maho_add_contract_test("ScreenSpaceOcclusion.ValidationAndSubmission"    Private/ScreenSpaceOcclusionTests.cpp)

# ── The host the acceptance case drives ─────────────────────────────────────────────────────────
#
# `GamePlayer.HonestReporting` spawns `MahoGamePlayer.exe` from THIS executable's directory, so building
# the suite without the host would produce a binary whose acceptance row can only fail. The dependency is
# guarded because `Tests/` must stay configurable in a tree where the player target does not exist (a
# minimal engine build); in the real tree it is always present and `ALL_BUILD` builds it anyway.
if(TARGET MahoGamePlayer)
	add_dependencies(MahoEngineContractTests MahoGamePlayer)
endif()

# ── The suite's own GUARDS ──────────────────────────────────────────────────────────────────────
#
# These two rows grade the INSTRUMENT, not a mechanism. Without them a broken framework has one failure
# mode that looks exactly like success: assertions that record nothing, and a selection that matches no
# case and therefore runs nothing.
#
# `Guard.EmptySelectionFails` -- `Main.cpp` with NO case argument must print the refusal and exit 2. It is a
#   `PASS_REGULAR_EXPRESSION`, not a `WILL_FAIL`: the point is not "a non-zero code came back" (a crash
#   also does that), it is "the EMPTY SELECTION was refused by name", and the matching text is the only
#   evidence of that. An empty run can therefore never be mistaken for a green one.
add_test(NAME "Guard.EmptySelectionFails" COMMAND MahoEngineContractTests)
set_tests_properties("Guard.EmptySelectionFails" PROPERTIES
	TIMEOUT "${MAHO_CONTRACT_TEST_TIMEOUT}"
	PASS_REGULAR_EXPRESSION "no case selected -- an empty selection is an error, never a pass"
)

# `Guard.AssertionFailureIsReported` -- `--self-test-assertion` records two deliberate failures and must
#   report BOTH (`recorded=1 failures=2`) and exit 1. A framework whose `MAHO_TEST_CHECK` had become a
#   no-op would print `recorded=0`, so this row goes red exactly when the assertions stop working.
add_test(NAME "Guard.AssertionFailureIsReported" COMMAND MahoEngineContractTests --self-test-assertion)
set_tests_properties("Guard.AssertionFailureIsReported" PROPERTIES
	TIMEOUT "${MAHO_CONTRACT_TEST_TIMEOUT}"
	PASS_REGULAR_EXPRESSION "\\[  SELFTEST \\] recorded=1 failures=2"
	# Belt and braces: a self-test that somehow RAN a real case would mean the argument parsing fell
	# through, which is a different bug and must not be hidden behind a matching self-test line.
	FAIL_REGULAR_EXPRESSION "\\[       OK \\]"
)

# ── Wave 1B: per-pixel motion vectors and the dynamic TAA / TSR resolve ─────────────────────────────
maho_add_contract_test("GpuScene.MotionVectorCameraAndMovingObject" Private/MotionVectorTsrTests.cpp)
maho_add_contract_test("PostProcess.TaaDynamicAntiGhostingAndDisocclusion" Private/MotionVectorTsrTests.cpp)

# ── Wave 1D: physical sky aerial perspective and Froxel volumetric fog ────────────────────────────
maho_add_contract_test("Atmosphere.SkyAndVolumetricFogDevice" Private/AtmosphereVolumetricFogTests.cpp)

# ── Wave 2M: GPU-driven full PBR material shading ─────────────────────────────────────────────────
# The six cases drive the real Vulkan headless device through the compact
# Material GBuffer publication and the UE 5.6 PBR BxDF direct/indirect paths,
# each verified against the CPU double-precision oracle.
maho_add_contract_test("GpuScenePbrMaterial.LegacyByteIdentical"              Private/GpuScenePbrMaterialTests.cpp)
maho_add_contract_test("GpuScenePbrMaterial.AlbedoTextureModulation"          Private/GpuScenePbrMaterialTests.cpp)
maho_add_contract_test("GpuScenePbrMaterial.NormalMapPerturbation"            Private/GpuScenePbrMaterialTests.cpp)
maho_add_contract_test("GpuScenePbrMaterial.MetallicRoughnessEnergyConservation" Private/GpuScenePbrMaterialTests.cpp)
maho_add_contract_test("GpuScenePbrMaterial.EmissiveAndUnlit"                 Private/GpuScenePbrMaterialTests.cpp)
maho_add_contract_test("GpuScenePbrMaterial.TwoSidedFoliageAndClearCoat"      Private/GpuScenePbrMaterialTests.cpp)
# ── Wave 2A: real-time sky IBL, Hi-Z SSR and single-bounce SSGI ───────────────────────────────────
maho_add_contract_test("GpuScene.IblShAndPrefilter"          Private/ScreenSpaceReflectionsGiTests.cpp)
maho_add_contract_test("GpuScene.SsrMirrorHitAndIblFallback" Private/ScreenSpaceReflectionsGiTests.cpp)
maho_add_contract_test("GpuScene.SsgiColorBleedBounce"       Private/ScreenSpaceReflectionsGiTests.cpp)
maho_add_contract_test("GpuScene.SsrSsgiDisabledEquivalence" Private/ScreenSpaceReflectionsGiTests.cpp)
maho_add_contract_test("GpuScene.PbrMaterialReflectionLinkage" Private/ScreenSpaceReflectionsGiTests.cpp)

# The off-switch equivalence case drives the project-side scene pipeline, whose
# implementation is not part of the host executable the case links against.
target_sources(MahoEngineContractTests PRIVATE
	"${CMAKE_SOURCE_DIR}/Projects/DefaultGame/App/MahoGamePlayer/Private/RenderScenePipeline.cpp")

# ── Wave 2A / MSVC Debug COFF section limit ──────────────────────────────────────────────────────
#
# `ScreenSpaceReflectionsGiTests.cpp` compiles four device-level Wave 2A cases in one translation
# unit; in `runtime-debug` the COMDAT section count of that object exceeds the classic COFF limit
# (MSVC `error C1128`, "number of sections exceeded object file format limit: compile with /bigobj").
# `/bigobj` raises the object-file section limit; it suppresses no diagnostic, so R5/R6 are untouched.
set_source_files_properties(Private/ScreenSpaceReflectionsGiTests.cpp PROPERTIES
	COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/bigobj>")
# ── Wave 2B: local Point/Spot virtual shadow maps and sorted forward translucency / water ───────
maho_add_contract_test("LocalVsm.PointLightShadow"        Private/LocalVsmAndTranslucentTests.cpp)
maho_add_contract_test("LocalVsm.SpotLightShadow"         Private/LocalVsmAndTranslucentTests.cpp)
maho_add_contract_test("Translucent.DepthSortBlendRefract" Private/LocalVsmAndTranslucentTests.cpp)
maho_add_contract_test("Translucent.WaterBeerLambertAndFog" Private/LocalVsmAndTranslucentTests.cpp)
maho_add_contract_test("Wave2B.OffSwitchByteEquivalence"   Private/LocalVsmAndTranslucentTests.cpp)
# ── Wave 2C: physical Bloom / UE histogram exposure / ACES 32^3 LUT / true low-resolution TSR / AAA preset ──
maho_add_contract_test("PostProcess.PhysicalBloomEnergyAndSpread" Private/PostProcessAcesBloomTsrTests.cpp)
maho_add_contract_test("PostProcess.HistogramAutoExposureConvergence" Private/PostProcessAcesBloomTsrTests.cpp)
maho_add_contract_test("PostProcess.AcesFilmicLutCurveAndRolloff" Private/PostProcessAcesBloomTsrTests.cpp)
maho_add_contract_test("PostProcess.TsrLowResUpscale67To100" Private/PostProcessAcesBloomTsrTests.cpp)
maho_add_contract_test("PostProcess.QualityPresetAaaEndToEnd" Private/PostProcessAcesBloomTsrTests.cpp)
# ── Wave 2D: GPU skinning (4-bone LBS) and foliage wind WPO ──────────────────────────────────────
maho_add_contract_test("GpuScene.GpuSkinningLbsPrecision"      Private/GpuSkinningWpoTests.cpp)
maho_add_contract_test("GpuScene.FoliageWindWpoPhaseAndNormal" Private/GpuSkinningWpoTests.cpp)
maho_add_contract_test("GpuScene.DeformedMotionVectorAndTaaAntiGhosting" Private/GpuSkinningWpoTests.cpp)
maho_add_contract_test("GpuScene.VsmDeformedDynamicZeroStaticRedraw" Private/GpuSkinningWpoTests.cpp)
# ── Wave 3A: Nanite terrain tile border locking / heightfield + Runtime Virtual Texture ──────────
maho_add_contract_test("Terrain.NaniteTileBorderLockingAndHeightfield" Private/NaniteTerrainRvtTests.cpp)
maho_add_contract_test("VirtualTexture.RvtFeedbackBakeLruAndBlendDevice" Private/NaniteTerrainRvtTests.cpp)
maho_add_contract_test("Terrain.DisabledZeroRegression" Private/NaniteTerrainRvtTests.cpp)
