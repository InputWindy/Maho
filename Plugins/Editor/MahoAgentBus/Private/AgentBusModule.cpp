/// @file
/// @brief `MahoAgentBus.dll` (`TYPE Editor`) -- the in-engine high-concurrency multi-agent bus.
///
/// The plugin is three pieces, each with exactly one job:
///   1. **`Private/IocpServer.h`**: the WIRE. A real Windows I/O Completion Port with 2-4 fixed worker
///      threads, one in-flight `WSASend` per socket, TCP reassembly and a `< 100 ms` teardown.
///   2. **`Private/SpatialScheduler.h`**: the WORLD MODEL of the scheduler -- the cell grid, the soft
///      spatial leases, the OCC revisions and the per-session incremental undo stacks.
///   3. **this file**: the PIPELINE. It drains the IOCP queues at the host's FRAME SAFETY POINT and runs
///      the three phases (`A` parallel reads -> `B` disjoint spatial write components -> `C` thin commit).
///
/// Why the split matters: the IOCP threads and the frame thread never share a mutable engine object.
/// The transport only appends finished frames to a queue; `PumpFrame` is called by the host AFTER it
/// waited its task system, so the pipeline is the only writer of the ECS and the terrain. That is what
/// makes 100 concurrent agents produce ZERO data races without a single lock around world state.
///
/// Purity (verified with `dumpbin /DEPENDENTS MahoAgentBus.dll`): `MahoCore.dll + WS2_32.dll + CRT +
/// KERNEL32.dll`. Every dependency in `CMakeLists.txt` is a header-only `*.Interfaces` target (include
/// paths, never a plugin `.lib`); `Terrain` / `PCGScatter` / `GameWorld` are resolved through
/// `Maho::GetService<T>()` at CALL time, so an uninstalled plugin degrades to a clean `Unsupported`
/// reply instead of a load-time requirement. The only OS library is the private `ws2_32`.
#include <MahoAgentBus/IAgentBus.h>

#include <Archive/IArchive.h>
#include <Asset/IAsset.h>
#include <Core/Base/TypeToken.h>
#include <Core/Memory/Memory.h>
#include <Core/Module/Module.h>
#include <Core/Task/TaskSystem.h>
#include <Core/Task/WorkerPool.h>
#include <GameWorld/EntityEditContract.h>
#include <GameWorld/IGameWorld.h>
#include <Log/ILog.h>
#include <PCGScatter/IPCGScatter.h>
#include <Platform/IPlatform.h>
#include <Reflect/IReflect.h>
#include <Render/IRender.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
#include <Terrain/ITerrain.h>

#include "AgentPerfCollector.h"
#include "IocpServer.h"
#include "SpatialScheduler.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

using Maho::FAgentBusConfig;
using Maho::FAgentBusFrameContext;
using Maho::FAgentBusLeaseInfo;
using Maho::FAgentBusStats;
using Maho::AgentBus::EMaspLeaseModeType;
using Maho::AgentBus::EMaspMessageType;
using Maho::AgentBus::EMaspPlayActionType;
using Maho::AgentBus::EMaspScriptModeType;
using Maho::AgentBus::EMaspStagingActionType;
using Maho::AgentBus::EMaspStagingStatusType;
using Maho::AgentBus::EMaspStatusType;
using Maho::AgentBus::EMaspUndoOpType;
using Maho::AgentBus::FAgentUndoRecord;
using Maho::AgentBus::FAgentUndoStack;
using Maho::AgentBus::FCellState;
using Maho::AgentBus::FIocpServer;
using Maho::AgentBus::FLeaseEntry;
using Maho::AgentBus::FMaspAssetReloadRequest;
using Maho::AgentBus::FMaspAssetScanContentRequest;
using Maho::AgentBus::FMaspCaptureKeyframeRecord;
using Maho::AgentBus::FMaspCaptureSequenceFrame;
using Maho::AgentBus::FMaspCaptureSequenceRequest;
using Maho::AgentBus::FMaspCaptureSequenceResult;
using Maho::AgentBus::FMaspChangedCellRecord;
using Maho::AgentBus::FMaspComponentPatchJsonRequest;
using Maho::AgentBus::FMaspComponentPatchJsonResult;
using Maho::AgentBus::FMaspEntityCreateRecord;
using Maho::AgentBus::FMaspEntityListRecord;
using Maho::AgentBus::FMaspEntityListRequest;
using Maho::AgentBus::FMaspEntityPatchRecord;
using Maho::AgentBus::FMaspFrameHeader;
using Maho::AgentBus::FMaspGenericResponse;
using Maho::AgentBus::FMaspHelloRequest;
using Maho::AgentBus::FMaspHelloResponse;
using Maho::AgentBus::FMaspInboundFrame;
using Maho::AgentBus::FMaspInputEventRecord;
using Maho::AgentBus::FMaspMaterialAssignSlotRequest;
using Maho::AgentBus::FMaspMaterialAssignSlotResult;
using Maho::AgentBus::FMaspPerfCaptureRequest;
using Maho::AgentBus::FMaspPlayControlRequest;
using Maho::AgentBus::FMaspPlayInjectInputRequest;
using Maho::AgentBus::FMaspPlayInjectInputResult;
using Maho::AgentBus::FMaspPrefabSpawnRecord;
using Maho::AgentBus::FMaspReader;
using Maho::AgentBus::FMaspScriptExecRequest;
using Maho::AgentBus::FMaspStagingActionRequest;
using Maho::AgentBus::FMaspStagingActionResult;
using Maho::AgentBus::FMaspStagingBeginRequest;
using Maho::AgentBus::FMaspStagingInfoRecord;
using Maho::AgentBus::FMaspWorldDeltaEvent;
using Maho::AgentBus::FMaspWorldLoadDirectoryRequest;
using Maho::AgentBus::FMaspWorldSaveDirtyRegionsRequest;
using Maho::AgentBus::FMaspWorldSaveDirtyRegionsResult;
using Maho::AgentBus::FMaspWriter;
using Maho::AgentBus::FStagingRecord;
using Maho::AgentBus::FStagingTable;
using Maho::AgentBus::FSpatialGrid;
using Maho::AgentBus::FWorldCellCoord;
using Maho::AgentBus::KMaspDefaultEntityListLimit;
using Maho::AgentBus::KMaspCaptureSequenceFramePrefixBytes;
using Maho::AgentBus::KMaspCaptureSequenceMaxFrames;
using Maho::AgentBus::KMaspEntityListRecordBytes;
using Maho::AgentBus::KMaspHeaderBytes;
using Maho::AgentBus::KMaspMaxDirectoryPathBytes;
using Maho::AgentBus::KMaspMaxEntityListLimit;
using Maho::AgentBus::KMaspMaxPayloadBytes;
using Maho::AgentBus::KMaspMaxSamplePoints;
using Maho::AgentBus::KMaspMaxStagingLabelBytes;
using Maho::AgentBus::KMaspMaxStagingRecords;
using Maho::AgentBus::KMaspPrefabSpawnRecordBytes;
using Maho::AgentBus::MaspDecodeAssetReloadRequest;
using Maho::AgentBus::MaspDecodeAssetScanContentRequest;
using Maho::AgentBus::MaspDecodeCaptureSequenceRequest;
using Maho::AgentBus::MaspDecodeComponentPatchJsonRequest;
using Maho::AgentBus::MaspDecodeEntityListRequest;
using Maho::AgentBus::MaspDecodeHelloRequest;
using Maho::AgentBus::MaspDecodeMaterialAssignSlotRequest;
using Maho::AgentBus::MaspDecodePlayControlRequest;
using Maho::AgentBus::MaspDecodePerfCaptureRequest;
using Maho::AgentBus::MaspDecodePlayInjectInputRequest;
using Maho::AgentBus::MaspDecodeScriptExecRequest;
using Maho::AgentBus::MaspDecodeStagingActionRequest;
using Maho::AgentBus::MaspDecodeStagingBeginRequest;
using Maho::AgentBus::MaspDecodeWorldLoadDirectoryRequest;
using Maho::AgentBus::MaspDecodeWorldSaveDirtyRegionsRequest;
using Maho::AgentBus::MaspEncodeCaptureSequenceResult;
using Maho::AgentBus::MaspEncodeFrame;
using Maho::AgentBus::MaspEncodeGenericResponse;
using Maho::AgentBus::MaspEncodeHeader;
using Maho::AgentBus::MaspEncodeHelloResponse;
using Maho::AgentBus::MaspEncodeWorldDeltaEvent;
using Maho::AgentBus::MaspEntityKey;
using Maho::AgentBus::MaspReadEntityCreateRecord;
using Maho::AgentBus::MaspReadEntityPatchRecord;
using Maho::AgentBus::MaspReadPrefabSpawnRecord;
using Maho::AgentBus::MaspUnpackEntityKey;
using Maho::AgentBus::MaspWriteComponentPatchJsonResult;
using Maho::AgentBus::MaspWriteEntityListRecord;
using Maho::AgentBus::MaspWriteJsonReply;
using Maho::AgentBus::MaspWriteMaterialAssignSlotResult;
using Maho::AgentBus::MaspWritePlayInjectInputResult;
using Maho::AgentBus::MaspWriteStagingActionResult;
using Maho::AgentBus::MaspWriteStagingInfoRecord;
using Maho::AgentBus::MaspWriteWorldLoadDirectoryResult;
using Maho::AgentBus::MaspWriteWorldSaveDirtyRegionsResult;

/// @brief Local alias for the performance window of M-F3 (`0x0066`), which lives in its own header.
namespace Perf = Maho::AgentBus::Perf;

/// @brief Absolute milliseconds on the monotonic clock (lease expiry is never wall-clock based).
[[nodiscard]] std::uint64_t AgentBusNowMs() noexcept
{
	return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// @brief Which category of terrain write one batch entry carries (`None` == not a terrain write).
enum class ETerrainWriteType : std::uint8_t
{
	None      = 0,
	Brush     = 1, ///< commutative additive delta
	SetHeight = 2, ///< revision-checked overwrite
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M-F1 shared helpers (free functions: they hold no scheduler state)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The reflection type id of a standard component, or `nullptr` for an unknown name.
///
/// `Mesh` is an accepted ALIAS of `MeshRender` because a compact agent prompt says "Mesh" while
/// `Components/StandardComponents.h` names the type `FMeshRenderComponent`; accepting both at the
/// protocol boundary is what keeps the wire from having two spellings for one component.
[[nodiscard]] const void* ResolveStandardComponentTypeId(std::string_view Name) noexcept
{
	if (Name == "Transform")
	{
		return Maho::TypeToken<Maho::FTransformComponent>();
	}
	if (Name == "Velocity")
	{
		return Maho::TypeToken<Maho::FVelocityComponent>();
	}
	if (Name == "MeshRender" || Name == "Mesh")
	{
		return Maho::TypeToken<Maho::FMeshRenderComponent>();
	}
	if (Name == "Camera")
	{
		return Maho::TypeToken<Maho::FCameraComponent>();
	}
	return nullptr;
}

/// @brief Appends one RFC-8259 JSON string literal (quoted and escaped).
inline void AppendJsonString(std::string& Out, std::string_view Text)
{
	Out.push_back('"');
	for (const char Character : Text)
	{
		switch (Character)
		{
		case '"':  Out += "\\\""; break;
		case '\\': Out += "\\\\"; break;
		case '\b': Out += "\\b"; break;
		case '\f': Out += "\\f"; break;
		case '\n': Out += "\\n"; break;
		case '\r': Out += "\\r"; break;
		case '\t': Out += "\\t"; break;
		default:
			if (static_cast<unsigned char>(Character) < 0x20u)
			{
				static constexpr char KHex[] = "0123456789abcdef";
				Out += "\\u00";
				Out.push_back(KHex[(static_cast<unsigned char>(Character) >> 4u) & 0x0Fu]);
				Out.push_back(KHex[static_cast<unsigned char>(Character) & 0x0Fu]);
			}
			else
			{
				Out.push_back(Character);
			}
			break;
		}
	}
	Out.push_back('"');
}

/// @brief Renders a list of relative paths as a compact JSON array (`["a","b"]`).
[[nodiscard]] inline std::string BuildJsonStringArray(const std::vector<std::string>& Values)
{
	std::string Json;
	Json.reserve(Values.size() * 24u + 2u);
	Json.push_back('[');
	for (std::size_t Index = 0; Index < Values.size(); ++Index)
	{
		if (Index != 0u)
		{
			Json.push_back(',');
		}
		AppendJsonString(Json, Values[Index]);
	}
	Json.push_back(']');
	return Json;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M-F2 free helpers: JSON scalars, the capture-sequence collector value types and the two decoders that
// are shared by more than one handler
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Appends `"key":` (the caller appends the value).
inline void AppendJsonKey(std::string& Out, std::string_view Key)
{
	AppendJsonString(Out, Key);
	Out.push_back(':');
}

/// @brief Appends a `true` / `false` literal.
inline void AppendJsonBool(std::string& Out, bool bValue)
{
	Out += bValue ? "true" : "false";
}

/// @brief Appends an unsigned integer (never quoted: it is a JSON number).
inline void AppendJsonUint(std::string& Out, std::uint64_t Value)
{
	Out += std::format("{}", Value);
}

/// @brief Appends a JSON number, mapping a NaN / infinity to `0` so the document stays RFC-8259 legal.
inline void AppendJsonNumber(std::string& Out, double Value)
{
	Out += std::isfinite(Value) ? std::format("{:.6f}", Value) : std::string("0");
}

/// @brief Bit 63 of a `RequestId` marks an id the BUS itself synthesized for one frame of a sequence.
///
/// Reserving one bit is what makes the interception in `SendAsyncReply` a single test:
///   - a client-chosen id can never collide (it owns `2^63 - 1` values, and bit 63 stays clear);
///   - the asynchronous encode worker keeps calling the ONE reply entry point it always called, so
///     `FAsyncCapturePool` needs no knowledge of sequences at all.
inline constexpr std::uint64_t KMaspInternalRequestMask = 0x8000000000000000ull;

/// @brief Bits 0..15 of a synthesized id carry the frame index (`frameCount <= 60` fits easily).
inline constexpr std::uint32_t KMaspInternalFrameShift = 16u;

/// @brief How many sequences may be in flight at once (bounds the DLL's own memory).
constexpr std::size_t KMaxActiveSequences = 16u;

/// @brief How long a sequence may stay un-collected before the pump answers it `BusyBackpressure`.
///
/// A 60-frame sequence at 60 fps is done in ~1 s of host time plus the encode tail; 30 s is two orders of
/// magnitude of slack, and the only way to reach it is a pool that stopped answering -- where a bounded
/// error is far better than a client waiting forever.
constexpr std::uint64_t KSequenceTimeoutMs = 30000u;

/// @brief How long one `PerfCaptureWindowReq` may stay open before it is answered with what it has.
///
/// A window is `warmupFrames + frames` frames of the HOST's loop, so 240 frames at 60 fps is four seconds
/// plus warmup. A host that stalls (a debugger breakpoint, a closed window) must still get an answer, and
/// a partial report with `status: completed` is far more useful than a client waiting forever -- the same
/// bounded-error rule `KSequenceTimeoutMs` applies to a capture sequence.
constexpr std::uint64_t KPerfCaptureTimeoutMs = 30000u;

/// @brief Fixed `dt` a `StepFrames` request without an explicit `dt` pins the simulation to.
constexpr double KDefaultFixedStepDt = 1.0 / 60.0;

/// @brief Hard cap on the `frames` field of one `PlayControlReq (StepFrames)` (a frame-budget bound).
constexpr std::uint32_t KMaxPlayStepFrames = 100000u;

/// @brief Builds the synthesized `RequestId` of ONE frame of sequence `SequenceId`.
[[nodiscard]] constexpr std::uint64_t MaspMakeInternalRequestId(std::uint64_t SequenceId,
	std::uint32_t FrameIndex) noexcept
{
	return KMaspInternalRequestMask
		| ((SequenceId & 0x007FFFFFFFFFFFFFull) << KMaspInternalFrameShift)
		| static_cast<std::uint64_t>(FrameIndex & 0xFFFFu);
}

/// @brief The sequence id carried by a synthesized `RequestId`.
[[nodiscard]] constexpr std::uint64_t MaspInternalSequenceId(std::uint64_t RequestId) noexcept
{
	return (RequestId >> KMaspInternalFrameShift) & 0x007FFFFFFFFFFFFFull;
}

/// @brief The frame index carried by a synthesized `RequestId`.
[[nodiscard]] constexpr std::uint32_t MaspInternalFrameIndex(std::uint64_t RequestId) noexcept
{
	return static_cast<std::uint32_t>(RequestId & 0xFFFFull);
}

/// @brief Strips the frame index, leaving `mask | (SequenceId << 16)` (the collector's map key).
[[nodiscard]] constexpr std::uint64_t MaspInternalRequestBase(std::uint64_t RequestId) noexcept
{
	return RequestId & ~static_cast<std::uint64_t>(0xFFFFull);
}

/// @brief One finished frame of a sequence, as the encode worker handed it back.
///
/// It IS the wire record (`AgentBus::FMaspCaptureSequenceFrame`), not a parallel copy: the collector stores
/// exactly what `MaspEncodeCaptureSequenceResult` serializes, so there is one definition of a frame and no
/// conversion that could drop a field.
using FSequenceFrame = Maho::AgentBus::FMaspCaptureSequenceFrame;

/// @brief One in-flight `CaptureSequenceReq`: the poses still to dispatch plus the frames already back.
///
/// The whole struct is owned by `FAgentBusModule::Sequences` and is only ever touched under
/// `FAgentBusModule::SequenceMutex`, which is a LEAF lock: no path takes it and then calls the capture
/// pool or the socket (see `PumpSequences` / `HandleSequenceFrameReply`). That ordering is what keeps the
/// transport and the pool from ever forming a lock cycle with it.
struct FSequenceCollector
{
	std::uint64_t BaseRequestId     = 0; ///< `mask | (SequenceId << 16)`
	std::uint32_t OriginalSessionId = 0;
	std::uint64_t OriginalRequestId = 0;
	std::uint64_t CreatedMs         = 0;

	std::uint32_t FrameCount = 0;
	std::uint32_t Width      = 0;
	std::uint32_t Height     = 0;
	std::uint8_t  Format     = 0;
	float         StepDt     = 0.0f; ///< `> 0` also arms one fixed simulation step per captured frame

	/// @brief `FrameCount * 6` floats: `(posX, posY, posZ, targetX, targetY, targetZ)` per frame.
	std::vector<float> Poses;

	std::uint32_t               NextFrameToDispatch = 0; ///< every index below this reached the pool
	std::uint32_t               CompletedFrames     = 0;
	std::vector<FSequenceFrame> Frames;
	std::vector<std::uint8_t>   bReceived;
};

/// @brief One pose the pump is about to hand to the host's capture pool (snapshotted OUTSIDE the lock).
struct FSequenceDispatch
{
	std::uint64_t BaseRequestId = 0;
	std::uint32_t FrameIndex    = 0;
	std::uint32_t SessionId     = 0;
	std::uint32_t Width         = 0;
	std::uint32_t Height        = 0;
	std::uint8_t  Format        = 0;
	float         Pose[6]       = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f }; ///< pos[3] then target[3]
};

/// @brief One in-flight `PerfCaptureWindowReq`: who to answer, how much detail, and when it started.
///
/// It is a plain value owned by the frame thread (`PumpFrame` opens it, `PumpPerfCapture` closes it), so
/// it needs no lock of its own -- exactly like the sequence collector's OWNER-side fields.
struct FPerfCapturePending
{
	bool          bActive          = false;
	std::uint32_t SessionId        = 0;
	std::uint64_t RequestId        = 0;
	std::uint32_t TopK             = 10;
	bool          bIncludeRawTrace = false;
	std::string   OutputPath;
	std::uint64_t CreatedMs        = 0;
};

/// @brief Parses the frozen per-frame body the pool produces:
///        `[u32 width][u32 height][u8 format][u8 pad[3]][u32 dataBytes][dataBytes...]`.
[[nodiscard]] inline bool MaspParseCaptureFrameBody(std::span<const std::byte> Body,
	std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::uint8_t& OutFormat,
	std::vector<std::byte>& OutData)
{
	FMaspReader   Reader(Body);
	std::uint32_t Width     = 0;
	std::uint32_t Height    = 0;
	std::uint32_t DataBytes = 0;
	std::uint8_t  Format    = 0;
	std::uint8_t  Pad0      = 0;
	std::uint8_t  Pad1      = 0;
	std::uint8_t  Pad2      = 0;
	if (!Reader.U32(Width) || !Reader.U32(Height) || !Reader.U8(Format) || !Reader.U8(Pad0)
		|| !Reader.U8(Pad1) || !Reader.U8(Pad2) || !Reader.U32(DataBytes))
	{
		return false;
	}
	const std::span<const std::byte> Data = Reader.Take(DataBytes);
	if (Data.size() != DataBytes || DataBytes == 0u || Width == 0u || Height == 0u)
	{
		return false;
	}
	OutWidth  = Width;
	OutHeight = Height;
	OutFormat = Format;
	OutData.assign(Data.begin(), Data.end());
	return true;
}

/// @brief Fills `OutPoses` with the `frameCount` interpolated camera poses the sequence asks for.
///
/// The interpolation is LINEAR between the two keyframes that bracket the frame's normalised time, which
/// is exactly what "3 camera keyframes, 12 frames" has to mean: a deterministic, reproducible camera
/// path that a client can predict byte for byte instead of "whatever an animation curve did".
inline void BuildSequencePoses(std::vector<FMaspCaptureKeyframeRecord> Keyframes,
	std::uint32_t FrameCount, std::vector<float>& OutPoses)
{
	std::stable_sort(Keyframes.begin(), Keyframes.end(),
		[](const FMaspCaptureKeyframeRecord& Left, const FMaspCaptureKeyframeRecord& Right)
		{ return Left.Time < Right.Time; });

	OutPoses.assign(static_cast<std::size_t>(FrameCount) * 6u, 0.0f);
	const std::size_t KeyframeCount = Keyframes.size();
	for (std::uint32_t FrameIndex = 0; FrameIndex < FrameCount; ++FrameIndex)
	{
		const float Time = (FrameCount <= 1u)
			? Keyframes.front().Time
			: (static_cast<float>(FrameIndex) / static_cast<float>(FrameCount - 1u));

		std::size_t Left  = 0;
		std::size_t Right = 0;
		for (std::size_t Index = 0; Index + 1u < KeyframeCount; ++Index)
		{
			if (Time >= Keyframes[Index].Time && Time <= Keyframes[Index + 1u].Time)
			{
				Left  = Index;
				Right = Index + 1u;
				break;
			}
			Right = Index + 1u;
		}
		if (Right <= Left || KeyframeCount == 1u)
		{
			Left  = 0;
			Right = 0;
		}

		float Alpha = 0.0f;
		if (Right != Left)
		{
			const float Span = Keyframes[Right].Time - Keyframes[Left].Time;
			if (Span > 1.0e-6f)
			{
				Alpha = (Time - Keyframes[Left].Time) / Span;
			}
			Alpha = (std::min)(1.0f, (std::max)(0.0f, Alpha));
		}

		const FMaspCaptureKeyframeRecord& From = Keyframes[Left];
		const FMaspCaptureKeyframeRecord& To   = Keyframes[Right];
		float* const                      Pose = OutPoses.data() + static_cast<std::size_t>(FrameIndex) * 6u;
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			Pose[Axis]     = From.CameraPos[Axis] + (To.CameraPos[Axis] - From.CameraPos[Axis]) * Alpha;
			Pose[Axis + 3] = From.CameraTarget[Axis]
				+ (To.CameraTarget[Axis] - From.CameraTarget[Axis]) * Alpha;
		}
	}
}

/// @brief Stable name of a log level (`"Trace"`..`"Critical"`), for the telemetry document.
[[nodiscard]] inline const char* LogLevelName(Maho::ELogLevel Level) noexcept
{
	switch (Level)
	{
	case Maho::ELogLevel::Trace:    return "Trace";
	case Maho::ELogLevel::Debug:    return "Debug";
	case Maho::ELogLevel::Info:     return "Info";
	case Maho::ELogLevel::Warn:     return "Warn";
	case Maho::ELogLevel::Error:    return "Error";
	case Maho::ELogLevel::Critical: return "Critical";
	}
	return "Unknown";
}

/// @brief The `JSON` document every `ScriptExecReq` answers with.
[[nodiscard]] inline std::string BuildScriptResultJson(const Maho::FScriptCallResult& Result)
{
	const char* ValueType = "nil";
	std::string Value;
	switch (Result.ReturnValue.Type)
	{
	case Maho::EScriptValueType::Bool:
		ValueType = "bool";
		Value     = Result.ReturnValue.BoolValue ? "true" : "false";
		break;
	case Maho::EScriptValueType::Int64:
		ValueType = "int";
		Value     = std::format("{}", Result.ReturnValue.IntValue);
		break;
	case Maho::EScriptValueType::Double:
		ValueType = "number";
		Value     = std::format("{}", Result.ReturnValue.DoubleValue);
		break;
	case Maho::EScriptValueType::String:
		ValueType = "string";
		Value     = Result.ReturnValue.StringValue;
		break;
	case Maho::EScriptValueType::Nil:
	default:
		break;
	}

	std::string Json;
	Json.reserve(96u + Value.size() + Result.ErrorMessage.size());
	Json.push_back('{');
	AppendJsonKey(Json, "succeeded");
	AppendJsonBool(Json, Result.bSucceeded);
	Json.push_back(',');
	AppendJsonKey(Json, "valueType");
	AppendJsonString(Json, ValueType);
	Json.push_back(',');
	AppendJsonKey(Json, "value");
	AppendJsonString(Json, Value);
	Json.push_back(',');
	AppendJsonKey(Json, "error");
	AppendJsonString(Json, Result.ErrorMessage);
	Json.push_back('}');
	return Json;
}

/// @brief One request, decoded once and then carried through the three phases.
struct FBatchEntry
{
	// ── identity (from the frame header) ─────────────────────────────────────────────────────────
	std::uint32_t          SessionId   = 0;
	std::uint64_t          RequestId   = 0;
	EMaspMessageType       MessageType = EMaspMessageType::GenericResponse;
	std::vector<std::byte> Payload;

	// ── decoded terrain write ────────────────────────────────────────────────────────────────────
	ETerrainWriteType         WriteType = ETerrainWriteType::None;
	Maho::FTerrainTexelRect   Rect{};
	std::vector<float>        Values;   ///< brush deltas, or the overwrite heights
	bool                      bHasSplat = false;
	std::vector<std::uint8_t> Splat;
	std::uint64_t             ExpectedRevision = 0;

	// ── decoded read-only work ──────────────────────────────────────────────────────────────────
	std::vector<float>     SamplePoints;   ///< `(x, z)` pairs for `TerrainSampleReq`
	std::vector<std::byte> ScatterParams;  ///< raw `PcgScatterCellReq` payload (parsed in phase A)
	std::vector<float>     SpawnPositions; ///< `PcgScatterCellReq` with `spawnEntities`: `(x,y,z)`

	// ── result (written exactly once per entry, from exactly one thread) ────────────────────────
	EMaspStatusType        Status        = EMaspStatusType::Ok;
	std::uint64_t          ReplyRevision = 0;
	std::vector<std::byte> ReplyBody;

	/// @brief The undo record this entry produced (built by the phase-B worker that applied it).
	FAgentUndoRecord Undo;

	/// @brief `true` once the reply has ALREADY been written to the socket (the handshake only).
	bool bAnswered = false;

	/// @brief `true` when `Status` / `ReplyBody` are final and no phase may touch this entry.
	bool bHasFinalReply = false;
};

/// @brief One live session: its hello state, its fair-drain queue and its OWN undo stack.
///
/// M-F1 adds two pieces of per-session state, both of them "what THIS agent has not published /
/// has already published":
///   - `ActiveStagingId` is the staging scope `StagingBeginReq` opened for this session. Every entity
///     the session creates afterwards is registered into it and is therefore NOT dirty yet.
///   - `DirtyEntities` is the set of entity keys this session created or modified and that are part of
///     the world (a merged staging entity enters it, an unstaged create enters it immediately). It is
///     exactly what `WorldSaveDirtyRegionsReq` writes with `saveAllFlag == 0`, and it is cleared on a
///     successful save -- so two agents saving two regions touch two disjoint file sets.
struct FSessionSlot
{
	std::uint32_t                 SessionId        = 0;
	std::string                   AgentName;
	bool                          bHelloComplete   = false;
	bool                          bPausedThisFrame = false;
	std::deque<FMaspInboundFrame> Queue;
	FAgentUndoStack               Undo;

	/// @brief The staging `StagingBeginReq` opened for this session (`0` == none).
	std::uint32_t ActiveStagingId = 0;

	/// @brief The entity keys (`MaspEntityKey`) this session published / modified and has not saved.
	std::unordered_set<std::uint64_t> DirtyEntities;
};

/// @brief A spatially connected component of write requests: the unit the pipeline runs in parallel.
struct FWriteComponent
{
	std::vector<std::size_t> Entries;
};

/// @brief How many components one frame may fan out on (a cap, not a target).
constexpr std::size_t KMaxWriteComponents = 256u;

/// @brief Per-frame chunk of the read-only fan-out (one ledger range claim for the whole phase).
constexpr std::size_t KReadGrain = 4u;

/// @brief Hard cap on the entities one `EntityBatch*Req` may carry.
constexpr std::uint32_t KMaxEntitiesPerRequest = 8192u;

/// @brief Hard cap on the instances returned by one `PcgScatterCellReq`.
constexpr std::uint32_t KMaxScatterInstancesReturned = 64u;

/// @brief Largest offscreen capture a `CaptureViewReq` may ask for (the pool's fixed RT size).
///
/// The budget lives HERE and not in the host because the transport validates the request before it ever
/// reaches the capture pool: a pool that had to re-validate would need a second, drifting copy of the
/// limit. `FAsyncCapturePool` allocates exactly these dimensions, so a larger request is a protocol error
/// (`BadRequest`), never a silent rescale.
constexpr std::uint32_t KMaxCaptureWidth  = 512u;
constexpr std::uint32_t KMaxCaptureHeight = 288u;

/// @brief Hard cap on the prefab instances one `EntityBatchSpawnPrefabReq` may create.
///
/// Far smaller than `KMaxEntitiesPerRequest` on purpose: one prefab is a whole node hierarchy, so 256
/// instances is already a few thousand entities -- and a single frame must stay inside its budget.
constexpr std::uint32_t KMaxPrefabSpawnsPerRequest = 256u;

/// @brief Hard cap on the entity list one `WorldSaveDirtyRegionsReq` hands to the partition writer.
constexpr std::uint32_t KMaxDirtySaveEntities = 65536u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The module
// ══════════════════════════════════════════════════════════════════════════════════════════════════

class FAgentBusModule final : public Maho::IModule, public Maho::IAgentBusService
{
public:
	// ── `IModule` ─────────────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IAgentBusService>(
				static_cast<Maho::IAgentBusService*>(this)))
		{
			return false;
		}
		MAHO_LOG_INFO("AgentBus",
			"IOCP agent bus ready: MASP/1 ({} B header, {} MiB payload cap), spatial cells + soft "
			"leases + OCC + per-session undo",
			static_cast<unsigned long long>(Maho::AgentBus::KMaspHeaderBytes),
			static_cast<unsigned long long>(Maho::AgentBus::KMaspMaxPayloadBytes / (1024u * 1024u)));
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		// MODULE BOUNDARY: the undo records hold terrain blocks and entity snapshots owned by THIS DLL's
		// allocator. They are dropped while the module is still mapped, before `Terrain.dll` /
		// `GameWorld.dll` unload, so no cross-DLL destructor can run against an unmapped image.
		StopServer();
		ReleaseAllSessions();
		(void)Context.Services.Unregister<Maho::IAgentBusService>(
			static_cast<Maho::IAgentBusService*>(this));
	}

	// ── `IAgentBusService`: lifecycle ─────────────────────────────────────────────────────────────

	[[nodiscard]] bool StartServer(const FAgentBusConfig& Config) override
	{
		StopServer();
		ConfigValue = Config;

		// The terrain shape is published in `HelloResponse`, so it must be known BEFORE the listener
		// opens: an agent that connects during startup still learns the same world.
		Maho::ITerrainService*     TerrainNow    = Maho::GetTerrain();
		const Maho::FTerrainConfig TerrainConfig = (TerrainNow != nullptr)
			? TerrainNow->GetConfig()
			: Maho::FTerrainConfig{};
		std::uint32_t Resolution = TerrainConfig.HeightmapResolution;
		if (TerrainNow != nullptr && TerrainNow->IsInitialized() && !TerrainNow->GetHeightmap().empty())
		{
			Resolution = static_cast<std::uint32_t>(
				std::lround(std::sqrt(static_cast<double>(TerrainNow->GetHeightmap().size()))));
		}
		Grid.Configure(Resolution, Config.CellTexels, TerrainConfig.WorldSizeX, TerrainConfig.WorldSizeZ);
		HeightScale = TerrainConfig.HeightScale;
		PendingCellBumps.assign(
			static_cast<std::size_t>(Grid.GetCellsX()) * Grid.GetCellsZ(), std::uint8_t{ 0 });

		// One capacity reservation for the life of the server: a 2,048-entry batch reallocates 12 times
		// per frame otherwise, and every entry owns half a dozen small vectors.
		const std::size_t MaxBatch = static_cast<std::size_t>((std::max)(1u, Config.MaxOpsPerFrame));
		Batch.reserve(MaxBatch);
		ReadIndices.reserve(MaxBatch);
		WriteIndices.reserve(MaxBatch);
		Components.reserve((std::min)(MaxBatch, KMaxWriteComponents));

#if defined(_WIN32)
		std::string Failure;
		if (!Server.Start(Config, Failure))
		{
			MAHO_LOG_ERROR("AgentBus", "StartServer failed: {}", Failure);
			return false;
		}
		ReleaseAllSessions();
		EntityRevisions.clear();
		WorldEpoch.store(0, std::memory_order_relaxed);
		Stats      = FAgentBusStats{};
		MAHO_LOG_INFO("AgentBus",
			"listening on {}:{} -- {}x{} cells ({} texels each) over a {}x{} height field",
			Config.BindAddress, static_cast<unsigned>(Server.GetBoundPort()),
			static_cast<unsigned long long>(Grid.GetCellsX()),
			static_cast<unsigned long long>(Grid.GetCellsZ()),
			static_cast<unsigned long long>(Grid.GetCellTexels()),
			static_cast<unsigned long long>(Grid.GetTerrainResolution()),
			static_cast<unsigned long long>(Grid.GetTerrainResolution()));
		return true;
#else
		MAHO_LOG_ERROR("AgentBus", "StartServer: the IOCP transport is Windows-only");
		return false;
#endif
	}

	void StopServer() override
	{
#if defined(_WIN32)
		Server.Stop();
#endif
	}

	[[nodiscard]] bool IsRunning() const noexcept override
	{
#if defined(_WIN32)
		return Server.IsRunning();
#else
		return false;
#endif
	}

	[[nodiscard]] std::uint16_t GetBoundPort() const noexcept override
	{
#if defined(_WIN32)
		return Server.GetBoundPort();
#else
		return 0;
#endif
	}

	// ── `IAgentBusService`: the frame safety point ────────────────────────────────────────────────

	std::size_t PumpFrame(FAgentBusFrameContext& InOutContext) override
	{
#if !defined(_WIN32)
		(void)InOutContext;
		return 0;
#else
		const auto PumpBegin = std::chrono::steady_clock::now();
		if (!Server.IsRunning())
		{
			return 0;
		}

		// The epoch the frame STARTED at: everything that increments it during this pump (terrain,
		// entities, prefabs, materials, staging, undo, a world load) is what earns the ONE
		// `WorldDeltaEvent` broadcast at the end of the frame.
		const std::uint64_t EpochAtFrameBegin = WorldEpoch.load(std::memory_order_relaxed);

		// Services are resolved per pump: a hot-unloaded `Terrain.dll` must never be dereferenced from
		// a stale pointer, and the registry is the only lifetime authority in this process.
		Maho::ITerrainService* TerrainNow = Maho::GetTerrain();
		Maho::IGameWorld*      WorldNow   = Maho::GetGameWorld();

		// ── 0) Sessions whose socket went away: drop their leases and their undo history.
		Server.DrainClosedSessions(ClosedSessions);
		for (const std::uint32_t SessionId : ClosedSessions)
		{
			ReleaseSession(SessionId);
		}
		ClosedSessions.clear();

		// ── 1) Drain the IOCP hand-off into the per-session fair queues.
		Server.DrainInbound(InboundFrames);
		for (FMaspInboundFrame& Frame : InboundFrames)
		{
			++Stats.TotalRequestsReceived;
			FSessionSlot& Slot = AcquireSession(Frame.SessionId);
			if (Slot.Queue.size() >= static_cast<std::size_t>((std::max)(1u, ConfigValue.MaxQueuePerSession)))
			{
				// Per-session backpressure: the frame is dropped and the peer is told to retry. That is
				// what stops ONE runaway agent from consuming the whole frame budget.
				++Stats.TotalBackpressureDrops;
				SendStatusReply(Frame.SessionId, Frame.RequestId, EMaspStatusType::BusyBackpressure,
					Frame.MessageType, 0, {});
				++Stats.TotalRequestsCompleted;
				continue;
			}
			Slot.Queue.push_back(std::move(Frame));
		}
		InboundFrames.clear();

		// ── 2) Phase 0: the fair drain (round robin, one request per session per round).
		Batch.clear();
		std::fill(PendingCellBumps.begin(), PendingCellBumps.end(), std::uint8_t{ 0 });
		// M-F3: advance the performance window by exactly one frame (and answer it when it is full).
		// It runs BEFORE the (possibly empty) drain for the same reason `PumpSequences` does: a frame with
		// no client traffic must still keep the window moving, so the `Batch.empty()` return cannot skip it.
		PumpPerfCapture();
		// M-F2: advance every in-flight capture SEQUENCE by one pose BEFORE the (possibly empty) drain.
		// It sits here on purpose: a frame with no client traffic still has to keep a movie moving, which is
		// why the `Batch.empty()` early return below cannot be allowed to skip it.
		PumpSequences(InOutContext);
		DrainFairly();
		if (Batch.empty())
		{
			Stats.ActiveSessions = CountActiveSessions();
			Stats.ActiveLeases   = CountActiveLeases();
			Stats.LastPumpMs     = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - PumpBegin).count();
			return 0;
		}

		// ── 3) Decode + validate + lease / OCC admission (single threaded, deterministic).
		const auto AfterDrain = std::chrono::steady_clock::now();
		DecodeAndAdmit(TerrainNow, InOutContext);
		const auto AfterAdmit = std::chrono::steady_clock::now();

		// ── 4) Phase A: lock-free parallel reads (sampling + Bridson blue-noise scatter).
		PhaseAScatterNs.store(0u, std::memory_order_relaxed);
		PhaseAScatterCount.store(0u, std::memory_order_relaxed);
		PhaseASampleNs.store(0u, std::memory_order_relaxed);
		PhaseASampleCount.store(0u, std::memory_order_relaxed);
		PhaseAScatterAttempts.store(0u, std::memory_order_relaxed);
		PhaseAScatterAccepted.store(0u, std::memory_order_relaxed);
		PhaseAScatterCallNs.store(0u, std::memory_order_relaxed);
		RunPhaseA(InOutContext, TerrainNow);
		const auto AfterPhaseA = std::chrono::steady_clock::now();

		// ── 5) Phase B: disjoint spatial write components, in parallel.
		RunPhaseB(InOutContext, TerrainNow);
		const auto AfterPhaseB = std::chrono::steady_clock::now();

		// ── 6) Phase C: the thin frame-safety-point commit.
		RunPhaseC(InOutContext, TerrainNow, WorldNow);
		const auto AfterPhaseC = std::chrono::steady_clock::now();

		// ── 7) Send every reply through the IOCP, ONE coalesced write per session.
		FlushResponses();
		const auto AfterSend = std::chrono::steady_clock::now();

		// ── 8) M-F1: ONE `WorldDeltaEvent (0x9000)` per changed frame, to every live session.
		//
		// It goes out AFTER the replies of the same frame (so a client that just wrote already knows
		// the new state) and only when the epoch actually moved: a frame that changed nothing costs
		// zero bytes on the wire.
		BroadcastWorldDelta(EpochAtFrameBegin);

		const std::size_t Processed = Batch.size();
		Batch.clear();
		Stats.ActiveSessions = CountActiveSessions();
		Stats.ActiveLeases   = CountActiveLeases();
		Stats.LastPumpMs     = std::chrono::duration<double, std::milli>(AfterSend - PumpBegin).count();

		// A pump that blew its budget is worth one line: it names the phase that ate the frame, which
		// is exactly what a regression needs to see.
		if (Stats.LastPumpMs > 50.0)
		{
			const auto Ms = [](std::chrono::steady_clock::time_point From,
							   std::chrono::steady_clock::time_point To)
			{ return std::chrono::duration<double, std::milli>(To - From).count(); };
			MAHO_LOG_WARN("AgentBus",
				"slow pump: {} requests in {:.1f} ms (drain={:.1f} admit={:.1f} A={:.1f} [scatter {}x = {:.1f} "
				"ms, sample {}x = {:.1f} ms, {} attempts / {} accepted, scatterworld={:.1f} ms] B={:.1f} C={:.1f} send={:.1f})",
				static_cast<unsigned long long>(Processed), Stats.LastPumpMs, Ms(PumpBegin, AfterDrain),
				Ms(AfterDrain, AfterAdmit), Ms(AfterAdmit, AfterPhaseA),
				static_cast<unsigned long long>(PhaseAScatterCount.load()),
				static_cast<double>(PhaseAScatterNs.load()) / 1.0e6,
				static_cast<unsigned long long>(PhaseASampleCount.load()),
				static_cast<double>(PhaseASampleNs.load()) / 1.0e6,
				static_cast<unsigned long long>(PhaseAScatterAttempts.load()),
				static_cast<unsigned long long>(PhaseAScatterAccepted.load()),
				static_cast<double>(PhaseAScatterCallNs.load()) / 1.0e6,
				Ms(AfterPhaseA, AfterPhaseB),
				Ms(AfterPhaseB, AfterPhaseC), Ms(AfterPhaseC, AfterSend));
		}
		return Processed;
