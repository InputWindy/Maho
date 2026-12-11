/// @file
/// @brief The in-engine MCP (Model Context Protocol, JSON-RPC 2.0) server contract of
///        `MahoMCP.dll` (`TYPE Editor`): three transport forms over ONE frame-safe request pump.
///
/// Layering rules this header encodes (the same purity bar `IAssimpImporter.h` holds):
///   - **Zero `<Windows.h>`, zero `<winsock2.h>`, zero third-party header.** The socket / stdin
///     machinery is private to `Private/McpTransport.h`; this header is one enum, one frame-control
///     value, one pure interface and one anonymous accessor. `ws2_32` is linked PRIVATE, so
///     `MahoMCP.dll`'s PE import table is `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
///   - **No `Delegate`, no `Kind`.** A notification is not broadcast: every request is enqueued by a
///     transport thread and executed by `PumpRequests` at the host's FRAME SAFETY POINT, so an MCP
///     call never mutates ECS state concurrently with the frame graph (zero data race by design).
///   - **Three transports, one protocol.** `StartStdio()` (newline-delimited JSON-RPC on stdin/stdout,
///     for DSH / Claude / Cursor mounting the engine as a child process), `StartTcp()` (newline
///     JSON-RPC on `127.0.0.1`, `Port == 0` auto-allocating a free port for automation) and
///     `ProcessJsonRpc()` (same-process direct call, zero socket overhead).
///   - **Every WRITE goes through `ITransactionService`.** The scene tools capture reflected
///     before/after images, so an agent's edit is one multi-step Undo/Redo away from being rolled back.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace Maho
{

/// @brief Which transport the service currently serves (`None` == stopped).
enum class EMCPTransportType : std::uint8_t
{
	None  = 0, ///< stopped: the pump has an empty queue and writes nothing
	Stdio = 1, ///< newline-delimited JSON-RPC 2.0 on the process `stdin` / `stdout`
	Tcp   = 2, ///< newline-delimited JSON-RPC 2.0 on a `127.0.0.1` listener
};

/// @brief Per-frame control the HOST publishes into (and reads out of) one pump call.
///
/// It is the only channel between the MCP surface and the frame loop, and every field is a plain
/// value (the struct stays a trivially copyable aggregate: one function POINTER plus one opaque
/// `void*`, never a `std::function`, so no allocation and no ownership question crosses the DLL
/// boundary). `sim.step_frames` writes the first two, `engine.shutdown` / a `stdio` EOF write
/// `bExitRequested`, the host writes `LastRenderedSlot` every frame so `inspect.capture_frame` reads
/// back the frame that was ACTUALLY presented, and the host may install `RenderOneFrameFn` so a tool can
/// ask for ONE extra frame to be rendered right now (the machinery behind "capture from any camera
/// position" -- the tool re-poses the primary camera, calls this, captures, and restores the pose).
struct FMCPFrameControl
{
	/// @brief Renders exactly ONE frame on the frame thread and publishes the slot it landed in.
	///
	/// The host installs this (a plain function pointer, so the struct stays a value); the callback
	/// advances the clock/task system, builds the world + render frame, waits the submit task and stores
	/// the new ring slot in `FMCPFrameControl::LastRenderedSlot`. It must be safe to call from
	/// `PumpRequests` -- i.e. from the frame thread, at the frame safety point.
	using FRenderOneFrameFn = bool (*)(void* UserData);

	std::uint32_t PendingStepFrames = 0;    ///< `sim.step_frames` request step frames
	double        FixedStepDt       = 0.0;  ///< >0 overrides this frame's dt
	bool          bExitRequested    = false;///< `engine.shutdown` request (or a `stdio` peer closing stdin)
	std::size_t   LastRenderedSlot  = 0;    ///< the host updates this each frame, for `inspect.capture_frame` to read back the current frame

	/// @brief Optional "render one frame NOW" hook (`nullptr` == the host cannot re-render on demand).
	FRenderOneFrameFn RenderOneFrameFn     = nullptr;
	void*             RenderOneFrameUserData = nullptr;

	/// @brief The host's current frame number (APPENDED, so every existing field keeps its offset).
	///
	/// The performance tools need it to name the frame they are looking at: `perf.capture_window`
	/// correlates the CPU trace with the GPU pass timings, and `perf.get_report` reports the frame a
	/// hotspot belongs to. A host that never writes it leaves `0`, which the tools report honestly.
	std::uint64_t CurrentFrameIndex = 0;
};

static_assert(std::is_trivially_copyable_v<FMCPFrameControl>,
	"FMCPFrameControl crosses the DLL boundary by value and is memcpy'd by every host; a member with a "
	"non-trivial copy (std::function, std::string, std::vector, ...) must never be added here");

/// @brief The MCP server service implemented by the anonymous `MahoMCP.dll` plugin.
class IMCPService
{
public:
	virtual ~IMCPService() = default;

	/// @brief Starts the stdio newline JSON-RPC 2.0 listener thread (for DSH / Claude / Cursor to mount as a direct child process).
	/// @note `stdout` carries protocol frames ONLY. The log level is raised to `Error` here, and the host is
	///       expected to do its own part as well: export `MAHO_LOG_STDERR=1` BEFORE the plugin batch is
	///       installed (so `Log.dll` never writes its very first line to `stdout`) and call
	///       `ILog::SetConsoleStream(ELogConsoleStreamType::Stderr)` afterwards.
	/// @note The peer closing `stdin` (the parent exited) is turned into `FMCPFrameControl::bExitRequested`
	///       by the next `PumpRequests`, so a headless host never lingers as an orphan child process.
	virtual bool StartStdio() = 0;

	/// @brief Starts the local loopback (127.0.0.1) TCP JSON-RPC 2.0 server; Port == 0 auto-allocates a free port.
	/// @param Port Requested port, or `0` to let the OS pick one (`GetBoundTcpPort()` reports it).
	/// @return `false` when Winsock cannot start, the bind/listen fails, or a transport is already running.
	virtual bool StartTcp(std::uint16_t Port = 19800) = 0;

	/// @brief Immediately stops every active transport thread and cancels pending requests (idempotent, returns in < 100ms).
	virtual void StopServer() = 0;

	[[nodiscard]] virtual bool              IsRunning() const noexcept = 0;
	[[nodiscard]] virtual EMCPTransportType GetTransportType() const noexcept = 0;
	[[nodiscard]] virtual std::uint16_t     GetBoundTcpPort() const noexcept = 0;

	/// @brief Drains and executes every MCP request the transport threads posted, at the main loop's frame safety point (after `FTaskSystem::Wait`).
	/// @return The number of requests processed this frame.
	virtual std::size_t PumpRequests(FMCPFrameControl& InOutFrameControl) = 0;

	/// @brief Synchronously processes one JSON-RPC 2.0 request in-process (for automated unit tests or embedded calls; zero socket overhead).
	///        If the input is a notification (no id), returns an empty string.
	[[nodiscard]] virtual std::string ProcessJsonRpc(std::string_view RequestJson,
		FMCPFrameControl& InOutFrameControl) = 0;

	[[nodiscard]] virtual std::uint64_t GetProcessedRequestCount() const noexcept = 0;
};

/// @brief Anonymous lookup of the MCP service (`nullptr` when `MahoMCP` is not installed, i.e. always in a `Runtime` build).
[[nodiscard]] inline IMCPService* GetMCPService() noexcept
{
	return GetService<IMCPService>();
}

} // namespace Maho