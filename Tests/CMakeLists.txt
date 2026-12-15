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
# Loaded anonymously by the simulation suite. Do not link the backend import library.
add_dependencies(MahoEngineContractTests PhysicsPhysX SceneMirror)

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
	Components
	Log.Interfaces
	Config.Interfaces
	ECS.Interfaces
	Asset.Interfaces
	StandardAssets.Interfaces
	WorldPartition.Interfaces
	Physics.Interfaces
	GameWorld.Interfaces
	SceneMirror.Interfaces
	RHI.Interfaces
	Render.Interfaces
	ShaderProgram.Interfaces
	Material.Interfaces
	RenderKit.Interfaces
	Atmosphere.Interfaces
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
maho_add_contract_test("World.Navigation"                   Private/NavigationTests.cpp)
maho_add_contract_test("World.Locomotion"                   Private/LocomotionTests.cpp)
maho_add_contract_test("World.PoseReplication"              Private/PoseReplicationTests.cpp)
maho_add_contract_test("World.NavigationWorld"              Private/NavigationWorldTests.cpp)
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