#endif
	}

	// ── `IAgentBusService`: the cross-thread reply path + observables ─────────────────────────────

	void SendAsyncReply(std::uint32_t SessionId, std::uint64_t RequestId, EMaspStatusType Status,
		EMaspMessageType OpType, std::span<const std::byte> Body) override
	{
		// ── M-F2: a synthesized id belongs to a capture SEQUENCE, not to a client request ───────────
		//
		// The pool hands back every frame of a sequence through this very call, so the interception is one
		// bit test: the reply is collected by frame index, and the worker that finishes the LAST frame
		// assembles the packed body and answers the ORIGINAL `(SessionId, RequestId)` pair. A client-chosen
		// id always has bit 63 clear, so no external request can ever be mistaken for one of ours.
		if ((RequestId & KMaspInternalRequestMask) != 0ull)
		{
			(void)SessionId;
			(void)OpType;
			(void)HandleSequenceFrameReply(RequestId, Status, Body);
			return;
		}

		// Deliberately touches NOTHING the frame thread mutates: it builds one frame and appends it to
		// that connection's serialized send queue. That is what makes it safe from any thread.
		SendStatusReply(SessionId, RequestId, Status, OpType, 0, Body);
	}

	[[nodiscard]] FAgentBusStats GetStats() const override
	{
		FAgentBusStats Copy = Stats;
		Copy.ActiveLeases   = CountActiveLeases();
		Copy.WorldEpoch     = WorldEpoch.load(std::memory_order_relaxed);
		return Copy;
	}

	std::size_t CopyActiveLeases(std::span<FAgentBusLeaseInfo> OutLeases) const override
	{
		std::size_t Written = 0;
		for (const FLeaseEntry& Lease : Leases)
		{
			if (Written >= OutLeases.size())
			{
				break;
			}
			OutLeases[Written].SessionId = Lease.SessionId;
			OutLeases[Written].Mode      = Lease.Mode;
			OutLeases[Written].CellCount = static_cast<std::uint32_t>(Lease.Cells.size());
			OutLeases[Written].ExpireMs  = Lease.ExpireMs;
			++Written;
		}
		return Written;
	}

