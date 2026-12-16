/// @file
/// @brief MahoCore aggregate header.
#pragma once

// Base
#include <Core/Base/Export.h>
#include <Core/Base/Fatal.h>
#include <Core/Base/TypeList.h>
#include <Core/Base/TypeToken.h>
#include <Core/Base/UniqueFunction.h>

// Module (runtime anonymous DLL install / uninstall + topological batch + shadow-copy + service locator)
#include <Core/Module/Assembly.h>
#include <Core/Module/Module.h>
#include <Core/Module/ServiceRegistry.h>

// Memory (process-wide FMemory + pluggable IMalloc + per-tag accounting + frame arena + object pool)
#include <Core/Memory/FrameArena.h>
#include <Core/Memory/Memory.h>
#include <Core/Memory/PoolAllocator.h>

// Task (work-stealing pool + affinity server + decentralized atomic DAG + zero-macro dependencies + trace)
#include <Core/Task/Access.h>
#include <Core/Task/AccessLedger.h>
#include <Core/Task/EventChannel.h>
#include <Core/Task/TaskBuffer.h>
#include <Core/Task/TaskBuilder.h>
#include <Core/Task/TaskGraph.h>
#include <Core/Task/TaskHandle.h>
#include <Core/Task/TaskSystem.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/ThreadedServer.h>
#include <Core/Task/WorkerPool.h>
