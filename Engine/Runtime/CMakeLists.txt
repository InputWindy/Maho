# MahoRuntime is the thin host shell and sits BELOW every plugin: it may only see `MahoCore`.
# It must never see Platform / Config / Log (or Math / RHI / Render / Scene / World). The root
# `CMakeLists.txt` therefore configures `Engine/Runtime` BEFORE `Plugins/` -- the layer order is the
# dependency order, and a plugin include here would fail to compile instead of silently coupling.
maho_add_plugin(
	NAME    MahoRuntime
	TYPE    Runtime
	HEADERS
		Public/Runtime/ICompute.h
		Public/Runtime/ComputeGraph.h
		Public/Runtime/ComputeHistory.h
		Public/Runtime/ComputeProfile.h
		Public/Runtime/CommandLine.h
		Public/Runtime/FrameClock.h
		Public/Runtime/EngineRuntime.h
	SOURCES
		Private/ComputeHost.cpp
		Private/ComputeHost.h
		Private/ComputeExecution.cpp
		Private/ComputeExecution.h
		Private/ComputePlanner.cpp
		Private/ComputePlanner.h
		Private/CommandLine.cpp
		Private/FrameClock.cpp
		Private/EngineRuntime.cpp
)