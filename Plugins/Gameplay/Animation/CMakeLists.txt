# `Animation.dll` -- skeletal animation mechanism: skeleton/sequence assets, the quaternion codecs,
# the pure-pose solvers (blend, layered blend, additive, inertialization, two-bone IK, FABRIK, motion
# matching, CPU linear blend skinning) and the flat declarative graph evaluator.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Animation.dll`):
#   INTERFACE_DEPS  Math              (`FVec3` / `FQuat` / `FMat4` in every public signature)
#   PRIVATE_DEPS    Log.Interfaces    (the log macros resolve through the service registry: header
#                                      only, so the log plugin is absent-safe and link-free)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names no `Physics`, `Render`, `RHI`, `ECS`, `UI`, `Asset` or
# `NanoMesh` interface, and no source includes such a header. Every algorithm is pure CPU & pure
# header, so the plugin installs, hot-reloads and unloads in a headless CLI process with no GPU, no
# window and no renderer -- which is exactly where its determinism tests run.
#
# The three public headers form one frozen contract:
#   AnimationTypes.h  values + codecs + every golden-value solver (callable without any service)
#   AnimGraphIR.h     the typed, flat, topologically sorted graph IR (never a bytecode VM)
#   IAnimation.h      the anonymous `IAnimationService` + `GetAnimationService()`
maho_add_plugin(
	NAME Animation
	TYPE Runtime
	HEADERS
		Public/Animation/AnimationTypes.h
		Public/Animation/AnimGraphIR.h
		Public/Animation/AnimationWave3.h
		Public/Animation/IAnimation.h
	SOURCES
		Private/AnimationModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