private:
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Session bookkeeping
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	FSessionSlot& AcquireSession(std::uint32_t SessionId)
	{
		const auto It = Sessions.find(SessionId);
		if (It != Sessions.end())
		{
			return It->second;
		}
		FSessionSlot Slot;
		Slot.SessionId      = SessionId;
		const auto Inserted = Sessions.emplace(SessionId, std::move(Slot));
		SessionOrder.push_back(SessionId);
		return Inserted.first->second;
	}

	void ReleaseSession(std::uint32_t SessionId)
	{
		const auto It = Sessions.find(SessionId);
		if (It == Sessions.end())
		{
			return;
		}
		// Leases this session held are reclaimed; the cells stay usable by everyone else.
		Leases.erase(std::remove_if(Leases.begin(), Leases.end(),
						 [SessionId](const FLeaseEntry& Lease) { return Lease.SessionId == SessionId; }),
			Leases.end());
		for (std::uint32_t CellZ = 0; CellZ < Grid.GetCellsZ(); ++CellZ)
		{
			for (std::uint32_t CellX = 0; CellX < Grid.GetCellsX(); ++CellX)
			{
				FCellState* Cell = Grid.FindCell(FWorldCellCoord{ static_cast<std::int32_t>(CellX),
					static_cast<std::int32_t>(CellZ) });
				if (Cell != nullptr && Cell->ExclusiveOwnerSessionId == SessionId)
				{
					Cell->ExclusiveOwnerSessionId = 0;
					Cell->LeaseExpireMs           = 0;
				}
			}
		}
		It->second.Undo.Clear();
		It->second.DirtyEntities.clear();
		Sessions.erase(It);
		SessionOrder.erase(std::remove(SessionOrder.begin(), SessionOrder.end(), SessionId),
			SessionOrder.end());
		// M-F2: a half-collected capture sequence belongs to a socket that no longer exists, so no client
		// is waiting for it any more -- drop the collected frames instead of holding the bytes.
		{
			const std::lock_guard<std::mutex> Guard(SequenceMutex);
			DropSequencesForSessionLocked(SessionId);
		}
	}

	void ReleaseAllSessions()
	{
		for (auto& Pair : Sessions)
		{
			Pair.second.Undo.Clear();
			Pair.second.DirtyEntities.clear();
		}
		Sessions.clear();
		SessionOrder.clear();
		Leases.clear();
		// M-F1: every staging binding refers to entity handles of a world that is going away.
		Stagings.Clear();
		// M-F2: the same is true of every in-flight capture sequence (its reply names a world that is gone).
		{
			const std::lock_guard<std::mutex> Guard(SequenceMutex);
			Sequences.clear();
		}
	}

	[[nodiscard]] std::uint32_t CountActiveSessions() const noexcept
	{
		std::uint32_t Count = 0;
		for (const auto& Pair : Sessions)
		{
			if (Pair.second.bHelloComplete)
			{
				++Count;
			}
		}
		return Count;
	}

	[[nodiscard]] std::uint32_t CountActiveLeases() const noexcept
	{
		return static_cast<std::uint32_t>(Leases.size());
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// M-F1: per-session dirty tracking + the staging binding
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief Records an entity this session CREATED: bound to its active staging, else immediately dirty.
	///
	/// Only creation auto-binds. That is the whole staging contract: what the session brought into the
	/// world can be previewed and thrown away; what was already there (and merely got patched) cannot.
	void MarkEntityCreated(std::uint32_t SessionId, Maho::FEntity Entity)
	{
		if (!Entity.IsValid())
		{
			return;
		}
		const auto It = Sessions.find(SessionId);
		if (It == Sessions.end())
		{
			return;
		}
		FSessionSlot& Slot = It->second;
		if (Slot.ActiveStagingId != 0u)
		{
			const FStagingRecord* Staging = Stagings.Find(Slot.ActiveStagingId);
			if (Staging != nullptr && Staging->IsActive())
			{
				Stagings.Bind(Slot.ActiveStagingId, Entity);
				return;
			}
		}
		Slot.DirtyEntities.insert(MaspEntityKey(Entity.Index, Entity.Generation));
	}

	/// @brief Records an entity this session MODIFIED: always dirty, never auto-bound to a staging.
	void MarkEntityTouched(std::uint32_t SessionId, Maho::FEntity Entity)
	{
		if (!Entity.IsValid())
		{
			return;
		}
		const auto It = Sessions.find(SessionId);
		if (It == Sessions.end())
		{
			return;
		}
		It->second.DirtyEntities.insert(MaspEntityKey(Entity.Index, Entity.Generation));
	}

	/// @brief Adds `Entity` to ONE session's dirty set (the `Merge` path: the owner publishes).
	void AddEntityToDirtySet(std::uint32_t SessionId, Maho::FEntity Entity)
	{
		if (!Entity.IsValid())
		{
			return;
		}
		const auto It = Sessions.find(SessionId);
		if (It == Sessions.end())
		{
			return;
		}
		It->second.DirtyEntities.insert(MaspEntityKey(Entity.Index, Entity.Generation));
	}

	/// @brief Forgets `Entity` everywhere: it leaves every dirty set and every staging binding.
	///
	/// A destroyed entity must not linger in a dirty set (a later save would hand a dead handle to the
	/// partition writer) and must not linger in a staging (a later `Merge` would publish a dead one).
	void MarkEntityDestroyed(Maho::FEntity Entity)
	{
		if (!Entity.IsValid())
		{
			return;
		}
		const std::uint64_t Key = MaspEntityKey(Entity.Index, Entity.Generation);
		for (auto& Pair : Sessions)
		{
			Pair.second.DirtyEntities.erase(Key);
		}
		Stagings.Unbind(Entity);
		EntityRevisions.erase(Key);
	}

	/// @brief The LIVE edit revision of one entity -- the WORLD's answer first, the session table second.
	///
	/// Two tiers, ONE authority each, and never two copies of the same fact:
	///   * an entity that owns a PERSISTENT IDENTITY is a project object, and its revision lives in
	///     `IGameWorld` (`GetEntityEditRevision` / `CommitEntityEditRevision`) -- in the same table as its
	///     GUID, registered at `KInitialEntityEditRevision` when the importer binds it. That is why an
	///     imported entity answers `1` on its FIRST contact instead of the `NotFound` an empty session
	///     table used to produce. The bus owns no copy: it is a `TYPE Editor` transport that a Runtime
	///     build never compiles, so it must not be a project's state store;
	///   * an entity the BUS created (`EntityBatchCreateReq`, a prefab spawn, an undo re-create) is a
	///     session object with no identity yet (`GameWorld` invents one when it is first saved), and its
	///     revision lives in `EntityRevisions`.
	///
	/// @return `KUnidentifiedEntityEditRevision` (`0`) when NEITHER tier knows the handle -- the protocol's
	///         `NotFound`, i.e. "this is not an editable project object".
	[[nodiscard]] std::uint64_t ResolveEntityRevision(Maho::IGameWorld* World, std::uint32_t Index,
		std::uint32_t Generation) const
	{
		if (World != nullptr)
		{
			std::uint64_t WorldRevision = Maho::KUnidentifiedEntityEditRevision;
			if (World->GetEntityEditRevision(Maho::FEntity{ Index, Generation }, WorldRevision))
			{
				return WorldRevision;
			}
		}
		const auto It = EntityRevisions.find(MaspEntityKey(Index, Generation));
		return (It != EntityRevisions.end()) ? It->second : Maho::KUnidentifiedEntityEditRevision;
	}

	/// @brief Commits one admitted write against the SAME authority `ResolveEntityRevision` read from.
	///
	/// The returned value is the revision the object really holds afterwards -- the number a reply carries.
	/// It is never `0`: the world's commit starts at `KInitialEntityEditRevision` and the session table's
	/// bump uses `NextEntityEditRevision`, which is the one rule both halves share.
	[[nodiscard]] std::uint64_t CommitEntityRevision(Maho::IGameWorld* World, std::uint32_t Index,
		std::uint32_t Generation)
	{
		if (World != nullptr)
		{
			std::uint64_t WorldRevision = Maho::KUnidentifiedEntityEditRevision;
			if (World->CommitEntityEditRevision(Maho::FEntity{ Index, Generation }, WorldRevision))
			{
				// Any session row for this handle predates the entity's identity (it was created by the
				// bus before the world bound a GUID to it): drop it rather than leave a second copy of a
				// number the world now owns.
				EntityRevisions.erase(MaspEntityKey(Index, Generation));
				return WorldRevision;
			}
		}
		std::uint64_t& Revision = EntityRevisions[MaspEntityKey(Index, Generation)];
		Revision                = Maho::NextEntityEditRevision(Revision);
		return Revision;
	}

	/// @brief Every live entity of the ACTIVE container, in deterministic chunk sweep order.
	///
	/// An EMPTY query descriptor matches every archetype (the zero-component one included), which is
	/// what makes this a true "all entities" walk rather than "all entities with a transform".
	void CollectLiveEntities(Maho::IGameWorld* WorldNow, std::vector<Maho::FEntity>& OutEntities) const
	{
		OutEntities.clear();
		if (WorldNow == nullptr)
		{
			return;
		}
		Maho::IECSRegistry* Registry = WorldNow->GetRegistry();
		if (Registry == nullptr)
		{
			return;
		}
		Maho::FEntityQueryDesc        Query{};
		std::vector<Maho::FEntityChunkView> Chunks;
		Registry->QueryChunksRaw(Query, Chunks);
		for (const Maho::FEntityChunkView& Chunk : Chunks)
		{
			for (const Maho::FEntity& Entity : Chunk.GetEntities())
			{
				OutEntities.push_back(Entity);
			}
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase 0: the fair drain
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief Round-robin over the live sessions, ONE request per session per round.
	///
	/// That is what makes "one agent flooding the wire cannot starve the other 99" a structural
	/// property. The drain STOPS at a session's first `AgentUndoReq` / `AgentRedoReq`, because an undo
	/// must be ordered AFTER the writes that preceded it in that session's stream -- and phase B applies
	/// every write before phase C applies the undo.
	void DrainFairly()
	{
		const std::size_t Cap = static_cast<std::size_t>((std::max)(1u, ConfigValue.MaxOpsPerFrame));
		for (auto& Pair : Sessions)
		{
			Pair.second.bPausedThisFrame = false;
		}

		bool bAnyRemaining = true;
		while (bAnyRemaining && Batch.size() < Cap)
		{
			bAnyRemaining = false;
			for (const std::uint32_t SessionId : SessionOrder)
			{
				if (Batch.size() >= Cap)
				{
					return;
				}
				const auto It = Sessions.find(SessionId);
				if (It == Sessions.end())
				{
					continue;
				}
				FSessionSlot& Slot = It->second;
				if (Slot.bPausedThisFrame || Slot.Queue.empty())
				{
					continue;
				}
				bAnyRemaining = true;

				FMaspInboundFrame Frame = std::move(Slot.Queue.front());
				Slot.Queue.pop_front();
				const bool bBoundary = (Frame.MessageType == EMaspMessageType::AgentUndoReq
					|| Frame.MessageType == EMaspMessageType::AgentRedoReq);

				FBatchEntry Entry;
				Entry.SessionId   = SessionId;
				Entry.RequestId   = Frame.RequestId;
				Entry.MessageType = Frame.MessageType;
				Entry.Payload     = std::move(Frame.Payload);
				Batch.push_back(std::move(Entry));

				if (bBoundary)
				{
					Slot.bPausedThisFrame = true;
				}
			}
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase 0b: decode + admission
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	void DecodeAndAdmit(Maho::ITerrainService* TerrainNow, FAgentBusFrameContext& Context)
	{
		const std::uint64_t Now = AgentBusNowMs();
		for (FBatchEntry& Entry : Batch)
		{
			switch (Entry.MessageType)
			{
			case EMaspMessageType::HelloRequest:
				HandleHello(Entry);
				break;

			case EMaspMessageType::PingRequest:
				// Echo the caller's token so a latency probe can verify round-trip integrity.
				Entry.ReplyBody.assign(Entry.Payload.begin(),
					Entry.Payload.begin() + static_cast<std::ptrdiff_t>(
						(std::min)(Entry.Payload.size(), std::size_t{ 64 })));
				Entry.bHasFinalReply = true;
				break;

			case EMaspMessageType::LeaseAcquireRequest:
				HandleLeaseAcquire(Entry, Now);
				break;

			case EMaspMessageType::LeaseReleaseRequest:
				HandleLeaseRelease(Entry);
				break;

			case EMaspMessageType::LeaseQueryRequest:
				HandleLeaseQuery(Entry);
				break;

			case EMaspMessageType::TerrainBrushDeltaReq:
				DecodeTerrainBrush(Entry, TerrainNow, Now);
				break;

			case EMaspMessageType::TerrainSetHeightReq:
				DecodeTerrainSetHeight(Entry, TerrainNow, Now);
				break;

			case EMaspMessageType::TerrainSampleReq:
				DecodeTerrainSample(Entry, TerrainNow);
				break;

			case EMaspMessageType::PcgScatterCellReq:
				Entry.ScatterParams = Entry.Payload;
				break;

			case EMaspMessageType::EntityBatchCreateReq:
			case EMaspMessageType::EntityBatchPatchReq:
			case EMaspMessageType::EntityBatchDestroyReq:
				// Structural ECS work is validated in phase C (the registry is the authority there);
				// only the payload shape is checked up front.
				if (Entry.Payload.size() < 4u)
				{
					Fail(Entry, EMaspStatusType::BadRequest);
				}
				break;

			case EMaspMessageType::SceneSummaryReq:
				HandleSceneSummary(Entry);
				break;

			case EMaspMessageType::AgentUndoReq:
			case EMaspMessageType::AgentRedoReq:
				if (Entry.Payload.empty())
				{
					Entry.Payload.push_back(std::byte{ 0 });
				}
				break;

			case EMaspMessageType::CaptureViewReq:
				HandleCaptureView(Entry, Context);
				break;

			// ── M-F2: sequence capture is admitted HERE (it only registers a collector; the GPU work and
			//    the reply happen asynchronously, exactly like `CaptureViewReq`), while the four ops that
			//    touch the world / the play clock / the VM are committed in phase C. ───────────────────
			case EMaspMessageType::CaptureSequenceReq:
				HandleCaptureSequence(Entry, Context);
				break;

			case EMaspMessageType::PlayControlReq:
			case EMaspMessageType::PlayInjectInputReq:
			case EMaspMessageType::ScriptExecReq:
			case EMaspMessageType::InspectTelemetryReq:
				break;

			// ── M-F3: the performance window (0x0066 / 0x0067) ─────────────────────────────────────
			//
			// `InspectDiagReq` is a pure read answered right here; `PerfCaptureWindowReq` only OPENS the
			// window (no GPU work, no waiting) -- its reply is produced asynchronously by
			// `PumpPerfCapture` once the frame budget is full, exactly like `CaptureSequenceReq`.
			case EMaspMessageType::InspectDiagReq:
				HandleInspectDiag(Entry);
				break;

			case EMaspMessageType::PerfCaptureWindowReq:
				HandlePerfCaptureWindow(Entry);
				break;

			case EMaspMessageType::EngineShutdownReq:
				// The host's exit latch is armed HERE (not in phase C) for the same reason the reply is
				// final here: an `Ok` reply is produced by `FlushResponses` the moment this frame ends, and
				// phase C skips entries that already carry a final reply. Arming the latch in phase C would
				// therefore answer `Ok` and never exit -- the one bug a shutdown path must not have.
				Context.bExitRequested = true;
				Entry.Status           = EMaspStatusType::Ok;
				Entry.bHasFinalReply   = true;
				break;

			// ── M-F1: the eleven new opcodes are ALL committed at the frame safety point ─────────
			//
			// Not one of them is safe to fan out or to run before phase C: the staging ops mutate the
			// entity set, the prefab / patch / material ops are structural or reflected writes, and even
			// the two "read" ops (`EntityListReq` / `StagingListReq`) answer from state that only phase C
			// is allowed to touch (staging bindings, dirty sets, revisions). They are therefore decoded
			// and executed in exactly one place, which keeps "who may mutate the world" a single line.
			case EMaspMessageType::StagingBeginReq:
			case EMaspMessageType::StagingActionReq:
			case EMaspMessageType::StagingListReq:
			case EMaspMessageType::EntityBatchSpawnPrefabReq:
			case EMaspMessageType::EntityComponentPatchJsonReq:
			case EMaspMessageType::EntityListReq:
			case EMaspMessageType::WorldSaveDirtyRegionsReq:
			case EMaspMessageType::WorldLoadDirectoryReq:
			case EMaspMessageType::AssetScanContentReq:
			case EMaspMessageType::AssetReloadReq:
			case EMaspMessageType::MaterialAssignSlotReq:
				break;

			default:
				Fail(Entry, EMaspStatusType::Unsupported);
				break;
			}
		}
	}

	// ── Handshake ────────────────────────────────────────────────────────────────────────────────

	/// @brief Decodes one `CaptureViewReq` and hands it to the host's asynchronous capture pool.
	///
	/// The whole Phase 3 contract lives in four branches:
	///   - a malformed / out-of-range request is a `BadRequest` (`Ok` is never invented);
	///   - no hook installed (a host that did not mount `FAsyncCapturePool`) is `Unsupported`;
	///   - a full pool queue is `BusyBackpressure` -- the client may retry, nothing was lost;
	///   - an ACCEPTED capture produces **no reply here at all**: the copy is recorded into this frame's
	///     command list, harvested once the GPU epoch completes, PNG-encoded on a worker thread and pushed
	///     back through `IAgentBusService::SendAsyncReply` -- out of order, 2-3 frames later. `bAnswered`
	///     is what stops `FlushResponses` from emitting an empty placeholder reply for it (which would be a
	///     duplicate `RequestId` on the wire, exactly the bug the multiplexer cannot represent).
	void HandleCaptureView(FBatchEntry& Entry, FAgentBusFrameContext& Context)
	{
		FMaspReader Reader(Entry.Payload);
		float        CameraPos[3]    = { 0.0f, 0.0f, 0.0f };
		float        CameraTarget[3] = { 0.0f, 0.0f, 0.0f };
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			if (!Reader.F32(CameraPos[Axis]))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
		}
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			if (!Reader.F32(CameraTarget[Axis]))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
		}
		std::uint32_t Width   = 0;
		std::uint32_t Height  = 0;
		std::uint8_t  Format  = 0;
		std::uint8_t  Padding0 = 0;
		std::uint8_t  Padding1 = 0;
		std::uint8_t  Padding2 = 0;
		if (!Reader.U32(Width) || !Reader.U32(Height) || !Reader.U8(Format) || !Reader.U8(Padding0)
			|| !Reader.U8(Padding1) || !Reader.U8(Padding2))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		// `0 == PNG`, `1 == raw RGBA8`; anything else (and a 0-sized or oversized image) is a protocol
		// error, because the pool's render targets are FIXED at `KMaxCaptureWidth x KMaxCaptureHeight`.
		if (Format > 1u || Width == 0u || Height == 0u || Width > KMaxCaptureWidth
			|| Height > KMaxCaptureHeight)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		if (Context.EnqueueCaptureFn == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}
		if (!Context.EnqueueCaptureFn(Context.EnqueueCaptureUserData, Entry.SessionId, Entry.RequestId,
				CameraPos, CameraTarget, Width, Height, Format))
		{
			Fail(Entry, EMaspStatusType::BusyBackpressure);
			return;
		}
		Entry.bAnswered = true;
		++Stats.TotalRequestsCompleted;
	}

	// ── M-F2: `CaptureSequenceReq (0x0061)` ~ `InspectTelemetryReq (0x0065)` ─────────────────────
	//
	// Five opcodes, ONE rule: not one of them may ever block the frame thread or the transport.
	// `CaptureSequenceReq` therefore only REGISTERS a collector here -- the poses are handed to the very
	// same `EnqueueCaptureFn` a `CaptureViewReq` uses, and the packed reply is produced later by
	// `SendAsyncReply` on whichever encode worker finished the LAST frame. The other four run at the frame
	// safety point (phase C) because they touch the world / the play clock / the script VM.

	/// @brief Decodes one `CaptureSequenceReq` and registers its collector (no GPU work, no waiting).
	void HandleCaptureSequence(FBatchEntry& Entry, FAgentBusFrameContext& Context)
	{
		FMaspCaptureSequenceRequest Request;
		if (!MaspDecodeCaptureSequenceRequest(Entry.Payload, Request) || !Request.IsWellFormed())
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (Context.EnqueueCaptureFn == nullptr)
		{
			// A host that mounted no capture pool can still answer HONESTLY instead of leaving the client
			// waiting for a sequence that will never be rendered.
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}

		std::vector<float> Poses;
		BuildSequencePoses(Request.Keyframes, Request.FrameCount, Poses);

		const std::uint64_t NowMs = AgentBusNowMs();
		{
			const std::lock_guard<std::mutex> Guard(SequenceMutex);
			// Silent purge: `PumpSequences` is the one that ANSWERS an expired sequence, so a client can
			// never see two replies for the same request (which the multiplexer cannot represent).
			PurgeExpiredSequencesLocked(NowMs, nullptr);
			if (Sequences.size() >= KMaxActiveSequences)
			{
				Fail(Entry, EMaspStatusType::BusyBackpressure);
				return;
			}

			const std::uint64_t SequenceId = NextSequenceId++;
			FSequenceCollector  Collector;
			Collector.BaseRequestId     = MaspMakeInternalRequestId(SequenceId, 0u);
			Collector.OriginalSessionId = Entry.SessionId;
			Collector.OriginalRequestId = Entry.RequestId;
			Collector.CreatedMs         = NowMs;
			Collector.FrameCount        = Request.FrameCount;
			Collector.Width             = Request.Width;
			Collector.Height            = Request.Height;
			Collector.Format            = Request.Format;
			Collector.StepDt            = (Request.StepDt > 0.0f) ? Request.StepDt : 0.0f;
			Collector.Poses             = std::move(Poses);
			Collector.Frames.resize(Request.FrameCount);
			Collector.bReceived.assign(Request.FrameCount, std::uint8_t{ 0 });
			Sequences.emplace(Collector.BaseRequestId, std::move(Collector));
		}

		// NOT `bHasFinalReply`: the reply of a sequence is produced by the LAST encode worker. `bAnswered`
		// is what stops `FlushResponses` from emitting an empty placeholder for a request that is still
		// being rendered (that would be a duplicate `RequestId` on the wire).
		Entry.bAnswered = true;
		++Stats.TotalRequestsCompleted;
	}

	/// @brief `PlayControlReq (0x0062)`: play / step / query, answered with one JSON document.
	void HandlePlayControl(FBatchEntry& Entry, FAgentBusFrameContext& Context,
		Maho::IGameWorld* WorldNow)
	{
		FMaspPlayControlRequest Request;
		if (!MaspDecodePlayControlRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		switch (Request.ActionType)
		{
		case EMaspPlayActionType::EnterPlay:
		case EMaspPlayActionType::ExitPlay:
			if (WorldNow == nullptr)
			{
				Fail(Entry, EMaspStatusType::Unsupported);
				return;
			}
			if (Request.ActionType == EMaspPlayActionType::EnterPlay)
			{
				// `EnterPlayMode` is idempotent by contract (a second Play press is not an error), so the
				// reply stays `Ok` and the JSON below reports the state the world really ends up in.
				if (!WorldNow->EnterPlayMode())
				{
					Fail(Entry, EMaspStatusType::InternalError);
					return;
				}
			}
			else if (!WorldNow->ExitPlayMode() && WorldNow->IsInPlayMode())
			{
				// `ExitPlayMode` answers `false` when there was nothing to exit (already in edit mode);
				// that is a successful no-op, and only a still-play-mode world is a real failure.
				Fail(Entry, EMaspStatusType::InternalError);
				return;
			}
			break;

		case EMaspPlayActionType::StepFrames:
		{
			// The latch is ADDITIVE and saturating: two `StepFrames` requests queue up rather than the
			// second one overwriting the first, and a hostile `frames` value cannot wrap the counter.
			const std::uint32_t Requested = (std::min)(Request.Frames, KMaxPlayStepFrames);
			const std::uint32_t Headroom  = (Requested > 0xFFFFFFFFu - Context.PendingStepFrames)
				? 0u
				: (0xFFFFFFFFu - Context.PendingStepFrames);
			Context.PendingStepFrames += (std::min)(Requested, Headroom);
			Context.FixedStepDt = (Request.Dt > 0.0f) ? static_cast<double>(Request.Dt)
													 : KDefaultFixedStepDt;
			break;
		}

		case EMaspPlayActionType::QueryState:
		default:
			break;
		}

		const bool     bPlayMode  = (WorldNow != nullptr) && WorldNow->IsInPlayMode();
		const std::size_t Entities = (WorldNow != nullptr) ? WorldNow->GetEntityCount() : 0u;
		std::string    Json;
		Json.reserve(160u);
		Json.push_back('{');
		AppendJsonKey(Json, "playMode");
		AppendJsonBool(Json, bPlayMode);
		Json.push_back(',');
		AppendJsonKey(Json, "entityCount");
		AppendJsonUint(Json, static_cast<std::uint64_t>(Entities));
		Json.push_back(',');
		AppendJsonKey(Json, "frameIndex");
		AppendJsonUint(Json, Context.CurrentFrameIndex);
		Json.push_back(',');
		AppendJsonKey(Json, "elapsedSeconds");
		AppendJsonNumber(Json, Context.ElapsedPlaySeconds);
		Json.push_back(',');
		AppendJsonKey(Json, "pendingStepFrames");
		AppendJsonUint(Json, static_cast<std::uint64_t>(Context.PendingStepFrames));
		Json.push_back('}');

		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWriteJsonReply(Writer, Json);
	}

	/// @brief `PlayInjectInputReq (0x0063)`: publishes ONE deterministic `Input.*` snapshot.
	void HandlePlayInjectInput(FBatchEntry& Entry, FAgentBusFrameContext& Context)
	{
		FMaspPlayInjectInputRequest Request;
		if (!MaspDecodePlayInjectInputRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		Maho::IScriptBindingsService* Bindings = Maho::GetScriptBindings();
		if (Bindings == nullptr && Context.InjectInputFn == nullptr)
		{
			// No sink at all: answering a count would be a lie about events nobody received.
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}

		Maho::FInputFrame Frame;
		Frame.FrameNumber = Context.CurrentFrameIndex;
		if (const Maho::IPlatform* PlatformNow = Maho::GetPlatform())
		{
			Frame.WindowWidth  = PlatformNow->GetWidth();
			Frame.WindowHeight = PlatformNow->GetHeight();
			Frame.bCursorLocked = PlatformNow->IsCursorLocked();
		}
		Frame.Events.reserve(Request.Events.size());

		for (const FMaspInputEventRecord& Record : Request.Events)
		{
			Maho::FInputEvent Event;
			// The wire id IS `Maho::EInputEventType`'s ordinal (frozen in `MaspProtocol.h`), so the
			// forward is one `static_cast` with no translation table that could drift from the platform.
			Event.Type       = static_cast<Maho::EInputEventType>(Record.EventType);
			Event.Button     = Record.Button;
			Event.KeyCode    = Record.KeyCode;
			Event.Codepoint  = Record.KeyCode;
			Event.X          = Record.X;
			Event.Y          = Record.Y;
			Event.WheelDelta = Record.WheelDelta;
			Frame.Events.push_back(Event);

			// The host's OWN sink (its preview camera / recorder) only if it installed one.
			if (Context.InjectInputFn != nullptr)
			{
				Context.InjectInputFn(Context.InjectInputUserData,
					static_cast<std::uint8_t>(Record.EventType), Record.Button, Record.KeyCode, Record.X,
					Record.Y, Record.WheelDelta);
			}
		}

		if (Bindings != nullptr)
		{
			// The authoritative path: `Input.IsKeyDown` / `WasKeyPressed` / `GetMousePosition` read the
			// snapshot this call installs, so a script observes the injected events on its next tick.
			Bindings->UpdateInputSnapshot(Frame);
		}

		FMaspPlayInjectInputResult Result;
		Result.InjectedCount = static_cast<std::uint32_t>(Request.Events.size());
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWritePlayInjectInputResult(Writer, Result);
	}

	/// @brief `ScriptExecReq (0x0064)`: runs a chunk / file and reports the value or the VM's error.
	void HandleScriptExec(FBatchEntry& Entry)
	{
		FMaspScriptExecRequest Request;
		if (!MaspDecodeScriptExecRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		Maho::IScriptService* ScriptNow = Maho::GetScriptService();
		if (ScriptNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}

		const Maho::FScriptCallResult Result = (Request.ModeType == EMaspScriptModeType::ReloadFile)
			? ScriptNow->ExecuteFile(Request.Text)
			: ScriptNow->ExecuteString(Request.Text, "masp");

		// A chunk that threw is NOT a protocol failure: the RPC did exactly what was asked, and the JSON
		// `succeeded:false` + `error` is the answer an agent has to be able to read and assert on.
		const std::string Json = BuildScriptResultJson(Result);
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWriteJsonReply(Writer, Json);
	}

	/// @brief `InspectTelemetryReq (0x0065)`: GPU timings + memory + recent logs + world counters.
	void HandleInspectTelemetry(FBatchEntry& Entry, FAgentBusFrameContext& Context,
		Maho::IGameWorld* WorldNow)
	{
		if (!Entry.Payload.empty())
		{
			// The request carries no payload at all; anything else is a client bug worth reporting.
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		std::string Json;
		Json.reserve(1024u);
		Json.push_back('{');
		AppendJsonKey(Json, "worldEpoch");
		AppendJsonUint(Json, WorldEpoch.load(std::memory_order_relaxed));
		Json.push_back(',');
		AppendJsonKey(Json, "entityCount");
		AppendJsonUint(Json, static_cast<std::uint64_t>(
			WorldNow != nullptr ? WorldNow->GetEntityCount() : 0u));
		Json.push_back(',');
		AppendJsonKey(Json, "activeSessions");
		AppendJsonUint(Json, CountActiveSessions());
		Json.push_back(',');
		AppendJsonKey(Json, "playMode");
		AppendJsonBool(Json, WorldNow != nullptr && WorldNow->IsInPlayMode());
		Json.push_back(',');
		AppendJsonKey(Json, "frameIndex");
		AppendJsonUint(Json, Context.CurrentFrameIndex);
		Json.push_back(',');
		AppendJsonKey(Json, "elapsedSeconds");
		AppendJsonNumber(Json, Context.ElapsedPlaySeconds);

		// ── gpuTimings: the most recently completed PROFILED frame, per RDG pass ────────────────────
		Json += ",\"gpuTimings\":{";
		bool    bTimingsAvailable = false;
		double  TotalMs           = 0.0;
		if (Maho::IRenderService* RenderNow = Maho::GetRenderService())
		{
			std::vector<Maho::FRDGPassGpuTiming> Timings;
			bTimingsAvailable = RenderNow->GetLastFrameGpuTimings(Timings);
			AppendJsonKey(Json, "available");
			AppendJsonBool(Json, bTimingsAvailable);
			Json += ",\"passes\":[";
			for (std::size_t Index = 0; Index < Timings.size(); ++Index)
			{
				if (Index != 0u)
				{
					Json.push_back(',');
				}
				Json.push_back('{');
				AppendJsonKey(Json, "name");
				AppendJsonString(Json, Timings[Index].PassName);
				Json.push_back(',');
				AppendJsonKey(Json, "durationMs");
				AppendJsonNumber(Json, Timings[Index].DurationMs);
				Json.push_back('}');
				TotalMs += Timings[Index].DurationMs;
			}
			Json.push_back(']');
		}
		else
		{
			// No renderer at all (a CPU-only host): the shape stays identical and says so.
			AppendJsonKey(Json, "available");
			AppendJsonBool(Json, false);
			Json += ",\"passes\":[]";
		}
		Json += ",\"totalMs\":";
		AppendJsonNumber(Json, TotalMs);
		Json.push_back('}');

		// ── memory: `FMemory::CaptureSnapshot()` totals plus the live tag count ─────────────────────
		const Maho::FMemorySnapshot MemorySnapshot = Maho::FMemory::CaptureSnapshot();
		std::size_t                 TagCount       = 0;
		for (const Maho::FMemoryTagStats& Tag : MemorySnapshot.Tags)
		{
			if (Tag.CurrentBytes != 0u || Tag.PeakBytes != 0u)
			{
				++TagCount;
			}
		}
		Json += ",\"memory\":{";
		AppendJsonKey(Json, "currentBytes");
		AppendJsonUint(Json, MemorySnapshot.TotalCurrentBytes);
		Json.push_back(',');
		AppendJsonKey(Json, "peakBytes");
		AppendJsonUint(Json, MemorySnapshot.TotalPeakBytes);
		Json.push_back(',');
		AppendJsonKey(Json, "tagCount");
		AppendJsonUint(Json, static_cast<std::uint64_t>(TagCount));
		Json.push_back('}');

		// ── recentLogs: the newest 64 entries of the thread-safe ring (Vulkan validation errors included,
		//    which is what lets a QA runner assert "0 validation errors" from the wire alone) ──────────
		Json += ",\"recentLogs\":[";
		if (Maho::ILog* LogNow = Maho::GetLog())
		{
			std::vector<Maho::FLogEntry> Entries;
			LogNow->CopyRecentEntries(0u, Entries);
			const std::size_t Begin = Entries.size() > 64u ? Entries.size() - 64u : 0u;
			for (std::size_t Index = Begin; Index < Entries.size(); ++Index)
			{
				if (Index != Begin)
				{
					Json.push_back(',');
				}
				const Maho::FLogEntry& LogEntry = Entries[Index];
				Json.push_back('{');
				AppendJsonKey(Json, "sequence");
				AppendJsonUint(Json, LogEntry.Sequence);
				Json.push_back(',');
				AppendJsonKey(Json, "level");
				AppendJsonString(Json, LogLevelName(LogEntry.Level));
				Json.push_back(',');
				AppendJsonKey(Json, "timestamp");
				AppendJsonString(Json, LogEntry.Timestamp);
				Json.push_back(',');
				AppendJsonKey(Json, "category");
				AppendJsonString(Json, LogEntry.Category);
				Json.push_back(',');
				AppendJsonKey(Json, "message");
				AppendJsonString(Json, LogEntry.Message);
				Json.push_back('}');
			}
		}
		Json.push_back(']');

		// ── M-F3 APPENDED fields: `diag` and `perfCapture` ─────────────────────────────────────────
		//
		// APPENDED, never inserted: every pre-existing key above keeps its name, order and meaning, so
		// `qa_runner.mjs` / `maho_masp.py` parse the document exactly as before. A client that does not
		// know these two keys simply ignores them.
		Json += ",\"diag\":{";
		AppendJsonKey(Json, "available");
		AppendJsonBool(Json, Maho::GetDiagService() != nullptr);
		std::vector<Maho::FDiagSubsystemSnapshot> DiagSnapshots;
		if (Maho::IDiagService* Diag = Maho::GetDiagService())
		{
			Diag->CopySnapshots(DiagSnapshots);
		}
		Json.push_back(',');
		AppendJsonKey(Json, "subsystemCount");
		AppendJsonUint(Json, static_cast<std::uint64_t>(DiagSnapshots.size()));
		Json += ",\"totals\":{";
		std::array<std::uint64_t, Maho::KDiagCounterTypeCount> DiagTotals{};
		for (const Maho::FDiagSubsystemSnapshot& Snapshot : DiagSnapshots)
		{
			for (std::size_t Index = 0; Index < Maho::KDiagCounterTypeCount; ++Index)
			{
				DiagTotals[Index] += Snapshot.Values[Index];
			}
		}
		for (std::size_t Index = 0; Index < Maho::KDiagCounterTypeCount; ++Index)
		{
			if (Index != 0u)
			{
				Json.push_back(',');
			}
			AppendJsonKey(Json, Maho::ToDiagCounterTypeName(static_cast<Maho::EDiagCounterType>(Index)));
			AppendJsonUint(Json, DiagTotals[Index]);
		}
		Json += "}}";

		Json += ",\"perfCapture\":{";
		AppendJsonKey(Json, "active");
		AppendJsonBool(Json, Perf::Collector().IsCapturing());
		Json.push_back(',');
		AppendJsonKey(Json, "completed");
		AppendJsonBool(Json, Perf::Collector().IsCompleted());
		Json.push_back(',');
		AppendJsonKey(Json, "capturedFrames");
		AppendJsonUint(Json, Perf::Collector().CapturedFrames());
		Json.push_back(',');
		AppendJsonKey(Json, "targetFrames");
		AppendJsonUint(Json, Perf::Collector().GetOptions().Frames);
		Json.push_back(',');
		AppendJsonKey(Json, "warmupFrames");
		AppendJsonUint(Json, Perf::Collector().GetOptions().WarmupFrames);
		Json.push_back('}');

		Json.push_back('}');

		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWriteJsonReply(Writer, Json);
	}

	// ── M-F3: the automated performance-hotspot window (0x0066 / 0x0067) ──────────────────────────

	/// @brief `InspectDiagReq (0x0067)`: the whole `IDiagService` counter table as one JSON document.
	///
	/// Shape: `{"available","enabled","subsystemCount","subsystems":[{"name","uploadedBytes","micros",`
	/// `"occupancy","dirtyCount","overflow","lostPages","deferredDrains","staleFeedback",`
	/// `"stackOverflow","evictedPages"}]}` -- identical to `MahoMCP`'s `inspect.diag_snapshot`, so the two
	/// surfaces describe the same engine state in the same words. A process without `Diag.dll` answers
	/// `available: false` instead of an error (the plugin is optional by design).
	void HandleInspectDiag(FBatchEntry& Entry)
	{
		if (!Entry.Payload.empty())
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		std::string Json;
		Json.reserve(512u);
		Json += "{\"available\":";
		AppendJsonBool(Json, Maho::GetDiagService() != nullptr);
		Json += ",\"enabled\":";
		AppendJsonBool(Json, Maho::GetDiagService() != nullptr && Maho::GetDiagService()->IsEnabled());

		std::vector<Maho::FDiagSubsystemSnapshot> Snapshots;
		if (Maho::IDiagService* Diag = Maho::GetDiagService())
		{
			Diag->CopySnapshots(Snapshots);
		}
		Json += ",\"subsystemCount\":";
		AppendJsonUint(Json, static_cast<std::uint64_t>(Snapshots.size()));
		Json += ",\"subsystems\":[";
		for (std::size_t Index = 0; Index < Snapshots.size(); ++Index)
		{
			if (Index != 0u)
			{
				Json.push_back(',');
			}
			const Maho::FDiagSubsystemSnapshot& Snapshot = Snapshots[Index];
			Json.push_back('{');
			AppendJsonKey(Json, "name");
			AppendJsonString(Json, Snapshot.Name);
			for (std::size_t CounterIndex = 0; CounterIndex < Maho::KDiagCounterTypeCount; ++CounterIndex)
			{
				Json.push_back(',');
				AppendJsonKey(Json, Maho::ToDiagCounterTypeName(
					static_cast<Maho::EDiagCounterType>(CounterIndex)));
				AppendJsonUint(Json, Snapshot.Values[CounterIndex]);
			}
			Json.push_back('}');
		}
		Json += "]}";

		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWriteJsonReply(Writer, Json);
	}

	/// @brief `PerfCaptureWindowReq (0x0066)`: opens the bounded window and returns immediately.
	///
	/// Nothing here renders, waits or allocates per frame: `PumpPerfCapture` samples once per frame from
	/// the frame safety point and answers the ORIGINAL `(SessionId, RequestId)` when the budget is full.
	void HandlePerfCaptureWindow(FBatchEntry& Entry)
	{
		FMaspPerfCaptureRequest Request;
		if (!MaspDecodePerfCaptureRequest(Entry.Payload, Request) || !Request.IsWellFormed())
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (PerfPending.bActive)
		{
			// One window at a time: a second capture would silently steal the first one's samples.
			Fail(Entry, EMaspStatusType::BusyBackpressure);
			return;
		}

		Perf::FOptions Options;
		Options.Frames           = Request.Frames;
		Options.WarmupFrames     = Request.WarmupFrames;
		Options.TopK             = Request.TopK;
		Options.bIncludeRawTrace = Request.bIncludeRawTrace;
		Options.OutputPath       = Request.OutputPath;
		Perf::Collector().Start(Options);

		PerfPending.bActive           = true;
		PerfPending.SessionId         = Entry.SessionId;
		PerfPending.RequestId         = Entry.RequestId;
		PerfPending.TopK              = Request.TopK;
		PerfPending.bIncludeRawTrace  = Request.bIncludeRawTrace;
		PerfPending.OutputPath        = Request.OutputPath;
		PerfPending.CreatedMs         = AgentBusNowMs();

		// NOT `bHasFinalReply`: the answer belongs to `PumpPerfCapture`. `bAnswered` is what stops
		// `FlushResponses` from emitting an empty placeholder for a request that is still capturing.
		Entry.bAnswered = true;
		++Stats.TotalRequestsCompleted;
	}

	/// @brief Advances the perf window by one frame and answers it once the budget is full.
	///
	/// It runs EVERY frame (before the request drain), so a window keeps sampling on a frame with no client
	/// traffic at all -- the same reason `PumpSequences` sits there.
	void PumpPerfCapture()
	{
		if (!PerfPending.bActive)
		{
			return;
		}

		Perf::FCollector& Capture = Perf::Collector();
		Capture.SampleFrame(0);

		const bool bTimedOut = (AgentBusNowMs() >= PerfPending.CreatedMs)
			&& (AgentBusNowMs() - PerfPending.CreatedMs) >= KPerfCaptureTimeoutMs;
		if (Capture.IsCapturing() && !bTimedOut)
		{
			return;
		}
		if (Capture.IsCapturing())
		{
			Capture.Stop(); // a host that stopped advancing frames: answer what we have
		}

		FPerfCapturePending Pending = PerfPending;
		PerfPending = FPerfCapturePending{};

		std::string Json = Capture.BuildReportJson(Pending.TopK, true);
		if (!Pending.OutputPath.empty())
		{
			const bool bWritten = Capture.WriteBundle(Pending.OutputPath, Pending.TopK);
			Json.pop_back();
			Json += ",\"outputPath\":";
			AppendJsonString(Json, Pending.OutputPath);
			Json += ",\"bundleWritten\":";
			AppendJsonBool(Json, bWritten);
			Json.push_back('}');
		}
		if (Pending.bIncludeRawTrace)
		{
			// The raw trace is already inside the bundle; the flag exists so a client that asked for it can
			// tell "the window carried it" from "you forgot to ask".
			Json.pop_back();
			Json += ",\"rawTraceIncluded\":true}";
		}

		std::vector<std::byte> Body;
		FMaspWriter            Writer(Body);
		MaspWriteJsonReply(Writer, Json);
		SendAsyncReply(Pending.SessionId, Pending.RequestId, EMaspStatusType::Ok,
			EMaspMessageType::PerfCaptureWindowReq, Body);
	}

	// ── M-F2: the zero-blocking capture-sequence machinery ────────────────────────────────────────

	/// @brief Drops (and optionally reports) the sequences that outlived `KSequenceTimeoutMs`.
	void PurgeExpiredSequencesLocked(std::uint64_t NowMs,
		std::vector<FSequenceCollector>* OutExpired)
	{
		for (auto It = Sequences.begin(); It != Sequences.end();)
		{
			const bool bExpired = (NowMs >= It->second.CreatedMs)
				&& (NowMs - It->second.CreatedMs) >= KSequenceTimeoutMs;
			if (!bExpired)
			{
				++It;
				continue;
			}
			if (OutExpired != nullptr)
			{
				OutExpired->push_back(std::move(It->second));
			}
			It = Sequences.erase(It);
		}
	}

	/// @brief Hands at most ONE pose per sequence per frame to the host's pool (never blocks, never waits).
	///
	/// Two things make this the zero-blocking half of the design:
	///   1. ONE frame per sequence per host frame is exactly what "a frame sequence" means: frame `i` of the
	///      movie is rendered on host frame `i`, so an animation genuinely progresses between images. It also
	///      means the pool's fixed per-frame budget is never oversubscribed by a sequence that would
	///      otherwise dump 60 requests into the queue at once.
	///   2. The pose is snapshotted UNDER the lock, and the actual `EnqueueCaptureFn` call happens AFTER it
	///      is released -- `SequenceMutex` is a leaf lock that never wraps the pool or the socket, which is
	///      what makes the pool's own `SendAsyncReply` (called while the pool holds its state mutex) safe.
	void PumpSequences(FAgentBusFrameContext& Context)
	{
		SequenceDispatches.clear();
		SequenceExpired.clear();
		{
			const std::lock_guard<std::mutex> Guard(SequenceMutex);
			PurgeExpiredSequencesLocked(AgentBusNowMs(), &SequenceExpired);
			for (const auto& Pair : Sequences)
			{
				const FSequenceCollector& Sequence = Pair.second;
				if (Sequence.NextFrameToDispatch >= Sequence.FrameCount)
				{
					continue;
				}
				const std::size_t PoseOffset =
					static_cast<std::size_t>(Sequence.NextFrameToDispatch) * 6u;
				if (PoseOffset + 6u > Sequence.Poses.size())
				{
					continue;
				}
				FSequenceDispatch Dispatch;
				Dispatch.BaseRequestId = Sequence.BaseRequestId;
				Dispatch.FrameIndex    = Sequence.NextFrameToDispatch;
				Dispatch.SessionId     = Sequence.OriginalSessionId;
				Dispatch.Width         = Sequence.Width;
				Dispatch.Height        = Sequence.Height;
				Dispatch.Format        = Sequence.Format;
				for (int Index = 0; Index < 6; ++Index)
				{
					Dispatch.Pose[Index] = Sequence.Poses[PoseOffset + static_cast<std::size_t>(Index)];
				}
				SequenceDispatches.push_back(Dispatch);
			}
		}

		// A sequence that never completed is answered ONCE with a bounded error, never left hanging.
		for (const FSequenceCollector& Expired : SequenceExpired)
		{
			SendStatusReply(Expired.OriginalSessionId, Expired.OriginalRequestId,
				EMaspStatusType::BusyBackpressure, EMaspMessageType::CaptureSequenceReq, 0, {});
		}
		SequenceExpired.clear();

		if (Context.EnqueueCaptureFn == nullptr)
		{
			SequenceDispatches.clear();
			return;
		}

		for (const FSequenceDispatch& Dispatch : SequenceDispatches)
		{
			const std::uint64_t InternalRequestId = MaspMakeInternalRequestId(
				MaspInternalSequenceId(Dispatch.BaseRequestId), Dispatch.FrameIndex);
			if (!Context.EnqueueCaptureFn(Context.EnqueueCaptureUserData, Dispatch.SessionId,
					InternalRequestId, Dispatch.Pose, Dispatch.Pose + 3, Dispatch.Width, Dispatch.Height,
					Dispatch.Format))
			{
				// The pool's queue is full (or it is shutting down): keep every pose and retry on a later
				// frame. Nothing is lost, nothing blocks, and the client is not answered early.
				continue;
			}
			const std::lock_guard<std::mutex> Guard(SequenceMutex);
			const auto                        It = Sequences.find(Dispatch.BaseRequestId);
			if (It == Sequences.end() || It->second.NextFrameToDispatch != Dispatch.FrameIndex)
			{
				continue;
			}
			It->second.NextFrameToDispatch = Dispatch.FrameIndex + 1u;
			if (It->second.StepDt > 0.0f)
			{
				// `stepDt > 0` also ADVANCES the simulation: one captured frame == one fixed world step, so
				// the recorded movie is of a world that really moved, not of a frozen scene.
				Context.FixedStepDt = static_cast<double>(It->second.StepDt);
				++Context.PendingStepFrames;
			}
		}
		SequenceDispatches.clear();
	}

	/// @brief One frame of a sequence came back from an encode worker (called from ANY thread).
	///
	/// This is the whole "collector" half of the design: the pool's `SendAsyncReply` is recognized by the
	/// high bit of `RequestId`, the frame body is stored by frame index, and the THREAD THAT FINISHES THE
	/// LAST FRAME assembles the packed reply -- so no frame thread pump is needed after the capture, and the
	/// client gets its answer as soon as the last PNG exists.
	/// @return `true` when the id was ours (the frame is swallowed, never leaked to a client).
	bool HandleSequenceFrameReply(std::uint64_t RequestId, EMaspStatusType Status,
		std::span<const std::byte> Body)
	{
		std::vector<std::byte> Assembled;
		std::uint32_t          OutSessionId = 0;
		std::uint64_t          OutRequestId = 0;
		EMaspStatusType        OutStatus    = EMaspStatusType::Ok;
		bool                   bHasReply    = false;

		{
			const std::lock_guard<std::mutex> Guard(SequenceMutex);
			const auto It = Sequences.find(MaspInternalRequestBase(RequestId));
			if (It == Sequences.end())
			{
				// A frame of a sequence that was cancelled / timed out while its encode was in flight.
				return true;
			}
			FSequenceCollector& Sequence   = It->second;
			const std::uint32_t FrameIndex = MaspInternalFrameIndex(RequestId);

			if (Status != EMaspStatusType::Ok)
			{
				OutSessionId = Sequence.OriginalSessionId;
				OutRequestId = Sequence.OriginalRequestId;
				OutStatus    = (Status == EMaspStatusType::Unsupported) ? Status
																	  : EMaspStatusType::InternalError;
				bHasReply    = true;
				Sequences.erase(It);
			}
			else if (FrameIndex >= Sequence.FrameCount || Sequence.bReceived[FrameIndex] != 0u)
			{
				// A duplicate (or impossible) frame index: exactly one reply per request, always.
				return true;
			}
			else
			{
				FSequenceFrame Frame;
				Frame.FrameIndex = FrameIndex;
				Frame.Width      = Sequence.Width;
				Frame.Height     = Sequence.Height;
				Frame.Format     = Sequence.Format;
				if (!MaspParseCaptureFrameBody(Body, Frame.Width, Frame.Height, Frame.Format, Frame.Data))
				{
					OutSessionId = Sequence.OriginalSessionId;
					OutRequestId = Sequence.OriginalRequestId;
					OutStatus    = EMaspStatusType::InternalError;
					bHasReply    = true;
					Sequences.erase(It);
				}
				else
				{
					Sequence.Frames[FrameIndex]    = std::move(Frame);
					Sequence.bReceived[FrameIndex] = 1u;
					++Sequence.CompletedFrames;
					if (Sequence.CompletedFrames == Sequence.FrameCount)
					{
						// `+ 24` is the `GenericResponse` envelope itself: the cap applies to the frame's
						// `PayloadBytes`, so a body that only fits EXACTLY would still be rejected by the
						// peer's own reader (which closes a connection claiming more than 8 MiB).
						std::size_t TotalBytes = 24u + 4u;
						for (const FSequenceFrame& Item : Sequence.Frames)
						{
							TotalBytes += KMaspCaptureSequenceFramePrefixBytes + Item.Data.size();
						}
						OutSessionId = Sequence.OriginalSessionId;
						OutRequestId = Sequence.OriginalRequestId;
						bHasReply    = true;
						if (TotalBytes > KMaspMaxPayloadBytes)
						{
							// The packed movie does not fit ONE MASP/1 payload: a clean, documented error
							// instead of a truncated image a client would have to guess about.
							OutStatus = EMaspStatusType::BadRequest;
						}
						else
						{
							FMaspCaptureSequenceResult Result;
							Result.Frames = std::move(Sequence.Frames);
							MaspEncodeCaptureSequenceResult(Result, Assembled);
						}
						Sequences.erase(It);
					}
				}
			}
		}

		if (!bHasReply)
		{
			return true;
		}
		if (OutStatus == EMaspStatusType::Ok)
		{
			FMaspGenericResponse Response;
			Response.Status          = EMaspStatusType::Ok;
			Response.OpType          = EMaspMessageType::CaptureSequenceReq;
			Response.WorldEpoch      = WorldEpoch.load(std::memory_order_relaxed);
			Response.CellOrEntityRev = 0u;
			Response.Body            = std::move(Assembled);
			std::vector<std::byte> Payload;
			MaspEncodeGenericResponse(Response, Payload);
			SendRawFrame(OutSessionId, OutRequestId, EMaspMessageType::GenericResponse, Payload);
		}
		else
		{
			SendStatusReply(OutSessionId, OutRequestId, OutStatus,
				EMaspMessageType::CaptureSequenceReq, 0, {});
		}
		return true;
	}

	/// @brief Drops every collector owned by `SessionId` (its socket went away: nobody is waiting).
	///
	/// @note The caller MUST hold `SequenceMutex`.
	void DropSequencesForSessionLocked(std::uint32_t SessionId)
	{
		for (auto It = Sequences.begin(); It != Sequences.end();)
		{
			if (It->second.OriginalSessionId == SessionId)
			{
				It = Sequences.erase(It);
			}
			else
			{
				++It;
			}
		}
	}

	// ── Handshake ───────────────────────────────────────────────────────────────────────────────═
	void HandleHello(FBatchEntry& Entry)
	{
		FMaspHelloRequest Request;
		if (!MaspDecodeHelloRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (Request.ClientProtocolVersion != Maho::AgentBus::KMaspProtocolVersion)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}
		if (!ConfigValue.AuthToken.empty() && Request.Token != ConfigValue.AuthToken)
		{
			Fail(Entry, EMaspStatusType::Unauthorized);
			return;
		}

		FSessionSlot& Slot = AcquireSession(Entry.SessionId);
		Slot.AgentName      = Request.AgentName.substr(0, 96);
		Slot.bHelloComplete = true;

		FMaspHelloResponse Response;
		Response.Status            = EMaspStatusType::Ok;
		Response.SessionId         = Entry.SessionId;
		Response.TerrainResolution = Grid.GetTerrainResolution();
		Response.CellTexels        = Grid.GetCellTexels();
		Response.WorldSizeX        = Grid.GetWorldSizeX();
		Response.WorldSizeZ        = Grid.GetWorldSizeZ();
		Response.HeightScale       = HeightScale;

		std::vector<std::byte> Payload;
		MaspEncodeHelloResponse(Response, Payload);
		SendRawFrame(Entry.SessionId, Entry.RequestId, EMaspMessageType::HelloResponse, Payload);
		Entry.bAnswered = true;
		++Stats.TotalRequestsCompleted;
	}

	// ── Leases ───────────────────────────────────────────────────────────────────────────────────

	void HandleLeaseAcquire(FBatchEntry& Entry, std::uint64_t NowMs)
	{
		FMaspReader   Reader(Entry.Payload);
		std::uint8_t  Mode      = 0;
		std::uint8_t  Padding0  = 0;
		std::uint16_t CellCount = 0;
		std::uint32_t TtlMs     = 0;
		if (!Reader.U8(Mode) || !Reader.U8(Padding0) || !Reader.U16(CellCount) || !Reader.U32(TtlMs))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (CellCount > 4096u || Reader.Remaining() < static_cast<std::size_t>(CellCount) * 8u)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (Mode > static_cast<std::uint8_t>(EMaspLeaseModeType::Exclusive))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		std::vector<FWorldCellCoord> Cells;
		Cells.reserve(CellCount);
		for (std::uint16_t Index = 0; Index < CellCount; ++Index)
		{
			std::uint32_t RawX = 0;
			std::uint32_t RawZ = 0;
			if (!Reader.U32(RawX) || !Reader.U32(RawZ))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
			Cells.push_back(FWorldCellCoord{ static_cast<std::int32_t>(RawX),
				static_cast<std::int32_t>(RawZ) });
		}

		const EMaspLeaseModeType LeaseMode = static_cast<EMaspLeaseModeType>(Mode);
		const std::uint64_t ExpireMs =
			NowMs + (TtlMs == 0u ? 30000ull : static_cast<std::uint64_t>(TtlMs));

		// Conflict detection happens BEFORE any mutation, so a rejected acquire leaves the table
		// untouched (an agent holds the whole claim or none of it).
		if (LeaseMode == EMaspLeaseModeType::Exclusive)
		{
			for (const FWorldCellCoord& Coord : Cells)
			{
				FCellState* Cell = Grid.FindCell(Coord);
				if (Cell == nullptr)
				{
					Fail(Entry, EMaspStatusType::BadRequest);
					return;
				}
				if (Cell->ExclusiveOwnerSessionId != 0 && Cell->ExclusiveOwnerSessionId != Entry.SessionId
					&& Cell->LeaseExpireMs > NowMs)
				{
					++Stats.TotalConflicts;
					Entry.Status         = EMaspStatusType::Conflict;
					Entry.bHasFinalReply = true;
					Entry.ReplyBody.clear();
					FMaspWriter Writer(Entry.ReplyBody);
					Writer.U32(Cell->ExclusiveOwnerSessionId);
					return;
				}
			}
			for (const FWorldCellCoord& Coord : Cells)
			{
				FCellState* Cell = Grid.FindCell(Coord);
				if (Cell == nullptr)
				{
					continue;
				}
				Cell->ExclusiveOwnerSessionId = Entry.SessionId;
				Cell->LeaseExpireMs           = ExpireMs;
			}
		}

		FLeaseEntry Lease;
		Lease.SessionId = Entry.SessionId;
		Lease.Mode      = LeaseMode;
		Lease.ExpireMs  = ExpireMs;
		Lease.Cells     = std::move(Cells);
		Leases.push_back(std::move(Lease));

		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(CellCount));
	}

	void HandleLeaseRelease(FBatchEntry& Entry)
	{
		FMaspReader   Reader(Entry.Payload);
		std::uint16_t CellCount = 0;
		std::uint16_t Padding   = 0;
		if (!Reader.U16(CellCount) || !Reader.U16(Padding))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (Reader.Remaining() < static_cast<std::size_t>(CellCount) * 8u)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		for (std::uint16_t Index = 0; Index < CellCount; ++Index)
		{
			std::uint32_t RawX = 0;
			std::uint32_t RawZ = 0;
			if (!Reader.U32(RawX) || !Reader.U32(RawZ))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
			FCellState* Cell = Grid.FindCell(FWorldCellCoord{ static_cast<std::int32_t>(RawX),
				static_cast<std::int32_t>(RawZ) });
			if (Cell != nullptr && Cell->ExclusiveOwnerSessionId == Entry.SessionId)
			{
				Cell->ExclusiveOwnerSessionId = 0;
				Cell->LeaseExpireMs           = 0;
			}
		}
		// A release is a claim-level operation: the session's whole lease record goes away.
		Leases.erase(std::remove_if(Leases.begin(), Leases.end(),
						 [&Entry](const FLeaseEntry& Lease)
						 { return Lease.SessionId == Entry.SessionId; }),
			Leases.end());
		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
	}

	void HandleLeaseQuery(FBatchEntry& Entry)
	{
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Leases.size()));
		for (const FLeaseEntry& Lease : Leases)
		{
			Writer.U32(Lease.SessionId);
			Writer.U8(static_cast<std::uint8_t>(Lease.Mode));
			Writer.U8(0u);
			Writer.U16(static_cast<std::uint16_t>((std::min)(Lease.Cells.size(),
				static_cast<std::size_t>(65535u))));
			Writer.U64(Lease.ExpireMs);
		}
		for (const FLeaseEntry& Lease : Leases)
		{
			for (const FWorldCellCoord& Coord : Lease.Cells)
			{
				Writer.U32(static_cast<std::uint32_t>(Coord.CX));
				Writer.U32(static_cast<std::uint32_t>(Coord.CZ));
			}
		}
		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
	}

	// ── Terrain admission ────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool ValidateRect(const FBatchEntry& Entry, Maho::ITerrainService* TerrainNow) const
	{
		if (TerrainNow == nullptr || !TerrainNow->IsInitialized() || !Grid.IsConfigured())
		{
			return false;
		}
		const std::uint32_t Resolution = Grid.GetTerrainResolution();
		if (Entry.Rect.Width == 0u || Entry.Rect.Height == 0u)
		{
			return false;
		}
		if (Entry.Rect.OffsetX + Entry.Rect.Width > Resolution
			|| Entry.Rect.OffsetZ + Entry.Rect.Height > Resolution)
		{
			return false;
		}
		return Entry.Values.size()
			== static_cast<std::size_t>(Entry.Rect.Width) * Entry.Rect.Height;
	}

	void DecodeTerrainBrush(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow, std::uint64_t NowMs)
	{
		FMaspReader                 Reader(Entry.Payload);
		std::uint8_t                HasSplat = 0;
		std::array<std::uint8_t, 3> Padding{};
		if (!Reader.U32(Entry.Rect.OffsetX) || !Reader.U32(Entry.Rect.OffsetZ)
			|| !Reader.U32(Entry.Rect.Width) || !Reader.U32(Entry.Rect.Height) || !Reader.U8(HasSplat)
			|| !Reader.U8(Padding[0]) || !Reader.U8(Padding[1]) || !Reader.U8(Padding[2]))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		const std::size_t Texels = static_cast<std::size_t>(Entry.Rect.Width) * Entry.Rect.Height;
		if (Texels == 0u || Texels > 4u * 1024u * 1024u || Reader.Remaining() < Texels * sizeof(float))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		Entry.Values.resize(Texels);
		for (std::size_t Index = 0; Index < Texels; ++Index)
		{
			if (!Reader.F32(Entry.Values[Index]))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
		}
		Entry.bHasSplat = HasSplat != 0u;
		if (Entry.bHasSplat)
		{
			if (Reader.Remaining() < Texels * 8u)
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
			const std::span<const std::byte> SplatBytes = Reader.Take(Texels * 8u);
			Entry.Splat.resize(SplatBytes.size());
			if (!SplatBytes.empty())
			{
				std::memcpy(Entry.Splat.data(), SplatBytes.data(), SplatBytes.size());
			}
		}
		if (!ValidateRect(Entry, TerrainNow))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}

		// A soft lease is the ONLY admission barrier a commutative brush needs: it never needs OCC,
		// because two `+1.0f` deltas commute and both are applied.
		if (Grid.FindBlockingOwner(Entry.Rect, Entry.SessionId, NowMs) != 0u)
		{
			Fail(Entry, EMaspStatusType::Conflict);
			return;
		}
		Entry.WriteType = ETerrainWriteType::Brush;
		MarkRegionPending(Entry.Rect);
	}

	void DecodeTerrainSetHeight(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow,
		std::uint64_t NowMs)
	{
		FMaspReader Reader(Entry.Payload);
		if (!Reader.U64(Entry.ExpectedRevision) || !Reader.U32(Entry.Rect.OffsetX)
			|| !Reader.U32(Entry.Rect.OffsetZ) || !Reader.U32(Entry.Rect.Width)
			|| !Reader.U32(Entry.Rect.Height))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		const std::size_t Texels = static_cast<std::size_t>(Entry.Rect.Width) * Entry.Rect.Height;
		if (Texels == 0u || Texels > 4u * 1024u * 1024u
			|| Reader.Remaining() < Texels * sizeof(float))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		Entry.Values.resize(Texels);
		for (std::size_t Index = 0; Index < Texels; ++Index)
		{
			if (!Reader.F32(Entry.Values[Index]))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
		}
		if (!ValidateRect(Entry, TerrainNow))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (Grid.FindBlockingOwner(Entry.Rect, Entry.SessionId, NowMs) != 0u)
		{
			Fail(Entry, EMaspStatusType::Conflict);
			return;
		}

		// OPTIMISTIC CONCURRENCY: `ExpectedRevision == 0` is the explicit force flag; anything else
		// must match the CURRENT maximum revision of every covered cell, or the overwrite is refused
		// and the caller learns the live revision so it can re-read and retry.
		const std::uint64_t CurrentRevision = EffectiveRegionRevision(Entry.Rect);
		if (Entry.ExpectedRevision != 0u && Entry.ExpectedRevision != CurrentRevision)
		{
			++Stats.TotalConflicts;
			Entry.Status         = EMaspStatusType::Conflict;
			Entry.bHasFinalReply = true;
			Entry.ReplyRevision  = CurrentRevision;
			Entry.ReplyBody.clear();
			FMaspWriter Writer(Entry.ReplyBody);
			Writer.U64(CurrentRevision);
			return;
		}
		Entry.WriteType = ETerrainWriteType::SetHeight;
		MarkRegionPending(Entry.Rect);
	}

	void DecodeTerrainSample(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow)
	{
		if (TerrainNow == nullptr || !TerrainNow->IsInitialized())
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}
		FMaspReader   Reader(Entry.Payload);
		std::uint32_t PointCount = 0;
		if (!Reader.U32(PointCount))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (PointCount > KMaspMaxSamplePoints
			|| Reader.Remaining() < static_cast<std::size_t>(PointCount) * 8u)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		Entry.SamplePoints.resize(static_cast<std::size_t>(PointCount) * 2u);
		for (std::uint32_t Index = 0; Index < PointCount; ++Index)
		{
			if (!Reader.F32(Entry.SamplePoints[Index * 2u])
				|| !Reader.F32(Entry.SamplePoints[Index * 2u + 1u]))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
		}
	}

	/// @brief The MAXIMUM revision over every cell the rect covers, INCLUDING writes already admitted in
	///        this frame's batch (`PendingCellBumps`).
	///
	/// The pending term is what makes the OCC check honest within ONE frame: two overwrites carrying the
	/// same stale revision that arrive in the same drain must not both be admitted just because phase B
	/// has not bumped the cells yet.
	[[nodiscard]] std::uint64_t EffectiveRegionRevision(const Maho::FTerrainTexelRect& Rect) const
	{
		const std::uint32_t CellsX = Grid.GetCellsX();
		std::uint64_t       Maximum = 0;
		Grid.ForEachCellInRect(Rect, [this, CellsX, &Maximum](FWorldCellCoord Coord)
			{
				const FCellState* Cell = Grid.FindCell(Coord);
				if (Cell == nullptr)
				{
					return;
				}
				std::uint64_t Revision = Cell->Revision;
				const std::size_t Index =
					static_cast<std::size_t>(Coord.CZ) * CellsX + static_cast<std::size_t>(Coord.CX);
				if (Index < PendingCellBumps.size() && PendingCellBumps[Index] != 0u)
				{
					++Revision;
				}
				if (Revision > Maximum)
				{
					Maximum = Revision;
				}
			});
		return Maximum;
	}

	/// @brief Flags every cell the rect covers as "already written by this frame's batch".
	void MarkRegionPending(const Maho::FTerrainTexelRect& Rect)
	{
		const std::uint32_t CellsX = Grid.GetCellsX();
		Grid.ForEachCellInRect(Rect, [this, CellsX](FWorldCellCoord Coord)
			{
				const std::size_t Index =
					static_cast<std::size_t>(Coord.CZ) * CellsX + static_cast<std::size_t>(Coord.CX);
				if (Index < PendingCellBumps.size())
				{
					PendingCellBumps[Index] = 1u;
				}
			});
	}

	void HandleSceneSummary(FBatchEntry& Entry)
	{
		const Maho::IGameWorld*      WorldNow   = Maho::GetGameWorld();
		const Maho::ITerrainService* TerrainNow = Maho::GetTerrain();
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(
			(WorldNow != nullptr) ? WorldNow->GetEntityCount() : std::size_t{ 0 }));
		Writer.U32(CountActiveSessions());
		Writer.U64(WorldEpoch.load(std::memory_order_relaxed));
		Writer.U32(static_cast<std::uint32_t>(
			(TerrainNow != nullptr && TerrainNow->HasPendingDirtyRegions()) ? 1u : 0u));
		Writer.U32(CountActiveLeases());
		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase A: lock-free parallel reads
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	void RunPhaseA(FAgentBusFrameContext& Context, Maho::ITerrainService* TerrainNow)
	{
		ReadIndices.clear();
		for (std::size_t Index = 0; Index < Batch.size(); ++Index)
		{
			if (Batch[Index].bHasFinalReply)
			{
				continue;
			}
			const EMaspMessageType Type = Batch[Index].MessageType;
			if (Type == EMaspMessageType::TerrainSampleReq || Type == EMaspMessageType::PcgScatterCellReq)
			{
				ReadIndices.push_back(Index);
			}
		}
		if (ReadIndices.empty())
		{
			return;
		}

		Stats.TotalParallelOps += ReadIndices.size();
		const auto ReadOne = [this, TerrainNow](std::size_t BatchIndex)
		{
			FBatchEntry& Entry = Batch[BatchIndex];
			if (Entry.MessageType == EMaspMessageType::TerrainSampleReq)
			{
				ProcessTerrainSample(Entry, TerrainNow);
			}
			else
			{
				ProcessScatter(Entry, TerrainNow);
			}
		};

		if (Context.Tasks == nullptr || ReadIndices.size() < 2u)
		{
			for (const std::size_t Index : ReadIndices)
			{
				ReadOne(Index);
			}
			return;
		}

		// ONE `ParallelFor` over the read list: the ledger records a single range claim, and the frame
		// thread participates in the fan-out through `Wait`'s work-helping.
		const Maho::FTaskHandle Handle = Context.Tasks->ParallelFor("AgentBus.PhaseA.Reads",
			ReadIndices.size(), KReadGrain,
			[this, TerrainNow](Maho::FTaskBuilder&)
			{
				return [this, TerrainNow](std::size_t Begin, std::size_t End)
				{
					for (std::size_t Slot = Begin; Slot < End; ++Slot)
					{
						FBatchEntry& Entry = Batch[ReadIndices[Slot]];
						if (Entry.MessageType == EMaspMessageType::TerrainSampleReq)
						{
							ProcessTerrainSample(Entry, TerrainNow);
						}
						else
						{
							ProcessScatter(Entry, TerrainNow);
						}
					}
				};
			});
		if (Handle.IsValid())
		{
			Context.Tasks->Wait(Handle);
		}
		else
		{
			for (const std::size_t Index : ReadIndices)
			{
				ReadOne(Index);
			}
		}
	}

	void ProcessTerrainSample(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow)
	{
		const auto SampleBegin = std::chrono::steady_clock::now();
		if (TerrainNow == nullptr)
		{
			Entry.Status = EMaspStatusType::Unsupported;
			return;
		}
		const std::size_t PointCount = Entry.SamplePoints.size() / 2u;
		Entry.ReplyBody.clear();
		Entry.ReplyBody.reserve(PointCount * 4u * sizeof(float));
		FMaspWriter Writer(Entry.ReplyBody);
		for (std::size_t Index = 0; Index < PointCount; ++Index)
		{
			float       Height = 0.0f;
			Maho::FVec3 Normal{ 0.0f, 1.0f, 0.0f };
			(void)TerrainNow->SampleHeightAndNormal(Entry.SamplePoints[Index * 2u],
				Entry.SamplePoints[Index * 2u + 1u], Height, Normal);
			Writer.F32(Height);
			Writer.F32(Normal.X);
			Writer.F32(Normal.Y);
			Writer.F32(Normal.Z);
		}
		Entry.Status = EMaspStatusType::Ok;
		PhaseASampleCount.fetch_add(1u, std::memory_order_relaxed);
		PhaseASampleNs.fetch_add(static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now() - SampleBegin).count()),
			std::memory_order_relaxed);
	}

	void ProcessScatter(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow)
	{
		const auto ScatterBegin = std::chrono::steady_clock::now();
		Maho::IPCGScatterService* Scatter = Maho::GetPCGScatter();
		if (Scatter == nullptr || TerrainNow == nullptr || !TerrainNow->IsInitialized())
		{
			Entry.Status = EMaspStatusType::Unsupported;
			return;
		}
		FMaspReader   Reader(Entry.ScatterParams);
		std::uint32_t RawCellX = 0;
		std::uint32_t RawCellZ = 0;
		Maho::FPCGBiomeLayerDesc Layer;
		std::uint8_t              SpawnEntities = 0;
		std::array<std::uint8_t, 3> Padding{};
		if (!Reader.U32(RawCellX) || !Reader.U32(RawCellZ) || !Reader.U32(Layer.Seed)
			|| !Reader.F32(Layer.MinSpacing) || !Reader.F32(Layer.Density)
			|| !Reader.F32(Layer.MinHeight) || !Reader.F32(Layer.MaxHeight)
			|| !Reader.F32(Layer.MaxSlopeDeg) || !Reader.U8(SpawnEntities) || !Reader.U8(Padding[0])
			|| !Reader.U8(Padding[1]) || !Reader.U8(Padding[2]))
		{
			Entry.Status = EMaspStatusType::BadRequest;
			return;
		}

		const std::int32_t  CellX      = static_cast<std::int32_t>(RawCellX);
		const std::int32_t  CellZ      = static_cast<std::int32_t>(RawCellZ);
		const std::uint32_t Resolution = Grid.GetTerrainResolution();
		if (CellX < 0 || CellZ < 0 || static_cast<std::uint32_t>(CellX) >= Grid.GetCellsX()
			|| static_cast<std::uint32_t>(CellZ) >= Grid.GetCellsZ() || Resolution < 2u)
		{
			Entry.Status = EMaspStatusType::BadRequest;
			return;
		}

		const std::uint32_t CellTexels = Grid.GetCellTexels();
		const std::uint32_t BeginX     = static_cast<std::uint32_t>(CellX) * CellTexels;
		const std::uint32_t BeginZ     = static_cast<std::uint32_t>(CellZ) * CellTexels;
		const std::uint32_t EndX       = (std::min)(BeginX + CellTexels, Resolution);
		const std::uint32_t EndZ       = (std::min)(BeginZ + CellTexels, Resolution);
		const std::uint32_t Width      = EndX - BeginX;
		const std::uint32_t Height     = EndZ - BeginZ;
		if (Width < 2u || Height < 2u)
		{
			Entry.Status = EMaspStatusType::BadRequest;
			return;
		}

		const std::span<const float> Heightmap = TerrainNow->GetHeightmap();
		if (Heightmap.size() != static_cast<std::size_t>(Resolution) * Resolution)
		{
			Entry.Status = EMaspStatusType::InternalError;
			return;
		}

		// The scatter engine takes a self-consistent surface view, so the cell block is copied into a
		// small row-major grid of its own (a sub-window of the terrain is not contiguous).
		std::vector<float> Block(static_cast<std::size_t>(Width) * Height);
		for (std::uint32_t Row = 0; Row < Height; ++Row)
		{
			const float* Source =
				Heightmap.data() + static_cast<std::size_t>(BeginZ + Row) * Resolution + BeginX;
			std::memcpy(Block.data() + static_cast<std::size_t>(Row) * Width, Source,
				static_cast<std::size_t>(Width) * sizeof(float));
		}

		const float WorldSizeX = Grid.GetWorldSizeX();
		const float WorldSizeZ = Grid.GetWorldSizeZ();
		const float TexelSizeX = WorldSizeX / static_cast<float>(Resolution - 1u);
		const float TexelSizeZ = WorldSizeZ / static_cast<float>(Resolution - 1u);

		Maho::FPCGScatterWorldDesc Desc;
		Desc.Surface.WorldOriginX = -0.5f * WorldSizeX + static_cast<float>(BeginX) * TexelSizeX;
		Desc.Surface.WorldOriginZ = -0.5f * WorldSizeZ + static_cast<float>(BeginZ) * TexelSizeZ;
		Desc.Surface.WorldSizeX   = static_cast<float>(Width - 1u) * TexelSizeX;
		Desc.Surface.WorldSizeZ   = static_cast<float>(Height - 1u) * TexelSizeZ;
		Desc.Surface.GridWidth    = Width;
		Desc.Surface.GridHeight   = Height;
		Desc.Surface.Heights      = Block;
		Desc.Surface.WaterLevel   = 0.0f;
		Desc.SlopeSampleRadius    = 0.5f;

		Layer.LayerId          = 1u;
		Layer.AssetArchetypeId = 0u;
		Layer.bDominant        = true;
		Layer.MaxInstances     = 64u;
		// The suppression accelerator is a uniform grid whose CELL is the largest dominant exclusion
		// radius in use. An unset (0) radius therefore degenerates into a 1-metre grid over the whole
		// cell -- tens of thousands of empty buckets per request, which dwarfs the scatter itself. Tying
		// it to the layer's own spacing keeps that grid dense and the per-request cost bounded.
		Layer.ExclusionRadius  = (std::max)(1.0f, (std::min)(Layer.MinSpacing, 16.0f));
		Layer.MinScale         = 0.8f;
		Layer.MaxScale         = 1.4f;
		Layer.EdgeMargin       = 0.5f;
		Desc.Layers.push_back(Layer);

		std::vector<Maho::FPCGScatterInstance> Instances;
		Maho::FPCGScatterStats                ScatterStats;
		const auto ScatterCallBegin = std::chrono::steady_clock::now();
		const bool bScattered = Scatter->ScatterWorld(Desc, Instances, &ScatterStats);
		PhaseAScatterCallNs.fetch_add(static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now() - ScatterCallBegin).count()),
			std::memory_order_relaxed);
		(void)ScatterStats;
		if (!bScattered)
		{
			Entry.Status = EMaspStatusType::InternalError;
			return;
		}

		const std::size_t Returned =
			(std::min)(Instances.size(), static_cast<std::size_t>(KMaxScatterInstancesReturned));
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Instances.size()));
		Writer.U32(static_cast<std::uint32_t>(Returned));
		for (std::size_t Index = 0; Index < Returned; ++Index)
		{
			const Maho::FPCGScatterInstance& Instance = Instances[Index];
			Writer.F32(Instance.Position.X);
			Writer.F32(Instance.Position.Y);
			Writer.F32(Instance.Position.Z);
			Writer.F32(Instance.RotationEuler.Y);
			Writer.F32(Instance.Scale.X);
		}
		if (SpawnEntities != 0u && Returned != 0u)
		{
			// The instance list stays in the entry: phase C turns it into real entities, because
			// structural ECS work is only legal at the frame safety point.
			Entry.SpawnPositions.reserve(Returned * 3u);
			for (std::size_t Index = 0; Index < Returned; ++Index)
			{
				Entry.SpawnPositions.push_back(Instances[Index].Position.X);
				Entry.SpawnPositions.push_back(Instances[Index].Position.Y);
				Entry.SpawnPositions.push_back(Instances[Index].Position.Z);
			}
		}
		Entry.Status = EMaspStatusType::Ok;
		PhaseAScatterCount.fetch_add(1u, std::memory_order_relaxed);
		PhaseAScatterNs.fetch_add(static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now() - ScatterBegin).count()),
			std::memory_order_relaxed);
		PhaseAScatterAttempts.fetch_add(ScatterStats.CandidateAttempts, std::memory_order_relaxed);
		PhaseAScatterAccepted.fetch_add(ScatterStats.AcceptedInstances, std::memory_order_relaxed);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase B: disjoint spatial write components
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	void RunPhaseB(FAgentBusFrameContext& Context, Maho::ITerrainService* TerrainNow)
	{
		WriteIndices.clear();
		for (std::size_t Index = 0; Index < Batch.size(); ++Index)
		{
			if (!Batch[Index].bHasFinalReply && Batch[Index].WriteType != ETerrainWriteType::None)
			{
				WriteIndices.push_back(Index);
			}
		}
		if (WriteIndices.empty() || TerrainNow == nullptr)
		{
			return;
		}

		BuildWriteComponents();
		Stats.TotalParallelOps += WriteIndices.size();
		Stats.TotalTerrainEdits += WriteIndices.size();

		const auto ApplyComponent = [this, TerrainNow](std::size_t ComponentIndex)
		{
			FWriteComponent& Component = Components[ComponentIndex];
			// Deterministic reduction order inside one component: `(SessionId, RequestId)`. Twenty
			// agents hammering the same 32x32 rect therefore sum to EXACTLY the same value on every
			// run, and no brush is ever lost.
			std::sort(Component.Entries.begin(), Component.Entries.end(),
				[this](std::size_t Lhs, std::size_t Rhs)
				{
					const FBatchEntry& Left  = Batch[Lhs];
					const FBatchEntry& Right = Batch[Rhs];
					if (Left.SessionId != Right.SessionId)
					{
						return Left.SessionId < Right.SessionId;
					}
					return Left.RequestId < Right.RequestId;
				});
			for (const std::size_t Index : Component.Entries)
			{
				ApplyTerrainWrite(Batch[Index], TerrainNow);
			}
		};

		if (Context.Tasks == nullptr || Components.size() < 2u)
		{
			for (std::size_t Index = 0; Index < Components.size(); ++Index)
			{
				ApplyComponent(Index);
			}
			return;
		}

		const Maho::FTaskHandle Handle = Context.Tasks->ParallelFor("AgentBus.PhaseB.Writes",
			Components.size(), 1u,
			[this, TerrainNow](Maho::FTaskBuilder&)
			{
				return [this, TerrainNow](std::size_t Begin, std::size_t End)
				{
					for (std::size_t Index = Begin; Index < End; ++Index)
					{
						FWriteComponent& Component = Components[Index];
						std::sort(Component.Entries.begin(), Component.Entries.end(),
							[this](std::size_t Lhs, std::size_t Rhs)
							{
								const FBatchEntry& Left  = Batch[Lhs];
								const FBatchEntry& Right = Batch[Rhs];
								if (Left.SessionId != Right.SessionId)
								{
									return Left.SessionId < Right.SessionId;
								}
								return Left.RequestId < Right.RequestId;
							});
						for (const std::size_t EntryIndex : Component.Entries)
						{
							ApplyTerrainWrite(Batch[EntryIndex], TerrainNow);
						}
					}
				};
			});
		if (Handle.IsValid())
		{
			Context.Tasks->Wait(Handle);
		}
		else
		{
			for (std::size_t Index = 0; Index < Components.size(); ++Index)
			{
				ApplyComponent(Index);
			}
		}
	}

	/// @brief Groups the accepted writes into spatially CONNECTED components (union-find over cells).
	///
	/// This is the exact grouping the plan asks for: two requests that touch a common cell can never
	/// land in two different components, so a component is the largest unit that is provably safe to
	/// run on one thread without any lock. Overlapping brushes land in ONE component and are reduced in
	/// deterministic `(SessionId, RequestId)` order; disjoint agents spread across many components and
	/// really do run in parallel.
	void BuildWriteComponents()
	{
		Components.clear();
		const std::size_t Count = WriteIndices.size();
		if (Count == 0u)
		{
			return;
		}

		std::vector<std::size_t> Parent(Count);
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			Parent[Index] = Index;
		}
		const std::uint32_t CellsX = Grid.GetCellsX();
		const std::size_t   CellCount = static_cast<std::size_t>(CellsX) * Grid.GetCellsZ();
		FirstToucher.assign(CellCount, KNoEntry);

		// Union-find: `FindRoot` is iterative with path halving, so a long chain cannot blow the stack.
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const Maho::FTerrainTexelRect Rect = Batch[WriteIndices[Index]].Rect;
			Grid.ForEachCellInRect(Rect, [this, &Parent, CellsX, Index](FWorldCellCoord Coord)
				{
					const std::size_t CellIndex =
						static_cast<std::size_t>(Coord.CZ) * CellsX + static_cast<std::size_t>(Coord.CX);
					if (CellIndex >= FirstToucher.size())
					{
						return;
					}
					const std::size_t Other = FirstToucher[CellIndex];
					if (Other == KNoEntry)
					{
						FirstToucher[CellIndex] = Index;
						return;
					}
					// Union(Index, Other) with path halving on the way up.
					std::size_t RootLeft = Index;
					while (Parent[RootLeft] != RootLeft)
					{
						Parent[RootLeft] = Parent[Parent[RootLeft]];
						RootLeft         = Parent[RootLeft];
					}
					std::size_t RootRight = Other;
					while (Parent[RootRight] != RootRight)
					{
						Parent[RootRight] = Parent[Parent[RootRight]];
						RootRight         = Parent[RootRight];
					}
					if (RootLeft != RootRight)
					{
						Parent[RootRight] = RootLeft;
					}
				});
		}

		std::unordered_map<std::size_t, std::size_t> RootToComponent;
		RootToComponent.reserve(Count);
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			std::size_t Root = Index;
			while (Parent[Root] != Root)
			{
				Parent[Root] = Parent[Parent[Root]];
				Root         = Parent[Root];
			}
			std::size_t ComponentIndex = 0;
			const auto  It             = RootToComponent.find(Root);
			if (It != RootToComponent.end())
			{
				ComponentIndex = It->second;
			}
			else
			{
				if (Components.size() < KMaxWriteComponents)
				{
					ComponentIndex = Components.size();
					Components.emplace_back();
				}
				else
				{
					// Overflow: extra roots share component 0, which is still correctly serialized.
					ComponentIndex = 0;
				}
				RootToComponent.emplace(Root, ComponentIndex);
			}
			Components[ComponentIndex].Entries.push_back(WriteIndices[Index]);
		}
	}

	/// @brief Applies ONE terrain write and records its exact undo image.
	void ApplyTerrainWrite(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow)
	{
		const std::uint32_t Resolution = Grid.GetTerrainResolution();
		const std::size_t   Texels = static_cast<std::size_t>(Entry.Rect.Width) * Entry.Rect.Height;

		std::vector<float> Before(Texels);
		const std::span<const float> HeightmapBefore = TerrainNow->GetHeightmap();
		for (std::uint32_t Row = 0; Row < Entry.Rect.Height; ++Row)
		{
			const float* Source = HeightmapBefore.data()
				+ static_cast<std::size_t>(Entry.Rect.OffsetZ + Row) * Resolution + Entry.Rect.OffsetX;
			std::memcpy(Before.data() + static_cast<std::size_t>(Row) * Entry.Rect.Width, Source,
				static_cast<std::size_t>(Entry.Rect.Width) * sizeof(float));
		}

		std::vector<std::uint8_t> SplatBefore;
		if (Entry.bHasSplat)
		{
			const std::span<const std::uint8_t> Splat    = TerrainNow->GetSplatWeights();
			const std::size_t Required = static_cast<std::size_t>(Resolution) * Resolution * 8u;
			if (Splat.size() == Required && Entry.Splat.size() == Texels * 8u)
			{
				SplatBefore.resize(Entry.Splat.size());
				for (std::uint32_t Row = 0; Row < Entry.Rect.Height; ++Row)
				{
					const std::uint8_t* Source = Splat.data()
						+ (static_cast<std::size_t>(Entry.Rect.OffsetZ + Row) * Resolution
							  + Entry.Rect.OffsetX)
							* 8u;
					std::memcpy(
						SplatBefore.data() + static_cast<std::size_t>(Row) * Entry.Rect.Width * 8u,
						Source, static_cast<std::size_t>(Entry.Rect.Width) * 8u);
				}
			}
			else
			{
				Entry.bHasSplat = false;
			}
		}

		const bool bApplied = (Entry.WriteType == ETerrainWriteType::Brush)
			? TerrainNow->ApplyHeightDeltaRect(Entry.Rect, Entry.Values)
			: TerrainNow->SetHeightRect(Entry.Rect, Entry.Values);
		if (!bApplied)
		{
			Entry.Status = EMaspStatusType::InternalError;
			return;
		}
		if (Entry.bHasSplat && !Entry.Splat.empty())
		{
			(void)TerrainNow->SetSplatRect(Entry.Rect, Entry.Splat);
		}

		// Read the ACTUAL result back: `ApplyHeightDeltaRect` clamps to `[0, HeightScale]`, and the undo
		// image must be the applied delta (`after - before`), never the requested one.
		std::vector<float> After(Texels);
		const std::span<const float> HeightmapAfter = TerrainNow->GetHeightmap();
		for (std::uint32_t Row = 0; Row < Entry.Rect.Height; ++Row)
		{
			const float* Source = HeightmapAfter.data()
				+ static_cast<std::size_t>(Entry.Rect.OffsetZ + Row) * Resolution + Entry.Rect.OffsetX;
			std::memcpy(After.data() + static_cast<std::size_t>(Row) * Entry.Rect.Width, Source,
				static_cast<std::size_t>(Entry.Rect.Width) * sizeof(float));
		}

		Entry.Undo              = FAgentUndoRecord{};
		Entry.Undo.Rect         = Entry.Rect;
		Entry.Undo.SplatBefore  = std::move(SplatBefore);
		Entry.Undo.SplatAfter   = Entry.Splat;
		if (Entry.WriteType == ETerrainWriteType::Brush)
		{
			Entry.Undo.Type = EMaspUndoOpType::TerrainBrush;
			Entry.Undo.Heights.resize(Texels);
			for (std::size_t Index = 0; Index < Texels; ++Index)
			{
				Entry.Undo.Heights[Index] = After[Index] - Before[Index];
			}
		}
		else
		{
			Entry.Undo.Type         = EMaspUndoOpType::TerrainSetHeight;
			Entry.Undo.Heights      = std::move(Before);
			Entry.Undo.AfterHeights = std::move(After);
		}

		Entry.ReplyRevision              = Grid.BumpRegionRevision(Entry.Rect);
		Entry.Undo.CommittedRevision     = Entry.ReplyRevision;
		Entry.Status                     = EMaspStatusType::Ok;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Texels));
		Writer.U64(Entry.ReplyRevision);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase C: the thin frame-safety-point commit
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	void RunPhaseC(FAgentBusFrameContext& Context, Maho::ITerrainService* TerrainNow,
		Maho::IGameWorld* WorldNow)
	{
		// Phase-scoped service cache: the staging handlers reach for the world (to flip `bVisible` or
		// to destroy a discarded scope) and passing it through six more signatures would only add a
		// way for one caller to forget it. It is set ONCE per phase and never outlives `PumpFrame`,
		// which is the same lifetime rule every other member of this class already follows.
		WorldCache = WorldNow;
		bool bWorldChanged = false;
		for (FBatchEntry& Entry : Batch)
		{
			if (Entry.bAnswered || Entry.bHasFinalReply)
			{
				continue;
			}

			// Terrain writes were already committed in phase B; their undo record joins the session
			// stack HERE, in batch order, so "the last edit of this session" is well defined.
			if (Entry.WriteType != ETerrainWriteType::None)
			{
				if (Entry.Undo.IsValid())
				{
					const auto It = Sessions.find(Entry.SessionId);
					if (It != Sessions.end())
					{
						It->second.Undo.PushUndo(std::move(Entry.Undo));
					}
					Entry.Undo = FAgentUndoRecord{};
				}
				continue;
			}

			switch (Entry.MessageType)
			{
			case EMaspMessageType::PcgScatterCellReq:
				if (!Entry.SpawnPositions.empty())
				{
					HandleScatterSpawn(Entry, WorldNow);
					bWorldChanged = true;
				}
				break;
			case EMaspMessageType::EntityBatchCreateReq:
				HandleEntityCreate(Entry, WorldNow);
				bWorldChanged = true;
				break;
			case EMaspMessageType::EntityBatchPatchReq:
				HandleEntityPatch(Entry, WorldNow);
				bWorldChanged = true;
				break;
			case EMaspMessageType::EntityBatchDestroyReq:
				HandleEntityDestroy(Entry, WorldNow);
				bWorldChanged = true;
				break;
			case EMaspMessageType::AgentUndoReq:
				HandleUndo(Entry, TerrainNow, WorldNow);
				bWorldChanged = true;
				break;
			case EMaspMessageType::AgentRedoReq:
				HandleRedo(Entry, TerrainNow, WorldNow);
				bWorldChanged = true;
				break;
			case EMaspMessageType::EngineShutdownReq:
				Context.bExitRequested = true;
				break;

			// ── M-F1: staging (0x0013..0x0015) ───────────────────────────────────────────────
			case EMaspMessageType::StagingBeginReq:
				// Opening a scope mutates NO world state (it only records ownership), so it must not
				// bump the epoch: an agent that opens a staging and creates nothing has not changed
				// the world, and an epoch tick would cost every other agent a pointless re-read.
				HandleStagingBegin(Entry);
				break;
			case EMaspMessageType::StagingActionReq:
				bWorldChanged = HandleStagingAction(Entry, WorldNow) || bWorldChanged;
				break;
			case EMaspMessageType::StagingListReq:
				HandleStagingList(Entry);
				break;

			// ── M-F1: prefab batch spawn / reflected patch / paged list (0x0034..0x0036) ─────
			case EMaspMessageType::EntityBatchSpawnPrefabReq:
				bWorldChanged = HandleEntityBatchSpawnPrefab(Entry, WorldNow) || bWorldChanged;
				break;
			case EMaspMessageType::EntityComponentPatchJsonReq:
				bWorldChanged = HandleEntityComponentPatchJson(Entry, WorldNow) || bWorldChanged;
				break;
			case EMaspMessageType::EntityListReq:
				HandleEntityList(Entry, WorldNow);
				break;

			// ── M-F1: OFPA partition save / load (0x0037..0x0038) ───────────────────────────
			case EMaspMessageType::WorldSaveDirtyRegionsReq:
				// A save writes FILES, not the world: the epoch must not move, or every other agent
				// would treat "somebody saved" as "the scene changed".
				HandleWorldSaveDirtyRegions(Entry, WorldNow);
				break;
			case EMaspMessageType::WorldLoadDirectoryReq:
				bWorldChanged = HandleWorldLoadDirectory(Entry, WorldNow) || bWorldChanged;
				break;

			// ── M-F1: asset scan / reload / material slot binding (0x0041..0x0043) ──────────
			case EMaspMessageType::AssetScanContentReq:
				HandleAssetScanContent(Entry);
				break;
			case EMaspMessageType::AssetReloadReq:
				HandleAssetReload(Entry);
				break;
			case EMaspMessageType::MaterialAssignSlotReq:
				bWorldChanged = HandleMaterialAssignSlot(Entry, WorldNow) || bWorldChanged;
				break;

			// ── M-F2: auto-play QA / script driving / telemetry (0x0062..0x0065) ───────────────
			//
			// All four run at the FRAME SAFETY POINT: `EnterPlayMode` swaps the whole active container,
			// the injected snapshot is read by scripts, `ScriptExecReq` may create entities and the
			// telemetry document reads the epoch / entity count. Entering / exiting play mode DOES move the
			// epoch (the container changed), while a pure `StepFrames` / `QueryState` / input injection /
			// telemetry read does not -- so `bWorldChanged` is set only by the two lifecycle actions.
			case EMaspMessageType::PlayControlReq:
			{
				const bool bWasPlay = (WorldNow != nullptr) && WorldNow->IsInPlayMode();
				HandlePlayControl(Entry, Context, WorldNow);
				const bool bIsPlay = (WorldNow != nullptr) && WorldNow->IsInPlayMode();
				bWorldChanged = bWorldChanged || (bWasPlay != bIsPlay);
				break;
			}
			case EMaspMessageType::PlayInjectInputReq:
				HandlePlayInjectInput(Entry, Context);
				break;
			case EMaspMessageType::ScriptExecReq:
				// A chunk may create / destroy / patch anything, so the epoch must move exactly like a
				// structural request would: the other agents then re-read the scene instead of caching it.
				HandleScriptExec(Entry);
				bWorldChanged = bWorldChanged || (Entry.Status == EMaspStatusType::Ok);
				break;
			case EMaspMessageType::InspectTelemetryReq:
				HandleInspectTelemetry(Entry, Context, WorldNow);
				break;

			default:
				break;
			}
		}

		if (bWorldChanged || !WriteIndices.empty())
		{
			WorldEpoch.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void HandleScatterSpawn(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		if (WorldNow == nullptr)
		{
			Entry.Status = EMaspStatusType::Unsupported;
			return;
		}
		FAgentUndoRecord Undo;
		Undo.Type = EMaspUndoOpType::EntityCreate;
		const std::size_t Instances = Entry.SpawnPositions.size() / 3u;
		for (std::size_t Index = 0; Index < Instances; ++Index)
		{
			Maho::FTransformComponent Transform;
			Transform.Position = Maho::FVec3{ Entry.SpawnPositions[Index * 3u],
				Entry.SpawnPositions[Index * 3u + 1u], Entry.SpawnPositions[Index * 3u + 2u] };
			Maho::FMeshRenderComponent Mesh;
			Mesh.MeshId = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Sphere);
			Mesh.bVisible = true;
			const Maho::FEntity Entity =
				WorldNow->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(Transform,
					Mesh);
			if (Entity.IsValid())
			{
				Undo.Entities.push_back(Entity);
				EntityRevisions[MaspEntityKey(Entity.Index, Entity.Generation)] = 1u;
				MarkEntityCreated(Entry.SessionId, Entity);
			}
		}
		Entry.SpawnPositions.clear();
		Stats.TotalEntityOps += Undo.Entities.size();
		if (!Undo.Entities.empty())
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.Undo.PushUndo(std::move(Undo));
			}
		}
	}

	void HandleEntityCreate(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspReader   Reader(Entry.Payload);
		std::uint32_t Count = 0;
		if (!Reader.U32(Count) || Count > KMaxEntitiesPerRequest
			|| Reader.Remaining()
				< static_cast<std::size_t>(Count) * Maho::AgentBus::KMaspEntityCreateRecordBytes)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}

		std::vector<Maho::FEntity> Created;
		Created.reserve(Count);
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			FMaspEntityCreateRecord Record;
			if (!MaspReadEntityCreateRecord(Reader, Record))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
			Maho::FTransformComponent Transform;
			Transform.Position =
				Maho::FVec3{ Record.Position[0], Record.Position[1], Record.Position[2] };
			Transform.RotationEuler =
				Maho::FVec3{ Record.Rotation[0], Record.Rotation[1], Record.Rotation[2] };
			Transform.Scale = Maho::FVec3{ Record.Scale[0], Record.Scale[1], Record.Scale[2] };

			Maho::FMeshRenderComponent Mesh;
			Mesh.MeshId    = Record.MeshId;
			Mesh.BaseColor = Maho::FVec4{ Record.Color[0], Record.Color[1], Record.Color[2],
				Record.Color[3] };
			Mesh.bVisible = true;

			const Maho::FEntity Entity =
				WorldNow->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(Transform,
					Mesh);
			if (!Entity.IsValid())
			{
				continue;
			}
			Created.push_back(Entity);
			EntityRevisions[MaspEntityKey(Entity.Index, Entity.Generation)] = 1u;
			// M-F1 staging: while this session has an ACTIVE staging, the entity is BOUND to it and
			// stays out of the dirty set until the staging is merged.
			MarkEntityCreated(Entry.SessionId, Entity);
		}

		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Created.size()));
		for (const Maho::FEntity& Entity : Created)
		{
			Writer.U32(Entity.Index);
			Writer.U32(Entity.Generation);
		}
		Entry.Status = EMaspStatusType::Ok;
		Stats.TotalEntityOps += Created.size();

		if (!Created.empty())
		{
			FAgentUndoRecord Record;
			Record.Type     = EMaspUndoOpType::EntityCreate;
			Record.Entities = std::move(Created);
			const auto It   = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.Undo.PushUndo(std::move(Record));
			}
		}
	}

	void HandleEntityPatch(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspReader   Reader(Entry.Payload);
		std::uint32_t Count = 0;
		if (!Reader.U32(Count) || Count > KMaxEntitiesPerRequest
			|| Reader.Remaining()
				< static_cast<std::size_t>(Count) * Maho::AgentBus::KMaspEntityPatchRecordBytes)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}

		std::vector<FMaspEntityPatchRecord> Records(Count);
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			if (!MaspReadEntityPatchRecord(Reader, Records[Index]))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
		}

		// ── Admission: the WHOLE batch is decided before a single byte is written ───────────────────
		//
		// Three refusals, each precise, because a client must never receive "count = what I asked for"
		// for work that did not happen:
		//   * `NotFound` -- the handle is gone, or it is not a project object (no persistent identity and
		//     no session revision) => nothing is applied, nothing is counted;
		//   * `NotFound` -- the entity exists but does not own BOTH components this request writes. The
		//     write loop below used to `continue` on that and still reply with the REQUESTED count, i.e. a
		//     successful-looking reply for a batch that changed nothing. It is a refusal now;
		//   * `Conflict` -- the caller's `ExpectedRevision` is stale. The reply carries the offending
		//     record index plus the LIVE revision, so a client can re-read and retry without guessing.
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			const FMaspEntityPatchRecord& Record = Records[Index];
			const Maho::FEntity           Entity{ Record.Index, Record.Generation };
			if (!WorldNow->IsAlive(Entity))
			{
				Fail(Entry, EMaspStatusType::NotFound);
				return;
			}
			if (WorldNow->GetComponent<Maho::FTransformComponent>(Entity) == nullptr
				|| WorldNow->GetComponent<Maho::FMeshRenderComponent>(Entity) == nullptr)
			{
				Fail(Entry, EMaspStatusType::NotFound);
				return;
			}

			const std::uint64_t CurrentRevision =
				ResolveEntityRevision(WorldNow, Record.Index, Record.Generation);
			const Maho::EEntityEditAdmissionType Admission =
				Maho::AdmitEntityEdit(CurrentRevision, Record.ExpectedRev);
			if (Admission == Maho::EEntityEditAdmissionType::NotFound)
			{
				// No identity and no session revision: this row is not an editable project object.
				Fail(Entry, EMaspStatusType::NotFound);
				return;
			}
			if (Admission == Maho::EEntityEditAdmissionType::Conflict)
			{
				++Stats.TotalConflicts;
				Entry.Status = EMaspStatusType::Conflict;
				Entry.ReplyBody.clear();
				FMaspWriter Writer(Entry.ReplyBody);
				Writer.U32(Index);
				Writer.U64(CurrentRevision);
				Entry.ReplyRevision = CurrentRevision;
				return;
			}
		}

		// ── Apply: every record is admissible, so every record is written and every record is counted ──
		FAgentUndoRecord Undo;
		Undo.Type = EMaspUndoOpType::EntityPatch;
		std::vector<Maho::AgentBus::FMaspEntityPatchResult> Results;
		Results.reserve(Records.size());
		std::uint64_t HighestRevision = 0;
		for (const FMaspEntityPatchRecord& Record : Records)
		{
			const Maho::FEntity Entity{ Record.Index, Record.Generation };
			Maho::FTransformComponent* Transform =
				WorldNow->GetComponent<Maho::FTransformComponent>(Entity);
			Maho::FMeshRenderComponent* Mesh =
				WorldNow->GetComponent<Maho::FMeshRenderComponent>(Entity);
			// The admission pass proved both are present; this is a belt-and-braces check that can only
			// fire if the container changed under us, and it must never silently shrink the count.
			if (Transform == nullptr || Mesh == nullptr)
			{
				Fail(Entry, EMaspStatusType::InternalError);
				return;
			}
			Undo.Entities.push_back(Entity);
			Undo.Transforms.push_back(*Transform);
			Undo.Meshes.push_back(*Mesh);

			Transform->Position =
				Maho::FVec3{ Record.Position[0], Record.Position[1], Record.Position[2] };
			Mesh->BaseColor = Maho::FVec4{ Record.Color[0], Record.Color[1], Record.Color[2],
				Record.Color[3] };

			Undo.AfterTransforms.push_back(*Transform);
			Undo.AfterMeshes.push_back(*Mesh);
			MarkEntityTouched(Entry.SessionId, Entity);

			Maho::AgentBus::FMaspEntityPatchResult Result;
			Result.Index       = Record.Index;
			Result.Generation  = Record.Generation;
			Result.NewRevision = CommitEntityRevision(WorldNow, Record.Index, Record.Generation);
			HighestRevision    = (std::max)(HighestRevision, Result.NewRevision);
			Results.push_back(Result);
		}

		// The receipt is the ANSWER, not the request: `applied == Results.size()` and each record carries
		// the revision its own object now holds. `ReplyRevision` (the `GenericResponse` field) carries the
		// highest of them, so a single-entity client reads a non-zero revision from the header and a
		// multi-entity client reads every one from the body -- the pre-fix reply carried neither.
		Entry.Status        = EMaspStatusType::Ok;
		Entry.ReplyRevision = HighestRevision;
		Stats.TotalEntityOps += Results.size();
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Results.size()));
		for (const Maho::AgentBus::FMaspEntityPatchResult& Result : Results)
		{
			Maho::AgentBus::MaspWriteEntityPatchResult(Writer, Result);
		}
		if (!Undo.Entities.empty())
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.Undo.PushUndo(std::move(Undo));
			}
		}
	}

	void HandleEntityDestroy(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspReader   Reader(Entry.Payload);
		std::uint32_t Count = 0;
		if (!Reader.U32(Count) || Count > KMaxEntitiesPerRequest
			|| Reader.Remaining() < static_cast<std::size_t>(Count) * 8u)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}

		FAgentUndoRecord Undo;
		Undo.Type            = EMaspUndoOpType::EntityDestroy;
		std::uint32_t Destroyed = 0;
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			std::uint32_t EntityIndex = 0;
			std::uint32_t Generation  = 0;
			if (!Reader.U32(EntityIndex) || !Reader.U32(Generation))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return;
			}
			const Maho::FEntity Entity{ EntityIndex, Generation };
			if (!WorldNow->IsAlive(Entity))
			{
				continue;
			}
			const Maho::FTransformComponent* Transform =
				WorldNow->GetComponent<Maho::FTransformComponent>(Entity);
			const Maho::FMeshRenderComponent* Mesh =
				WorldNow->GetComponent<Maho::FMeshRenderComponent>(Entity);
			if (Transform != nullptr && Mesh != nullptr)
			{
				Undo.Entities.push_back(Entity);
				Undo.Transforms.push_back(*Transform);
				Undo.Meshes.push_back(*Mesh);
			}
			if (WorldNow->DestroyEntity(Entity))
			{
				++Destroyed;
			}
			// A destroyed entity leaves every dirty set and every staging binding with its revision.
			MarkEntityDestroyed(Entity);
		}

		Entry.Status = EMaspStatusType::Ok;
		Stats.TotalEntityOps += Destroyed;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(Destroyed);
		if (!Undo.Entities.empty())
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.Undo.PushUndo(std::move(Undo));
			}
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// M-F1 Phase C: staging (0x0013..0x0015)
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief `StagingBeginReq`: opens a scope and makes it this session's ACTIVE staging.
	///
	/// Nothing in the world changes yet -- that is the whole point of a staging. What changes is the
	/// RULE the session's next `EntityBatchCreateReq` / `EntityBatchSpawnPrefabReq` obeys: the created
	/// entities are bound to this id and stay out of the dirty set until `Merge`.
	void HandleStagingBegin(FBatchEntry& Entry)
	{
		FMaspStagingBeginRequest Request;
		if (!MaspDecodeStagingBeginRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		const auto It = Sessions.find(Entry.SessionId);
		if (It == Sessions.end())
		{
			// A staging must have an owner: an unregistered session cannot be given one, because the
			// auto-binding rule below reads `ActiveStagingId` off exactly this slot.
			Fail(Entry, EMaspStatusType::NotFound);
			return;
		}

		// One ACTIVE staging per session. Opening a second scope RETIRES the first one instead of
		// silently swapping the field: the previous entities would otherwise become unreachable-but-
		// bound, which is precisely the state "Merge or Discard" is supposed to make impossible.
		if (It->second.ActiveStagingId != 0u)
		{
			FStagingRecord* Previous = Stagings.Find(It->second.ActiveStagingId);
			if (Previous != nullptr && Previous->IsActive())
			{
				Previous->StatusType      = EMaspStagingStatusType::Merged;
				Previous->bPreviewVisible = true;
				const std::vector<Maho::FEntity> Entities = Previous->Entities;
				for (const Maho::FEntity& Entity : Entities)
				{
					if (!Entity.IsValid())
					{
						continue;
					}
					if (WorldCache != nullptr)
					{
						if (Maho::FMeshRenderComponent* Mesh =
								WorldCache->GetComponent<Maho::FMeshRenderComponent>(Entity);
							Mesh != nullptr)
						{
							Mesh->bVisible = true;
						}
					}
					AddEntityToDirtySet(Entry.SessionId, Entity);
				}
				(void)Stagings.UnbindAll(Previous->StagingId);
			}
			It->second.ActiveStagingId = 0u;
		}

		const std::uint32_t StagingId = Stagings.Begin(Entry.SessionId, Request.Label);
		It->second.ActiveStagingId    = StagingId;

		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(StagingId);
	}

	/// @brief `StagingActionReq`: preview on / off, merge (publish) or discard (destroy).
	/// @return `true` when the world (the entity set or a component) actually changed.
	bool HandleStagingAction(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspStagingActionRequest Request;
		if (!MaspDecodeStagingActionRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}
		FStagingRecord* Record = Stagings.Find(Request.StagingId);
		if (Record == nullptr)
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return false;
		}
		if (!Record->IsActive())
		{
			// A merged / discarded scope is terminal: merging twice would double-publish a dirty set
			// and discarding twice would try to destroy handles that are already gone.
			Fail(Entry, EMaspStatusType::Conflict);
			return false;
		}
		if (Request.ActionType != EMaspStagingActionType::PreviewOn
			&& Request.ActionType != EMaspStagingActionType::PreviewOff && WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return false;
		}

		FMaspStagingActionResult Result;
		Result.StagingId = Record->StagingId;
		// Every action reports how many entities the scope holds, INCLUDING a preview toggle: a
		// manager session that flipped the preview needs to know how many objects it just hid.
		Result.AffectedEntityCount = static_cast<std::uint16_t>((std::min)(Record->Entities.size(),
			static_cast<std::size_t>(65535u)));

		const auto SetVisible = [this, Record](bool bVisible)
		{
			for (const Maho::FEntity& Entity : Record->Entities)
			{
				if (!Entity.IsValid() || WorldCache == nullptr)
				{
					continue;
				}
				if (Maho::FMeshRenderComponent* Mesh =
						WorldCache->GetComponent<Maho::FMeshRenderComponent>(Entity);
					Mesh != nullptr)
				{
					Mesh->bVisible = bVisible;
				}
			}
		};

		bool bWorldChanged = false;
		switch (Request.ActionType)
		{
		case EMaspStagingActionType::PreviewOn:
			Record->bPreviewVisible = true;
			SetVisible(true);
			bWorldChanged = true;
			break;
		case EMaspStagingActionType::PreviewOff:
			Record->bPreviewVisible = false;
			SetVisible(false);
			bWorldChanged = true;
			break;
		case EMaspStagingActionType::Merge:
		{
			// PUBLISH. The order matters: make the entities visible (a merged entity must never be an
			// invisible one), bind them to the OWNER's dirty set, then release the binding. After this
			// the staging is a tombstone (`Merged`) and its entity list is empty by construction.
			SetVisible(true);
			Record->bPreviewVisible = true;
			for (const Maho::FEntity& Entity : Record->Entities)
			{
				AddEntityToDirtySet(Record->OwnerSessionId, Entity);
			}
			(void)Stagings.UnbindAll(Record->StagingId);
			Record->StatusType = EMaspStagingStatusType::Merged;
			bWorldChanged      = true;
			break;
		}
		case EMaspStagingActionType::Discard:
		{
			// THROW AWAY. Every LIVE entity of the scope is destroyed (an entity another session
			// already destroyed is simply skipped), and it leaves every dirty set on the way out.
			if (WorldNow != nullptr)
			{
				const std::vector<Maho::FEntity> Entities = Record->Entities;
				for (const Maho::FEntity& Entity : Entities)
				{
					if (!Entity.IsValid() || !WorldNow->IsAlive(Entity))
					{
						MarkEntityDestroyed(Entity);
						continue;
					}
					(void)WorldNow->DestroyEntity(Entity);
					MarkEntityDestroyed(Entity);
				}
			}
			(void)Stagings.UnbindAll(Record->StagingId);
			Record->StatusType = EMaspStagingStatusType::Discarded;
			// The owner loses its active scope: the next create must not silently join a dead one.
			const auto OwnerIt = Sessions.find(Record->OwnerSessionId);
			if (OwnerIt != Sessions.end() && OwnerIt->second.ActiveStagingId == Record->StagingId)
			{
				OwnerIt->second.ActiveStagingId = 0u;
			}
			bWorldChanged = true;
			break;
		}
		default:
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}

		Result.StatusType      = Record->StatusType;
		Result.bPreviewVisible = Record->bPreviewVisible;
		Entry.Status           = EMaspStatusType::Ok;
		Entry.bHasFinalReply   = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWriteStagingActionResult(Writer, Result);
		return bWorldChanged;
	}

	/// @brief `StagingListReq`: the whole staging table (id, owner, status, preview flag, entity count).
	void HandleStagingList(FBatchEntry& Entry)
	{
		const std::vector<FStagingRecord>& Records = Stagings.GetAll();
		const std::size_t Count = (std::min)(Records.size(), static_cast<std::size_t>(KMaspMaxStagingRecords));
		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Count));
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const FStagingRecord& Record = Records[Index];
			FMaspStagingInfoRecord Info;
			Info.StagingId      = Record.StagingId;
			Info.OwnerSessionId = Record.OwnerSessionId;
			Info.StatusType     = Record.StatusType;
			Info.bPreviewVisible = Record.bPreviewVisible;
			Info.Label          = Record.Label.substr(0, KMaspMaxStagingLabelBytes);
			Info.EntityCount    = static_cast<std::uint32_t>(Record.Entities.size());
			MaspWriteStagingInfoRecord(Writer, Info);
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// M-F1 Phase C: prefab batch spawn (0x0034) / reflected patch (0x0035) / paged list (0x0036)
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief `EntityBatchSpawnPrefabReq`: instances real `PF_*.masset` hierarchies by stable guid.
	///
	/// The failure contract is the plan's: an all-zero guid (or a shape the wire cannot hold) is
	/// `BadRequest`; a NON-ZERO guid that no content-root registry entry resolves, or one whose
	/// `SpawnPrefabByGuid` fails, is `NotFound` -- a successful reply is never fabricated for a prefab
	/// that was not created.
	bool HandleEntityBatchSpawnPrefab(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspReader   Reader(Entry.Payload);
		std::uint32_t Count = 0;
		if (!Reader.U32(Count) || Count > KMaxPrefabSpawnsPerRequest
			|| Reader.Remaining() < static_cast<std::size_t>(Count) * KMaspPrefabSpawnRecordBytes)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return false;
		}

		std::vector<FMaspPrefabSpawnRecord> Records(Count);
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			if (!MaspReadPrefabSpawnRecord(Reader, Records[Index]))
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return false;
			}
			if (!Records[Index].HasGuid())
			{
				Fail(Entry, EMaspStatusType::BadRequest);
				return false;
			}
		}

		// Validate EVERY guid BEFORE the first entity is created: a batch either resolves as a whole
		// or reports `NotFound` without leaving half a prefab behind.
		Maho::IAssetService* AssetNow = Maho::GetAssetService();
		if (AssetNow != nullptr)
		{
			for (const FMaspPrefabSpawnRecord& Record : Records)
			{
				Maho::FAssetRegistryEntry RegistryEntry;
				const Maho::FAssetGuid   Guid{ Record.GuidHigh, Record.GuidLow };
				if (!AssetNow->FindRegistryEntry(Guid, RegistryEntry))
				{
					Fail(Entry, EMaspStatusType::NotFound);
					return false;
				}
			}
		}

		FAgentUndoRecord Undo;
		Undo.Type = EMaspUndoOpType::PrefabSpawn;
		std::vector<Maho::FEntity> Created;
		for (const FMaspPrefabSpawnRecord& Record : Records)
		{
			const Maho::FAssetGuid   Guid{ Record.GuidHigh, Record.GuidLow };
			const Maho::FVec3        Origin{ Record.Position[0], Record.Position[1],
                Record.Position[2] };
			std::vector<Maho::FEntity> Spawned;
			if (!WorldNow->SpawnPrefabByGuid(Guid, Origin, &Spawned))
			{
				// A failure mid-batch keeps what was already created (a prefab hierarchy cannot be
				// un-created atomically), but it MUST stay reversible: the partial batch is pushed
				// onto this session's undo stack before the `NotFound` reply, so the caller can
				// rewind it with one `AgentUndoReq` instead of leaking untracked entities.
				if (!Undo.Entities.empty())
				{
					const auto It = Sessions.find(Entry.SessionId);
					if (It != Sessions.end())
					{
						It->second.Undo.PushUndo(std::move(Undo));
					}
				}
				Fail(Entry, EMaspStatusType::NotFound);
				return false;
			}
			for (const Maho::FEntity& Entity : Spawned)
			{
				if (!Entity.IsValid())
				{
					continue;
				}
				if (Maho::FTransformComponent* Transform =
						WorldNow->GetComponent<Maho::FTransformComponent>(Entity);
					Transform != nullptr)
				{
					// The origin was applied by the spawn; rotation and scale are this record's own.
					Transform->RotationEuler.X += Record.Rotation[0];
					Transform->RotationEuler.Y += Record.Rotation[1];
					Transform->RotationEuler.Z += Record.Rotation[2];
					Transform->Scale = Maho::FVec3{ Record.Scale[0], Record.Scale[1], Record.Scale[2] };
				}
				EntityRevisions[MaspEntityKey(Entity.Index, Entity.Generation)] = 1u;
				MarkEntityCreated(Entry.SessionId, Entity);
				Created.push_back(Entity);

				// The snapshots are what a REDO rebuilds after an Undo destroyed the instance.
				Undo.Entities.push_back(Entity);
				if (const Maho::FTransformComponent* Transform =
						WorldNow->GetComponent<Maho::FTransformComponent>(Entity);
					Transform != nullptr)
				{
					Undo.Transforms.push_back(*Transform);
				}
				else
				{
					Undo.Transforms.push_back(Maho::FTransformComponent{});
				}
				if (const Maho::FMeshRenderComponent* Mesh =
						WorldNow->GetComponent<Maho::FMeshRenderComponent>(Entity);
					Mesh != nullptr)
				{
					Undo.Meshes.push_back(*Mesh);
				}
				else
				{
					Undo.Meshes.push_back(Maho::FMeshRenderComponent{});
				}
			}
		}

		Entry.Status = EMaspStatusType::Ok;
		Stats.TotalEntityOps += Created.size();
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Created.size()));
		for (const Maho::FEntity& Entity : Created)
		{
			Writer.U32(Entity.Index);
			Writer.U32(Entity.Generation);
		}
		if (!Undo.Entities.empty())
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.Undo.PushUndo(std::move(Undo));
			}
		}
		return !Created.empty();
	}

	/// @brief `EntityComponentPatchJsonReq`: an OCC-guarded reflected delta patch.
	///
	/// The exact three steps a patch must be, in order:
	///   1. capture the BINARY `Before` image through `IArchiveService` (the undo authority);
	///   2. apply the JSON delta in place (`DeserializeRaw(..., Json)`), restoring `Before` if the codec
	///      rejects it -- a rejected patch must leave the component byte-identical;
	///   3. capture the BINARY `After` image, bump the revision and push the undo record, so
	///      `AgentUndoReq` / `AgentRedoReq` restore the two images exactly.
	bool HandleEntityComponentPatchJson(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspComponentPatchJsonRequest Request;
		if (!MaspDecodeComponentPatchJsonRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}
		const void* TypeId = ResolveStandardComponentTypeId(Request.ComponentName);
		if (TypeId == nullptr)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return false;
		}
		Maho::IArchiveService* Archive = Maho::GetArchiveService();
		Maho::IReflectRegistry* Reflect = Maho::GetReflectRegistry();
		Maho::IECSRegistry*    Registry = WorldNow->GetRegistry();
		if (Archive == nullptr || Reflect == nullptr || Registry == nullptr)
		{
			// Without the archive there is no honest before / after image, without reflection there is
			// no field table to delta against, and without a registry there is nothing to patch: all
			// three are `Unsupported`, never a silent partial write.
			Fail(Entry, EMaspStatusType::Unsupported);
			return false;
		}
		if (!Reflect->HasType(TypeId))
		{
			// The engine has reflection installed but this type was never published: a patch cannot
			// invent a descriptor, so the request is `Unsupported` rather than a misleading `Ok`.
			Fail(Entry, EMaspStatusType::Unsupported);
			return false;
		}

		const Maho::FEntity Entity{ Request.Index, Request.Generation };
		if (!WorldNow->IsAlive(Entity))
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return false;
		}
		if (!Registry->HasComponentRaw(Entity, TypeId))
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return false;
		}
		const std::uint64_t CurrentRevision =
			ResolveEntityRevision(WorldNow, Request.Index, Request.Generation);
		if (Request.ExpectedRev != 0u && Request.ExpectedRev != CurrentRevision)
		{
			++Stats.TotalConflicts;
			Entry.Status = EMaspStatusType::Conflict;
			Entry.ReplyBody.clear();
			FMaspWriter Writer(Entry.ReplyBody);
			Writer.U32(Request.Index);
			Writer.U64(CurrentRevision);
			// The frame header carries the LIVE revision of the refused object, so a client that retries
			// straight from the reply does not have to re-read anything (and never sees a `0`).
			Entry.ReplyRevision = CurrentRevision;
			Entry.bHasFinalReply = true;
			return false;
		}

		void* Component = Registry->GetComponentRaw(Entity, TypeId, true);
		if (Component == nullptr)
		{
			Fail(Entry, EMaspStatusType::InternalError);
			return false;
		}

		std::vector<std::byte> Before;
		if (!Archive->SerializeRaw(Component, TypeId, Maho::EArchiveFormatType::Binary, Before).bSucceeded)
		{
			Fail(Entry, EMaspStatusType::InternalError);
			return false;
		}

		const auto* JsonBytes = reinterpret_cast<const std::byte*>(Request.PatchJson.data());
		const Maho::FArchiveResult Applied = Archive->DeserializeRaw(Component, TypeId,
			Maho::EArchiveFormatType::Json,
			std::span<const std::byte>(JsonBytes, Request.PatchJson.size()));
		if (!Applied.bSucceeded)
		{
			// Restore the pre-patch bytes: a codec may have applied a prefix before it failed, and a
			// half-patched component is the one state a rejected request must not leave behind.
			(void)Archive->DeserializeRaw(Component, TypeId, Maho::EArchiveFormatType::Binary,
				std::span<const std::byte>(Before.data(), Before.size()));
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}

		std::vector<std::byte> After;
		if (!Archive->SerializeRaw(Component, TypeId, Maho::EArchiveFormatType::Binary, After).bSucceeded)
		{
			(void)Archive->DeserializeRaw(Component, TypeId, Maho::EArchiveFormatType::Binary,
				std::span<const std::byte>(Before.data(), Before.size()));
			Fail(Entry, EMaspStatusType::InternalError);
			return false;
		}

		const std::uint64_t NewRevision =
			CommitEntityRevision(WorldNow, Request.Index, Request.Generation);
		MarkEntityTouched(Entry.SessionId, Entity);

		FAgentUndoRecord Undo;
		Undo.Type          = EMaspUndoOpType::ComponentPatchJson;
		Undo.PatchEntity   = Entity;
		Undo.ComponentName = Request.ComponentName;
		Undo.BeforeBinary  = std::move(Before);
		Undo.AfterBinary   = std::move(After);
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.Undo.PushUndo(std::move(Undo));
			}
		}

		Entry.Status = EMaspStatusType::Ok;
		Stats.TotalEntityOps += 1u;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		FMaspComponentPatchJsonResult Result;
		Result.Index       = Request.Index;
		Result.Generation  = Request.Generation;
		Result.NewRevision = NewRevision;
		MaspWriteComponentPatchJsonResult(Writer, Result);
		return true;
	}

	/// @brief `EntityListReq`: the paged read model (84-byte records, missing components as sentinels).
	void HandleEntityList(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspEntityListRequest Request;
		if (!MaspDecodeEntityListRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}
		std::uint32_t Limit = (Request.Limit == 0u) ? KMaspDefaultEntityListLimit : Request.Limit;
		Limit               = (std::min)(Limit, KMaspMaxEntityListLimit);

		CollectLiveEntities(WorldNow, LiveEntities);
		const std::uint32_t Total = static_cast<std::uint32_t>(LiveEntities.size());
		const std::uint32_t Begin = (std::min)(Request.Offset, Total);
		const std::uint32_t End   = (std::min)(Total, Begin + Limit);

		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		Entry.ReplyBody.reserve(8u + static_cast<std::size_t>(End - Begin) * KMaspEntityListRecordBytes);
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(Total);
		Writer.U32(End - Begin);
		for (std::uint32_t Index = Begin; Index < End; ++Index)
		{
			const Maho::FEntity Entity = LiveEntities[Index];
			FMaspEntityListRecord Record;
			Record.Index      = Entity.Index;
			Record.Generation = Entity.Generation;
			Record.Revision   = ResolveEntityRevision(WorldNow, Entity.Index, Entity.Generation);
			Record.StagingId  = Stagings.FindOwningStagingId(Entity);

			// A component-less entity answers with the documented SENTINELS instead of an error: a
			// transform-only prefab node is a legal entity, and a list that skipped it would lie about
			// the entity count.
			if (const Maho::FTransformComponent* Transform =
					WorldNow->GetComponent<Maho::FTransformComponent>(Entity);
				Transform != nullptr)
			{
				Record.Position[0] = Transform->Position.X;
				Record.Position[1] = Transform->Position.Y;
				Record.Position[2] = Transform->Position.Z;
				Record.Scale[0]    = Transform->Scale.X;
				Record.Scale[1]    = Transform->Scale.Y;
				Record.Scale[2]    = Transform->Scale.Z;
			}
			if (const Maho::FMeshRenderComponent* Mesh =
					WorldNow->GetComponent<Maho::FMeshRenderComponent>(Entity);
				Mesh != nullptr)
			{
				Record.MeshId  = Mesh->MeshId;
				Record.bVisible = Mesh->bVisible;
				Record.Color[0] = Mesh->BaseColor.X;
				Record.Color[1] = Mesh->BaseColor.Y;
				Record.Color[2] = Mesh->BaseColor.Z;
				Record.Color[3] = Mesh->BaseColor.W;
			}

			Maho::FEntityGuid Guid;
			if (WorldNow->FindGuidByEntity(Entity, Guid))
			{
				Record.GuidHigh = Guid.High;
				Record.GuidLow  = Guid.Low;
			}
			MaspWriteEntityListRecord(Writer, Record);
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// M-F1 Phase C: OFPA partition save (0x0037) / directory load (0x0038)
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief `WorldSaveDirtyRegionsReq`: writes THIS session's dirty entities (or the whole world).
	///
	/// The two modes exist because two different questions are being asked:
	///   - `saveAllFlag == 0` is the multi-agent default: only what this session created / modified is
	///     handed to `SaveWorldEntitiesToDirectory`, so two agents saving two regions write two
	///     DISJOINT file sets and neither can clobber the other's `.mentity` documents;
	///   - `saveAllFlag == 1` is the "snapshot the world" case: every live entity EXCEPT the ones an
	///     unpublished staging still holds (a preview must never reach the disk).
	void HandleWorldSaveDirtyRegions(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspWorldSaveDirtyRegionsRequest Request;
		if (!MaspDecodeWorldSaveDirtyRegionsRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (Request.WorldDir.empty())
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}

		std::vector<Maho::FEntity> SaveEntities;
		if (Request.bSaveAll)
		{
			CollectLiveEntities(WorldNow, SaveEntities);
			Stagings.CollectActiveEntities(BoundEntities);
			if (!BoundEntities.empty())
			{
				std::unordered_set<std::uint64_t> Held;
				Held.reserve(BoundEntities.size());
				for (const Maho::FEntity& Entity : BoundEntities)
				{
					Held.insert(MaspEntityKey(Entity.Index, Entity.Generation));
				}
				SaveEntities.erase(std::remove_if(SaveEntities.begin(), SaveEntities.end(),
									   [&Held](const Maho::FEntity& Entity)
									   {
										   return Held.count(MaspEntityKey(Entity.Index,
													  Entity.Generation)) != 0u;
									   }),
					SaveEntities.end());
			}
		}
		else
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It == Sessions.end())
			{
				Fail(Entry, EMaspStatusType::NotFound);
				return;
			}
			SaveEntities.reserve(It->second.DirtyEntities.size());
			for (const std::uint64_t Key : It->second.DirtyEntities)
			{
				std::uint32_t Index      = 0;
				std::uint32_t Generation = 0;
				MaspUnpackEntityKey(Key, Index, Generation);
				const Maho::FEntity Entity{ Index, Generation };
				if (WorldNow->IsAlive(Entity))
				{
					SaveEntities.push_back(Entity);
				}
				else
				{
					// A handle that died without going through `EntityBatchDestroyReq` (an undo, a
					// discard) is pruned here: a permanently-dead dirty key would make every later
					// save skip a slot forever.
					DeadDirtyKeys.push_back(Key);
				}
			}
			for (const std::uint64_t Key : DeadDirtyKeys)
			{
				It->second.DirtyEntities.erase(Key);
			}
			DeadDirtyKeys.clear();
		}
		if (SaveEntities.size() > KMaxDirtySaveEntities)
		{
			SaveEntities.resize(KMaxDirtySaveEntities);
		}

		std::vector<Maho::FWorldEntitySaveEntry> Entries;
		Entries.reserve(SaveEntities.size());
		for (const Maho::FEntity& Entity : SaveEntities)
		{
			Maho::FWorldEntitySaveEntry SaveEntry;
			SaveEntry.Entity     = Entity;
			SaveEntry.LayerName  = Request.DefaultLayerName;
			SaveEntry.DisplayName.clear();
			Entries.push_back(std::move(SaveEntry));
		}

		Maho::FWorldRegionSaveResult SaveResult;
		std::string                  SaveError;
		const bool bSaved = WorldNow->SaveWorldEntitiesToDirectory(Request.WorldDir,
			std::span<const Maho::FWorldEntitySaveEntry>(Entries.data(), Entries.size()),
			static_cast<double>(Request.CellSizeMetres), Request.bSaveAll, SaveResult, &SaveError);
		if (!bSaved)
		{
			// The dirty set is deliberately NOT cleared: a failed write must not lose the only record
			// of what still needs to reach the disk.
			Fail(Entry, EMaspStatusType::InternalError);
			return;
		}

		FMaspWorldSaveDirtyRegionsResult Result;
		Result.SavedEntities    = SaveResult.SavedEntityCount;
		Result.SavedRegions     = SaveResult.SavedRegionCount;
		Result.SavedLayers      = SaveResult.SavedLayerCount;
		Result.WrittenFilesJson = BuildJsonStringArray(SaveResult.WrittenRelativePaths);
		if (!Request.bSaveAll)
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.DirtyEntities.clear();
			}
		}

		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWriteWorldSaveDirtyRegionsResult(Writer, Result);
	}

	/// @brief `WorldLoadDirectoryReq`: reads an OFPA world directory back INTO the active world.
	bool HandleWorldLoadDirectory(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspWorldLoadDirectoryRequest Request;
		if (!MaspDecodeWorldLoadDirectoryRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}
		if (Request.WorldDir.empty())
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return false;
		}

		Maho::FLoadedWorldPackage Package;
		std::string                LoadError;
		if (!WorldNow->LoadWorldPackageFromDirectory(Request.WorldDir, Package, &LoadError))
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return false;
		}
		const std::size_t Spawned = WorldNow->SpawnWorldPackage(Package, Request.bClearFirst);
		if (Request.bClearFirst)
		{
			// Every handle the staging table / dirty sets knew belongs to a world that no longer
			// exists, so both are reset instead of being carried over a full replace.
			Stagings.Clear();
			for (auto& Pair : Sessions)
			{
				Pair.second.DirtyEntities.clear();
				Pair.second.ActiveStagingId = 0u;
			}
		}

		// The revision table is rebuilt from the entities that actually exist now: a stale entry would
		// answer `Conflict` for an entity whose revision started over.
		//
		// T08: an entity the WORLD has given a persistent identity keeps its revision THERE (the world just
		// registered it at `KInitialEntityEditRevision`), so seeding a session row for it would be a second
		// copy of the same number. Only identity-less rows -- i.e. the ones this table is the sole owner of
		// -- are seeded here, which is what keeps the two tiers disjoint.
		EntityRevisions.clear();
		CollectLiveEntities(WorldNow, LiveEntities);
		for (const Maho::FEntity& Entity : LiveEntities)
		{
			Maho::FEntityGuid Identity{};
			if (WorldNow->FindGuidByEntity(Entity, Identity) && Identity.IsValid())
			{
				continue; // the world owns this object's revision
			}
			EntityRevisions[MaspEntityKey(Entity.Index, Entity.Generation)] =
				Maho::KInitialEntityEditRevision;
		}

		// Region count: the DISTINCT region names the loaded entity records carry (a region that has
		// no entity is not something this reply can observe). Layer count is the document's own list.
		std::vector<std::string> Regions;
		Regions.reserve(Package.Entities.size());
		for (const Maho::FWorldEntityRecord& Record : Package.Entities)
		{
			if (Record.Region.empty())
			{
				continue;
			}
			if (std::find(Regions.begin(), Regions.end(), Record.Region) == Regions.end())
			{
				Regions.push_back(Record.Region);
			}
		}

		Maho::AgentBus::FMaspWorldLoadDirectoryResult Result;
		Result.SpawnedEntities = static_cast<std::uint32_t>(Spawned);
		Result.LoadedRegions   = static_cast<std::uint32_t>(Regions.size());
		Result.LoadedLayers    = static_cast<std::uint32_t>(Package.Layers.size());

		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		MaspWriteWorldLoadDirectoryResult(Writer, Result);
		// A full replace is a world change even when the directory holds zero entities: every other
		// agent must re-read its `EntityListReq`, and that is exactly what the epoch tick announces.
		return Spawned != 0u || Request.bClearFirst;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// M-F1 Phase C: asset scan / reload (0x0041..0x0042) + material slot binding (0x0043)
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief `AssetScanContentReq`: indexes every `*.masset` header under a content root.
	void HandleAssetScanContent(FBatchEntry& Entry)
	{
		FMaspAssetScanContentRequest Request;
		if (!MaspDecodeAssetScanContentRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		if (Request.Directory.empty())
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		Maho::IAssetService* AssetNow = Maho::GetAssetService();
		if (AssetNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}
		const std::size_t Indexed = AssetNow->ScanContentRoot(Request.Directory);
		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U32(static_cast<std::uint32_t>(Indexed));
	}

	/// @brief `AssetReloadReq`: hot-reloads one RESIDENT asset behind its stable handle.
	void HandleAssetReload(FBatchEntry& Entry)
	{
		FMaspAssetReloadRequest Request;
		if (!MaspDecodeAssetReloadRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return;
		}
		Maho::IAssetService* AssetNow = Maho::GetAssetService();
		if (AssetNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return;
		}
		const Maho::FAssetGuid Guid{ Request.GuidHigh, Request.GuidLow };
		const Maho::FAssetHandle Handle = AssetNow->ResolveGuidHandle(Guid);
		if (!Handle.IsValid())
		{
			// Not resident == not reloadable: the caller must load (or scan) it first. Reporting
			// `Ok` here would tell an agent its edit landed on a live slot that does not exist.
			Fail(Entry, EMaspStatusType::NotFound);
			return;
		}
		const bool bReloaded = AssetNow->ReloadAssetAsync(Handle);
		if (!bReloaded)
		{
			Fail(Entry, EMaspStatusType::InternalError);
			return;
		}
		Entry.Status         = EMaspStatusType::Ok;
		Entry.bHasFinalReply = true;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U8(1u);
		Writer.U8(0u);
		Writer.U8(0u);
		Writer.U8(0u);
	}

	/// @brief `MaterialAssignSlotReq`: binds one persistent material guid to one MeshRender slot.
	bool HandleMaterialAssignSlot(FBatchEntry& Entry, Maho::IGameWorld* WorldNow)
	{
		FMaspMaterialAssignSlotRequest Request;
		if (!MaspDecodeMaterialAssignSlotRequest(Entry.Payload, Request))
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}
		if (WorldNow == nullptr)
		{
			Fail(Entry, EMaspStatusType::Unsupported);
			return false;
		}
		const Maho::FEntity Entity{ Request.Index, Request.Generation };
		if (!WorldNow->IsAlive(Entity))
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return false;
		}
		Maho::FMeshRenderComponent* Mesh =
			WorldNow->GetComponent<Maho::FMeshRenderComponent>(Entity);
		if (Mesh == nullptr)
		{
			// A material slot only exists on a drawable: a transform-only entity is `NotFound` for
			// this op, not a silent no-op.
			Fail(Entry, EMaspStatusType::NotFound);
			return false;
		}
		if (Request.SlotIndex >= Maho::FMeshRenderComponent::KMaxMaterialSlots)
		{
			Fail(Entry, EMaspStatusType::BadRequest);
			return false;
		}

		FAgentUndoRecord Undo;
		Undo.Type                = EMaspUndoOpType::MaterialAssign;
		Undo.MaterialEntity      = Entity;
		Undo.MaterialSlotIndex   = Request.SlotIndex;
		Undo.MaterialBeforeGuid  = Mesh->MaterialSlotGuids[Request.SlotIndex];
		Undo.MaterialBeforeCount = Mesh->MaterialSlotCount;

		Mesh->MaterialSlotGuids[Request.SlotIndex] = Maho::FAssetGuid{ Request.GuidHigh, Request.GuidLow };
		if (Mesh->MaterialSlotCount <= Request.SlotIndex)
		{
			Mesh->MaterialSlotCount = Request.SlotIndex + 1u;
		}
		Undo.MaterialAfterGuid  = Mesh->MaterialSlotGuids[Request.SlotIndex];
		Undo.MaterialAfterCount = Mesh->MaterialSlotCount;

		// `MaterialAssignSlotReq` carries NO expectation field in the frozen `MASP/1` record (`[u32 index]
		// [u32 generation][u32 slotIndex][u64 matGuidHigh][u64 matGuidLow]`), so this op cannot be
		// OCC-guarded without a protocol version bump. What it CAN do -- and now does -- is commit against
		// the same authority every other edit uses, so the revision it reports is the object's real one.
		const std::uint64_t NewRevision =
			CommitEntityRevision(WorldNow, Request.Index, Request.Generation);
		Entry.ReplyRevision = NewRevision;
		MarkEntityTouched(Entry.SessionId, Entity);
		{
			const auto It = Sessions.find(Entry.SessionId);
			if (It != Sessions.end())
			{
				It->second.Undo.PushUndo(std::move(Undo));
			}
		}

		Entry.Status = EMaspStatusType::Ok;
		Stats.TotalEntityOps += 1u;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		FMaspMaterialAssignSlotResult Result;
		Result.Index       = Request.Index;
		Result.Generation  = Request.Generation;
		Result.SlotIndex   = Request.SlotIndex;
		Result.NewRevision = NewRevision;
		MaspWriteMaterialAssignSlotResult(Writer, Result);
		return true;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// M-F1: the `WorldDeltaEvent (0x9000)` broadcast
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief Sends ONE `WorldDeltaEvent` to every hello-complete session when the epoch moved.
	///
	/// The payload is the frozen shape (`[u64 worldEpoch][u32 changedCellCount][(i32 cx, i32 cz,
	/// u64 rev)]`). `ChangedCells` is the union of the cells this frame's ADMITTED terrain writes
	/// touched, read back at their post-write revision and emitted in `(cx, cz)` order so two runs of
	/// the same frame produce the same bytes. A frame that only touched entities legitimately sends
	/// `changedCellCount == 0`: the epoch is the "something changed, re-read" signal, the cell list is
	/// the optional shortcut for a terrain subscriber.
	void BroadcastWorldDelta(std::uint64_t EpochAtFrameBegin)
	{
#if defined(_WIN32)
		const std::uint64_t EpochNow = WorldEpoch.load(std::memory_order_relaxed);
		if (EpochNow <= EpochAtFrameBegin || !Server.IsRunning())
		{
			return;
		}

		FMaspWorldDeltaEvent Event;
		Event.WorldEpoch = EpochNow;
		CollectFrameChangedCells(Event.ChangedCells);

		std::vector<std::byte> Payload;
		MaspEncodeWorldDeltaEvent(Event, Payload);
		for (const std::uint32_t SessionId : SessionOrder)
		{
			const auto It = Sessions.find(SessionId);
			if (It == Sessions.end() || !It->second.bHelloComplete)
			{
				continue;
			}
			// RequestId 0: an event is not a reply, so it can never be matched against a request id
			// (a client correlates it by `MessageType`, exactly like `HelloResponse`).
			SendRawFrame(SessionId, 0u, EMaspMessageType::WorldDeltaEvent, Payload);
		}
#else
		(void)EpochAtFrameBegin;
#endif
	}

	/// @brief The distinct spatial cells this frame's admitted terrain writes landed in.
	void CollectFrameChangedCells(std::vector<FMaspChangedCellRecord>& OutCells) const
	{
		OutCells.clear();
		for (const FBatchEntry& Entry : Batch)
		{
			if (Entry.WriteType == ETerrainWriteType::None)
			{
				continue;
			}
			Grid.ForEachCellInRect(Entry.Rect, [this, &OutCells](FWorldCellCoord Coord)
				{
					const FCellState* Cell = Grid.FindCell(Coord);
					if (Cell == nullptr)
					{
						return;
					}
					for (FMaspChangedCellRecord& Existing : OutCells)
					{
						if (Existing.CellX == Coord.CX && Existing.CellZ == Coord.CZ)
						{
							Existing.Revision = (std::max)(Existing.Revision, Cell->Revision);
							return;
						}
					}
					OutCells.push_back(FMaspChangedCellRecord{ Coord.CX, Coord.CZ, Cell->Revision });
				});
		}
		std::sort(OutCells.begin(), OutCells.end(),
			[](const FMaspChangedCellRecord& Lhs, const FMaspChangedCellRecord& Rhs)
			{
				if (Lhs.CellX != Rhs.CellX)
				{
					return Lhs.CellX < Rhs.CellX;
				}
				return Lhs.CellZ < Rhs.CellZ;
			});
	}

	// ── Per-session undo / redo ──────────────────────────────────────────────────────────────────

	void HandleUndo(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow, Maho::IGameWorld* WorldNow)
	{
		const auto It = Sessions.find(Entry.SessionId);
		if (It == Sessions.end())
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return;
		}
		FAgentUndoRecord Record;
		if (!It->second.Undo.PopUndo(Record))
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return;
		}

		const bool bForce =
			!Entry.Payload.empty() && std::to_integer<std::uint8_t>(Entry.Payload[0]) != 0u;
		FAgentUndoRecord RedoRecord;
		if (!ApplyUndoRecord(Record, bForce, Entry.SessionId, TerrainNow, WorldNow, RedoRecord))
		{
			// A revision-checked overwrite could not be rolled back: the edit stays on the stack so the
			// caller can force it instead of silently losing history.
			It->second.Undo.PushUndo(std::move(Record));
			++Stats.TotalConflicts;
			Fail(Entry, EMaspStatusType::Conflict);
			return;
		}

		const std::uint8_t UndoneType = static_cast<std::uint8_t>(Record.Type);
		It->second.Undo.PushRedo(std::move(RedoRecord));
		++Stats.TotalUndoOps;
		Entry.Status = EMaspStatusType::Ok;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U8(UndoneType);
		Writer.U8(0u);
		Writer.U16(static_cast<std::uint16_t>((std::min)(It->second.Undo.GetUndoDepth(),
			static_cast<std::size_t>(65535u))));
	}

	void HandleRedo(FBatchEntry& Entry, Maho::ITerrainService* TerrainNow, Maho::IGameWorld* WorldNow)
	{
		const auto It = Sessions.find(Entry.SessionId);
		if (It == Sessions.end())
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return;
		}
		FAgentUndoRecord Record;
		if (!It->second.Undo.PopRedo(Record))
		{
			Fail(Entry, EMaspStatusType::NotFound);
			return;
		}

		const bool bForce =
			!Entry.Payload.empty() && std::to_integer<std::uint8_t>(Entry.Payload[0]) != 0u;
		FAgentUndoRecord UndoRecord;
		if (!ReplayRedoRecord(Record, bForce, Entry.SessionId, TerrainNow, WorldNow, UndoRecord))
		{
			It->second.Undo.PushRedo(std::move(Record));
			++Stats.TotalConflicts;
			Fail(Entry, EMaspStatusType::Conflict);
			return;
		}

		const std::uint8_t RedoneType = static_cast<std::uint8_t>(Record.Type);
		It->second.Undo.PushUndo(std::move(UndoRecord));
		++Stats.TotalUndoOps;
		Entry.Status = EMaspStatusType::Ok;
		Entry.ReplyBody.clear();
		FMaspWriter Writer(Entry.ReplyBody);
		Writer.U8(RedoneType);
		Writer.U8(1u);
		Writer.U16(static_cast<std::uint16_t>((std::min)(It->second.Undo.GetUndoDepth(),
			static_cast<std::size_t>(65535u))));
	}

	/// @brief Reverses ONE record. On success `OutRedo` holds the record needed to redo it.
	[[nodiscard]] bool ApplyUndoRecord(const FAgentUndoRecord& Record, bool bForce,
		std::uint32_t SessionId, Maho::ITerrainService* TerrainNow, Maho::IGameWorld* WorldNow,
		FAgentUndoRecord& OutRedo)
	{
		OutRedo = FAgentUndoRecord{};
		switch (Record.Type)
		{
		case EMaspUndoOpType::TerrainBrush:
		{
			if (TerrainNow == nullptr)
			{
				return false;
			}
			// Subtracting the recorded APPLIED delta restores exactly what this session added and
			// touches nothing any other session wrote afterwards.
			std::vector<float> Negated(Record.Heights.size());
			for (std::size_t Index = 0; Index < Record.Heights.size(); ++Index)
			{
				Negated[Index] = -Record.Heights[Index];
			}
			if (!TerrainNow->ApplyHeightDeltaRect(Record.Rect, Negated))
			{
				return false;
			}
			if (!Record.SplatBefore.empty())
			{
				(void)TerrainNow->SetSplatRect(Record.Rect, Record.SplatBefore);
			}
			(void)Grid.BumpRegionRevision(Record.Rect);
			OutRedo = Record;
			return true;
		}
		case EMaspUndoOpType::TerrainSetHeight:
		{
			if (TerrainNow == nullptr)
			{
				return false;
			}
			// A revision-checked overwrite refuses to roll back over somebody else's later edit.
			if (!bForce && Record.CommittedRevision != 0u
				&& Grid.RegionRevision(Record.Rect) != Record.CommittedRevision)
			{
				return false;
			}
			if (!TerrainNow->SetHeightRect(Record.Rect, Record.Heights))
			{
				return false;
			}
			if (!Record.SplatBefore.empty())
			{
				(void)TerrainNow->SetSplatRect(Record.Rect, Record.SplatBefore);
			}
			(void)Grid.BumpRegionRevision(Record.Rect);
			OutRedo = Record; // both blocks are preserved, so redo can apply `AfterHeights`
			return true;
		}
		case EMaspUndoOpType::TerrainSplat:
		{
			if (TerrainNow == nullptr || Record.SplatBefore.empty())
			{
				return false;
			}
			if (!TerrainNow->SetSplatRect(Record.Rect, Record.SplatBefore))
			{
				return false;
			}
			(void)Grid.BumpRegionRevision(Record.Rect);
			OutRedo = Record;
			return true;
		}
		case EMaspUndoOpType::EntityCreate:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			for (const Maho::FEntity& Entity : Record.Entities)
			{
				if (WorldNow->IsAlive(Entity))
				{
					(void)WorldNow->DestroyEntity(Entity);
				}
				EntityRevisions.erase(MaspEntityKey(Entity.Index, Entity.Generation));
				Stagings.Unbind(Entity);
			}
			OutRedo = Record;
			return true;
		}
		case EMaspUndoOpType::PrefabSpawn:
		{
			// Undoing a prefab spawn is an `EntityCreate` undo: destroy what the batch created. The
			// record's `Transforms` / `Meshes` snapshots are what a redo rebuilds them from, so the
			// handle itself never has to survive the round trip.
			if (WorldNow == nullptr)
			{
				return false;
			}
			for (const Maho::FEntity& Entity : Record.Entities)
			{
				if (WorldNow->IsAlive(Entity))
				{
					(void)WorldNow->DestroyEntity(Entity);
				}
				MarkEntityDestroyed(Entity);
			}
			OutRedo = Record;
			return true;
		}
		case EMaspUndoOpType::ComponentPatchJson:
		{
			// Restore the BINARY `Before` image: that is the exact byte image the codec read before
			// the patch, so an undo of a reflected patch is lossless (no re-parsing of the JSON, no
			// dependence on the schema still matching what the client sent).
			if (WorldNow == nullptr || Record.BeforeBinary.empty())
			{
				return false;
			}
			Maho::IArchiveService* Archive = Maho::GetArchiveService();
			const void*            TypeId  = ResolveStandardComponentTypeId(Record.ComponentName);
			Maho::IECSRegistry*    Registry = WorldNow->GetRegistry();
			if (Archive == nullptr || TypeId == nullptr || Registry == nullptr)
			{
				return false;
			}
			if (!WorldNow->IsAlive(Record.PatchEntity))
			{
				return false;
			}
			void* Component = Registry->GetComponentRaw(Record.PatchEntity, TypeId, true);
			if (Component == nullptr)
			{
				return false;
			}
			if (!Archive->DeserializeRaw(Component, TypeId, Maho::EArchiveFormatType::Binary,
					std::span<const std::byte>(Record.BeforeBinary.data(), Record.BeforeBinary.size()))
					 .bSucceeded)
			{
				return false;
			}
			(void)CommitEntityRevision(WorldNow, Record.PatchEntity.Index, Record.PatchEntity.Generation);
			MarkEntityTouched(SessionId, Record.PatchEntity);
			OutRedo = Record; // both images travel with the record, so a redo applies `AfterBinary`
			return true;
		}
		case EMaspUndoOpType::MaterialAssign:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			if (!WorldNow->IsAlive(Record.MaterialEntity))
			{
				return false;
			}
			Maho::FMeshRenderComponent* Mesh =
				WorldNow->GetComponent<Maho::FMeshRenderComponent>(Record.MaterialEntity);
			if (Mesh == nullptr || Record.MaterialSlotIndex >= Maho::FMeshRenderComponent::KMaxMaterialSlots)
			{
				return false;
			}
			Mesh->MaterialSlotGuids[Record.MaterialSlotIndex] = Record.MaterialBeforeGuid;
			Mesh->MaterialSlotCount                           = Record.MaterialBeforeCount;
			(void)CommitEntityRevision(WorldNow, Record.MaterialEntity.Index, Record.MaterialEntity.Generation);
			MarkEntityTouched(SessionId, Record.MaterialEntity);
			OutRedo = Record; // `MaterialAfter*` is what a redo re-applies
			return true;
		}
		case EMaspUndoOpType::EntityDestroy:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			std::vector<Maho::FEntity> Recreated;
			Recreated.reserve(Record.Transforms.size());
			for (std::size_t Index = 0; Index < Record.Transforms.size(); ++Index)
			{
				const Maho::FEntity Entity = WorldNow->CreateEntity<Maho::FTransformComponent,
					Maho::FMeshRenderComponent>(Record.Transforms[Index], Record.Meshes[Index]);
				if (Entity.IsValid())
				{
					Recreated.push_back(Entity);
					EntityRevisions[MaspEntityKey(Entity.Index, Entity.Generation)] = 1u;
				}
			}
			OutRedo          = Record;
			OutRedo.Entities = Recreated;
			return true;
		}
		case EMaspUndoOpType::EntityPatch:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			FAgentUndoRecord Undo;
			Undo.Type = EMaspUndoOpType::EntityPatch;
			for (std::size_t Index = 0; Index < Record.Entities.size(); ++Index)
			{
				Maho::FTransformComponent* Transform =
					WorldNow->GetComponent<Maho::FTransformComponent>(Record.Entities[Index]);
				Maho::FMeshRenderComponent* Mesh =
					WorldNow->GetComponent<Maho::FMeshRenderComponent>(Record.Entities[Index]);
				if (Transform == nullptr || Mesh == nullptr || Index >= Record.Transforms.size())
				{
					continue;
				}
				Undo.Entities.push_back(Record.Entities[Index]);
				Undo.Transforms.push_back(*Transform);
				Undo.Meshes.push_back(*Mesh);
				*Transform = Record.Transforms[Index];
				*Mesh      = Record.Meshes[Index];
				Undo.AfterTransforms.push_back(*Transform);
				Undo.AfterMeshes.push_back(*Mesh);
			}
			OutRedo = Record;
			OutRedo.Transforms      = Undo.Transforms;
			OutRedo.Meshes          = Undo.Meshes;
			OutRedo.AfterTransforms = Undo.AfterTransforms;
			OutRedo.AfterMeshes     = Undo.AfterMeshes;
			return true;
		}
		default:
			return false;
		}
	}

	/// @brief Re-applies ONE undone record. On success `OutUndo` holds the record to undo it again.
	[[nodiscard]] bool ReplayRedoRecord(const FAgentUndoRecord& Record, bool bForce,
		std::uint32_t SessionId, Maho::ITerrainService* TerrainNow, Maho::IGameWorld* WorldNow,
		FAgentUndoRecord& OutUndo)
	{
		(void)bForce;
		OutUndo = FAgentUndoRecord{};
		switch (Record.Type)
		{
		case EMaspUndoOpType::TerrainBrush:
		{
			if (TerrainNow == nullptr)
			{
				return false;
			}
			if (!TerrainNow->ApplyHeightDeltaRect(Record.Rect, Record.Heights))
			{
				return false;
			}
			if (!Record.SplatAfter.empty())
			{
				(void)TerrainNow->SetSplatRect(Record.Rect, Record.SplatAfter);
			}
			(void)Grid.BumpRegionRevision(Record.Rect);
			OutUndo = Record;
			return true;
		}
		case EMaspUndoOpType::TerrainSetHeight:
		{
			if (TerrainNow == nullptr || Record.AfterHeights.empty())
			{
				return false;
			}
			if (!TerrainNow->SetHeightRect(Record.Rect, Record.AfterHeights))
			{
				return false;
			}
			(void)Grid.BumpRegionRevision(Record.Rect);
			OutUndo = Record;
			return true;
		}
		case EMaspUndoOpType::EntityCreate:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			std::vector<Maho::FEntity> Recreated;
			Recreated.reserve(Record.Transforms.size());
			for (std::size_t Index = 0; Index < Record.Transforms.size(); ++Index)
			{
				const Maho::FEntity Entity = WorldNow->CreateEntity<Maho::FTransformComponent,
					Maho::FMeshRenderComponent>(Record.Transforms[Index], Record.Meshes[Index]);
				if (Entity.IsValid())
				{
					Recreated.push_back(Entity);
					EntityRevisions[MaspEntityKey(Entity.Index, Entity.Generation)] = 1u;
					MarkEntityTouched(SessionId, Entity);
				}
			}
			OutUndo          = Record;
			OutUndo.Entities = std::move(Recreated);
			return true;
		}
		case EMaspUndoOpType::PrefabSpawn:
		{
			// A redo of a prefab batch REBUILDS the instances from the component snapshots the record
			// captured at spawn time. Re-running `SpawnPrefabByGuid` here would produce different
			// entity ids (and would silently depend on the asset still being resident), so the snapshot
			// is the honest replay -- exactly like the redo half of `EntityDestroy`.
			if (WorldNow == nullptr)
			{
				return false;
			}
			std::vector<Maho::FEntity> Recreated;
			Recreated.reserve(Record.Transforms.size());
			for (std::size_t Index = 0; Index < Record.Transforms.size(); ++Index)
			{
				const Maho::FEntity Entity = WorldNow->CreateEntity<Maho::FTransformComponent,
					Maho::FMeshRenderComponent>(Record.Transforms[Index], Record.Meshes[Index]);
				if (Entity.IsValid())
				{
					Recreated.push_back(Entity);
					EntityRevisions[MaspEntityKey(Entity.Index, Entity.Generation)] = 1u;
					MarkEntityTouched(SessionId, Entity);
				}
			}
			OutUndo          = Record;
			OutUndo.Entities = std::move(Recreated);
			return true;
		}
		case EMaspUndoOpType::ComponentPatchJson:
		{
			if (WorldNow == nullptr || Record.AfterBinary.empty())
			{
				return false;
			}
			Maho::IArchiveService* Archive = Maho::GetArchiveService();
			const void*            TypeId  = ResolveStandardComponentTypeId(Record.ComponentName);
			Maho::IECSRegistry*    Registry = WorldNow->GetRegistry();
			if (Archive == nullptr || TypeId == nullptr || Registry == nullptr)
			{
				return false;
			}
			if (!WorldNow->IsAlive(Record.PatchEntity))
			{
				return false;
			}
			void* Component = Registry->GetComponentRaw(Record.PatchEntity, TypeId, true);
			if (Component == nullptr)
			{
				return false;
			}
			if (!Archive->DeserializeRaw(Component, TypeId, Maho::EArchiveFormatType::Binary,
					std::span<const std::byte>(Record.AfterBinary.data(), Record.AfterBinary.size()))
					 .bSucceeded)
			{
				return false;
			}
			(void)CommitEntityRevision(WorldNow, Record.PatchEntity.Index, Record.PatchEntity.Generation);
			MarkEntityTouched(SessionId, Record.PatchEntity);
			OutUndo = Record;
			return true;
		}
		case EMaspUndoOpType::MaterialAssign:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			if (!WorldNow->IsAlive(Record.MaterialEntity))
			{
				return false;
			}
			Maho::FMeshRenderComponent* Mesh =
				WorldNow->GetComponent<Maho::FMeshRenderComponent>(Record.MaterialEntity);
			if (Mesh == nullptr || Record.MaterialSlotIndex >= Maho::FMeshRenderComponent::KMaxMaterialSlots)
			{
				return false;
			}
			Mesh->MaterialSlotGuids[Record.MaterialSlotIndex] = Record.MaterialAfterGuid;
			Mesh->MaterialSlotCount                           = Record.MaterialAfterCount;
			(void)CommitEntityRevision(WorldNow, Record.MaterialEntity.Index, Record.MaterialEntity.Generation);
			MarkEntityTouched(SessionId, Record.MaterialEntity);
			OutUndo = Record;
			return true;
		}
		case EMaspUndoOpType::EntityDestroy:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			for (const Maho::FEntity& Entity : Record.Entities)
			{
				if (WorldNow->IsAlive(Entity))
				{
					(void)WorldNow->DestroyEntity(Entity);
				}
				EntityRevisions.erase(MaspEntityKey(Entity.Index, Entity.Generation));
			}
			OutUndo = Record;
			return true;
		}
		case EMaspUndoOpType::EntityPatch:
		{
			if (WorldNow == nullptr)
			{
				return false;
			}
			FAgentUndoRecord Undo;
			Undo.Type = EMaspUndoOpType::EntityPatch;
			for (std::size_t Index = 0; Index < Record.Entities.size(); ++Index)
			{
				Maho::FTransformComponent* Transform =
					WorldNow->GetComponent<Maho::FTransformComponent>(Record.Entities[Index]);
				Maho::FMeshRenderComponent* Mesh =
					WorldNow->GetComponent<Maho::FMeshRenderComponent>(Record.Entities[Index]);
				if (Transform == nullptr || Mesh == nullptr || Index >= Record.AfterTransforms.size())
				{
					continue;
				}
				Undo.Entities.push_back(Record.Entities[Index]);
				Undo.Transforms.push_back(*Transform);
				Undo.Meshes.push_back(*Mesh);
				*Transform = Record.AfterTransforms[Index];
				*Mesh      = Record.AfterMeshes[Index];
				Undo.AfterTransforms.push_back(*Transform);
				Undo.AfterMeshes.push_back(*Mesh);
			}
			OutUndo = Record;
			OutUndo.Transforms      = Undo.Transforms;
			OutUndo.Meshes          = Undo.Meshes;
			OutUndo.AfterTransforms = Undo.AfterTransforms;
			OutUndo.AfterMeshes     = Undo.AfterMeshes;
			return true;
		}
		default:
			return false;
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Reply helpers
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	void Fail(FBatchEntry& Entry, EMaspStatusType Status)
	{
		Entry.Status         = Status;
		Entry.bHasFinalReply = true;
		if (Status == EMaspStatusType::Conflict)
		{
			++Stats.TotalConflicts;
		}
	}

	/// @brief Serializes one `GenericResponse` and hands it to the connection's send queue.
	///
	/// It deliberately does NOT touch `Stats` (or any other scheduler member): `SendAsyncReply` calls it
	/// from an arbitrary thread, and the counters belong exclusively to the frame thread.
	void SendStatusReply(std::uint32_t SessionId, std::uint64_t RequestId, EMaspStatusType Status,
		EMaspMessageType OpType, std::uint64_t Revision, std::span<const std::byte> Body)
	{
		FMaspGenericResponse Response;
		Response.Status          = Status;
		Response.OpType          = OpType;
		Response.WorldEpoch      = WorldEpoch.load(std::memory_order_relaxed);
		Response.CellOrEntityRev = Revision;
		Response.Body.assign(Body.begin(), Body.end());

		std::vector<std::byte> Payload;
		MaspEncodeGenericResponse(Response, Payload);
		SendRawFrame(SessionId, RequestId, EMaspMessageType::GenericResponse, Payload);
	}

	/// @brief Appends one encoded frame to a session's outbox (header field by field, never a `memcpy`
	///        of the struct).
	static void AppendFrame(std::vector<std::byte>& Out, std::uint64_t RequestId,
		std::uint64_t SessionId, std::span<const std::byte> Payload)
	{
		FMaspFrameHeader Header;
		Header.MessageType  = EMaspMessageType::GenericResponse;
		Header.PayloadBytes = static_cast<std::uint32_t>(Payload.size());
		Header.RequestId    = RequestId;
		Header.SessionId    = SessionId;

		const std::size_t Offset = Out.size();
		Out.resize(Offset + KMaspHeaderBytes + Payload.size());
		MaspEncodeHeader(Header, Out.data() + Offset);
		if (!Payload.empty())
		{
			std::memcpy(Out.data() + Offset + KMaspHeaderBytes, Payload.data(), Payload.size());
		}
	}

	/// @brief Sends this frame's replies, COALESCED per session into ONE `WSASend`.
	///
	/// Why it matters: a per-response `SendFrame` hands the IOCP one `WSASend` per reply, and a frame
	/// with 2,000 replies then issues 2,000 syscalls. Grouping by session turns that into at most
	/// `ActiveSessions` syscalls (100 in the acceptance matrix) with byte-identical output.
	void FlushResponses()
	{
#if defined(_WIN32)
		Outboxes.clear();
		OutboxIndex.clear();
		std::vector<std::byte> Payload;

		for (FBatchEntry& Entry : Batch)
		{
			if (Entry.bAnswered)
			{
				continue;
			}
			Payload.clear();
			Payload.reserve(24u + Entry.ReplyBody.size());
			FMaspWriter Writer(Payload);
			Writer.U16(static_cast<std::uint16_t>(Entry.Status));
			Writer.U16(static_cast<std::uint16_t>(Entry.MessageType));
			Writer.U64(WorldEpoch.load(std::memory_order_relaxed));
			Writer.U64(Entry.ReplyRevision);
			Writer.U32(static_cast<std::uint32_t>(Entry.ReplyBody.size()));
			if (!Entry.ReplyBody.empty())
			{
				Writer.Raw(Entry.ReplyBody.data(), Entry.ReplyBody.size());
			}

			const auto Found = OutboxIndex.find(Entry.SessionId);
			std::size_t Index = 0;
			if (Found != OutboxIndex.end())
			{
				Index = Found->second;
			}
			else
			{
				Index = Outboxes.size();
				Outboxes.emplace_back();
				Outboxes.back().first = Entry.SessionId;
				OutboxIndex.emplace(Entry.SessionId, Index);
			}
			AppendFrame(Outboxes[Index].second, Entry.RequestId, Entry.SessionId, Payload);
			++Stats.TotalRequestsCompleted;
		}

		for (const auto& Outbox : Outboxes)
		{
			if (!Outbox.second.empty())
			{
				(void)Server.SendFrame(Outbox.first, Outbox.second);
			}
		}
		Outboxes.clear();
		OutboxIndex.clear();
#endif
	}

	void SendRawFrame(std::uint32_t SessionId, std::uint64_t RequestId, EMaspMessageType OpType,
		std::span<const std::byte> Payload)
	{
#if defined(_WIN32)
		const std::vector<std::byte> Frame = MaspEncodeFrame(OpType, RequestId, SessionId, Payload);
		(void)Server.SendFrame(SessionId, Frame);
#else
		(void)SessionId;
		(void)RequestId;
		(void)OpType;
		(void)Payload;
#endif
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Members
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	static constexpr std::size_t KNoEntry = static_cast<std::size_t>(~static_cast<std::size_t>(0));

	FAgentBusConfig ConfigValue;
	FSpatialGrid    Grid;
	FAgentBusStats  Stats;

	std::unordered_map<std::uint32_t, FSessionSlot>  Sessions;
	std::vector<std::uint32_t>                       SessionOrder;
	std::vector<FLeaseEntry>                         Leases;
	std::unordered_map<std::uint64_t, std::uint64_t> EntityRevisions;

	/// @brief M-F1: the staging scopes (id / owner / status / preview flag / bound entities).
	FStagingTable Stagings;

	/// @brief Phase-C only: the world this frame commits into (see `RunPhaseC`).
	Maho::IGameWorld* WorldCache = nullptr;

	/// @brief Reusable scratch buffers (one allocation per process instead of one per request).
	std::vector<Maho::FEntity> LiveEntities;
	std::vector<Maho::FEntity> BoundEntities;
	std::vector<std::uint64_t> DeadDirtyKeys;

	std::vector<FMaspInboundFrame> InboundFrames;
	std::vector<std::uint32_t>     ClosedSessions;

	std::vector<FBatchEntry>     Batch;
	std::vector<std::size_t>     ReadIndices;
	std::vector<std::size_t>     WriteIndices;
	std::vector<FWriteComponent> Components;
	std::vector<std::size_t>     FirstToucher;
	/// @brief Cells already written by THIS frame's admitted batch (the intra-frame OCC read-your-writes).
	std::vector<std::uint8_t>    PendingCellBumps;

	/// @brief Monotonic world epoch. ATOMIC because SendAsyncReply reads it off the frame thread.
	std::atomic<std::uint64_t> WorldEpoch{ 0 };
	float         HeightScale = 300.0f;

	/// @brief M-F3: the one performance window this bus may have open (`PumpPerfCapture` answers it).
	FPerfCapturePending PerfPending;

	/// @brief Phase-A diagnostics: how much CPU the blue-noise scatters / the samples really consumed.
	std::atomic<std::uint64_t> PhaseAScatterNs{ 0 };
	std::atomic<std::uint32_t> PhaseAScatterCount{ 0 };
	std::atomic<std::uint64_t> PhaseASampleNs{ 0 };
	std::atomic<std::uint32_t> PhaseASampleCount{ 0 };
	std::atomic<std::uint64_t> PhaseAScatterAttempts{ 0 };
	std::atomic<std::uint64_t> PhaseAScatterAccepted{ 0 };
	std::atomic<std::uint64_t> PhaseAScatterCallNs{ 0 };

	/// @brief Per-frame reply outboxes: one coalesced write per session instead of one per reply.
	std::vector<std::pair<std::uint32_t, std::vector<std::byte>>> Outboxes;
	std::unordered_map<std::uint32_t, std::size_t>                OutboxIndex;

	// ── M-F2: the capture sequences ─────────────────────────────────────────────────────────────
	//
	// `SequenceMutex` is a LEAF lock: no code path that holds it may call the capture pool or the socket.
	// That is what makes `SendAsyncReply` (which the pool may call while holding its OWN state mutex) safe
	// against `PumpSequences` (which calls the pool): the two locks are never taken in both orders.
	mutable std::mutex                                    SequenceMutex;
	std::unordered_map<std::uint64_t, FSequenceCollector> Sequences;
	std::uint64_t                                         NextSequenceId = 1;
	/// @brief Frame-thread scratch buffers (one allocation per process, never one per request).
	std::vector<FSequenceCollector> SequenceExpired;
	std::vector<FSequenceDispatch>  SequenceDispatches;

#if defined(_WIN32)
	FIocpServer Server;
#endif
};

/// @brief Module dependencies: every service a request resolves must be live on the first frame.
///
/// They are START ORDER only -- each one is still reached through `Maho::GetService<T>()` at CALL time
/// and no `.lib` is linked, so a process that deliberately omits one still gets a clean `Unsupported`
/// reply instead of a load-time failure.
const char* const KAgentBusDependencies[] = { "Log", "ECS", "GameWorld", "Terrain", "PCGScatter",
	nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FAgentBusModule, "MahoAgentBus", KAgentBusDependencies)