# L3 pure-mechanism plugin (`WorldPartition.dll`): the large-world partitioning decision layer.
#
# What it owns: the grid / level / cell mathematics, the five-state streaming state machine with its
# deterministic ordering and per-class budget gates, the data-layer parent-chain `min` evaluator, the
# LWC double-precision world-origin tracker and the spatial lease + revision-CAS table.
#
# What it does NOT own (five hard rules, auditable by grep):
#   - it never includes `<ECS/...>`, `<Asset/...>`, `<Reflect/...>`, `<Archive/...>`, `<RHI/...>`,
#     `<Render/...>`, `<Components/...>`, `<GameWorld/...>`, `<Transaction/...>` or `<Windows.h>`;
#   - it never touches the filesystem, creates a thread, or asks for a GPU;
#   - it knows no `FEntity` / `FAssetGuid` semantics -- the only way out is `ICellActivationSink`.
#
# Build dependencies are header-only include paths ONLY (`Math` for the value vectors, `Log.Interfaces`
# for the module's single start-up line), so `dumpbin /DEPENDENTS WorldPartition.dll` is exactly
# `MahoCore.dll + KERNEL32.dll + MSVC CRT`, and the plugin installs in a `--headless` CLI process.
maho_add_plugin(
	NAME WorldPartition
	TYPE Runtime
	HEADERS
		Public/WorldPartition/WorldPartitionTypes.h
		Public/WorldPartition/IWorldPartition.h
		Public/WorldPartition/ISpatialLease.h
		# Wave 2C / W2C.2: the LevelInstance / PackedLevelActor cluster packer. Header-only and pure
		# (Math + the standard library), so `WorldPartition.Interfaces` stays include-paths-only and
		# `GameWorld.dll` reuses the same instancing-merge math without a new `.lib` import.
		Public/WorldPartition/LevelInstancePacker.h
		Private/DataLayerEvaluator.h
		Private/OriginRebaseEventRing.h
		Private/SpatialHash.h
		Private/SpatialLeaseManager.h
		Private/StreamingStateMachine.h
		Private/WorldOriginTracker.h
		Private/WorldPartitionService.h
	SOURCES
		Private/DataLayerEvaluator.cpp
		Private/SpatialHash.cpp
		Private/SpatialLeaseManager.cpp
		Private/StreamingStateMachine.cpp
		Private/WorldOriginTracker.cpp
		Private/WorldPartitionService.cpp
		Private/WorldPartitionModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
