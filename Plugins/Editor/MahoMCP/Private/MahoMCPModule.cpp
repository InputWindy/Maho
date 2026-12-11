/// @file
/// @brief `MahoMCP.dll` (`TYPE Editor`) -- the in-engine Model Context Protocol server.
///
/// The plugin is three pieces, each with exactly one job:
///   1. **`McpTransport.h`**: the WIRE -- stdin / stdout and a `127.0.0.1` Winsock listener, both
///      newline-delimited JSON-RPC 2.0, both stopping in well under 100 ms.
///   2. **`McpTools.h`**: the TOOLS -- 38 atomic operations in 8 groups (`scene.*`, `asset.*`,
///      `script.*` / `sim.*`, `inspect.*`, `perf.*`, `history.*`, `material.*`, `engine.*`) plus 8
///      read-only `maho://` resources.
///   3. **this file**: the PROTOCOL -- the JSON-RPC 2.0 envelope (`initialize`,
///      `notifications/initialized`, `ping`, `tools/list`, `tools/call`, `resources/list`,
///      `resources/read`), the standard error codes, and the FRAME SAFETY POINT.
///
/// The frame safety point is the architectural heart of the design: transport threads only ever push a
/// finished line onto `FRequestQueue`; `PumpRequests()` is called by the host once per frame after it
/// waited its task system, and THAT is where every tool body runs. An MCP call therefore mutates the
/// ECS / plays a transaction / reads a frame from exactly the thread that owns the frame, which is why
/// the plugin needs no lock around any engine object and gets ZERO validation errors for free.
///
/// Purity (verified with `dumpbin /DEPENDENTS MahoMCP.dll`): `MahoCore.dll + WS2_32.dll + CRT +
/// KERNEL32.dll`. Every other `.Interfaces` target in `CMakeLists.txt` is header-only (include paths,
/// never a plugin `.lib`), and the only OS library is the private `ws2_32`.
#include <MahoMCP/IMCP.h>

#include "McpTools.h"
#include "McpTransport.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Transaction/ITransaction.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using Maho::MCPDetail::FJsonValue;
using Maho::MCPDetail::FMcpToolset;
using Maho::MCPDetail::FPendingRequest;
using Maho::MCPDetail::FRequestQueue;
using Maho::MCPDetail::IMcpTransport;
using Maho::MCPDetail::ParseJson;

/// @brief The protocol revision this server implements (the MCP spec's first stable revision).
constexpr const char* KProtocolVersion = "2024-11-05";
constexpr const char* KServerName      = "Maho-MCP";
constexpr const char* KServerVersion   = "1.0.0";

/// @brief A JSON-RPC 2.0 `error` object (`id` echoed verbatim, `null` when the frame had none).
[[nodiscard]] FJsonValue MakeErrorObject(int Code, std::string_view Message)
{
	FJsonValue Error = FJsonValue::Object();
	Error.Set("code", FJsonValue::Integer(Code));
	Error.Set("message", FJsonValue::String(Message));
	return Error;
}

/// @brief Serializes one JSON-RPC error response.
[[nodiscard]] std::string SerializeError(const FJsonValue& Id, int Code, std::string_view Message)
{
	FJsonValue Response = FJsonValue::Object();
	Response.Set("jsonrpc", FJsonValue::String("2.0"));
	Response.Set("id", Id);
	Response.Set("error", MakeErrorObject(Code, Message));
	return Response.Serialize(0);
}

/// @brief The MCP server: one `IModule` plus one `IMCPService`, the same object.
///
/// Threading contract (documented rather than fought with locks): every entry point that MUTATES the
/// transport (`StartStdio` / `StartTcp` / `StopServer`) is called from the frame thread -- the same
/// thread that calls `PumpRequests` -- exactly like the rest of an engine's frame-owned state. The
/// only cross-thread channel is `FRequestQueue`, which is a mutex around a deque and nothing else.
class FMCPModule final : public Maho::IModule, public Maho::IMCPService
{
public:
	// ── `IModule` ─────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IMCPService>(static_cast<Maho::IMCPService*>(this)))
		{
			return false;
		}
		if (Maho::ILog* Log = Maho::GetLog())
		{
			Log->Info("MCP", "MahoMCP server ready: {} tools, {} resources, protocol {}",
				Maho::MCPDetail::FMcpToolset::GetTools().size(),
				Maho::MCPDetail::FMcpToolset::GetResources().size(), KProtocolVersion);
		}
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		// MODULE BOUNDARY (the hard rule this plugin must obey): the closures this server recorded in
		// `ITransactionService` are CODE THAT LIVES IN THIS DLL. `MahoMCP` is installed last and is
		// therefore uninstalled FIRST -- if those closures were still sitting on the undo stack when
		// `Transaction.dll` was torn down later, its destructor would call a deleting destructor in an
		// UNLOADED image (a silent `0xC0000005`, exactly the hazard `AGENTS.md` describes). Dropping the
		// history here destroys them while this module is still mapped; the recorded edits are already
		// applied to the world, which is what the host owns and what a shutdown means.
		if (Maho::ITransactionService* Transaction = Maho::GetTransactionService())
		{
			Transaction->ClearHistory();
		}
		StopServer();
		(void)Context.Services.Unregister<Maho::IMCPService>();
	}

	// ── `IMCPService`: transports ─────────────────────────────────────────────────────────

	[[nodiscard]] bool StartStdio() override
	{
		// A stdio server owns `stdout` for the protocol: an informational log line written there would
		// corrupt the stream, so the level is raised for the lifetime of this transport.
		if (Maho::ILog* Log = Maho::GetLog())
		{
			Log->SetLevel(Maho::ELogLevel::Error);
		}

		std::string FailureReason;
		{
			std::lock_guard Lock(TransportMutex);
			StopTransportLocked();
			Inbound.Clear();
			auto Stdio = std::make_unique<Maho::MCPDetail::FStdioTransport>(Inbound);
			if (Stdio->Start())
			{
				Transport = std::move(Stdio);
			}
			else
			{
				FailureReason = std::string(Stdio->GetLastError());
			}
		}

		if (!FailureReason.empty())
		{
			if (Maho::ILog* Log = Maho::GetLog())
			{
				Log->Error("MCP", "StartStdio failed: {}", FailureReason);
			}
			return false;
		}
		if (Maho::ILog* Log = Maho::GetLog())
		{
			Log->Info("MCP", "stdio transport listening (newline JSON-RPC 2.0)");
		}
		return true;
	}

	[[nodiscard]] bool StartTcp(std::uint16_t Port) override
	{
		std::string   FailureReason;
		std::uint16_t BoundPort = 0;
		{
			std::lock_guard Lock(TransportMutex);
			StopTransportLocked();
			Inbound.Clear();

			auto Tcp = std::make_unique<Maho::MCPDetail::FTcpTransport>(Inbound);
			if (Tcp->Start(Port))
			{
				BoundPort = Tcp->GetBoundPort();
				Transport = std::move(Tcp);
			}
			else
			{
				FailureReason = std::string(Tcp->GetLastError());
			}
		}

		if (!FailureReason.empty())
		{
			if (Maho::ILog* Log = Maho::GetLog())
			{
				Log->Error("MCP", "StartTcp({}) failed: {}", Port, FailureReason);
			}
			return false;
		}
		if (Maho::ILog* Log = Maho::GetLog())
		{
			Log->Info("MCP", "TCP transport listening on 127.0.0.1:{}", BoundPort);
		}
		return true;
	}

	void StopServer() override
	{
		std::unique_ptr<IMcpTransport> Detached;
		{
			std::lock_guard Lock(TransportMutex);
			Detached = std::move(Transport);
			Inbound.Clear(); // pending requests are cancelled with the transport
		}
		if (Detached)
		{
			Detached->Stop();
			if (Maho::ILog* Log = Maho::GetLog())
			{
				Log->Info("MCP", "MCP transport stopped");
			}
		}
	}

	[[nodiscard]] bool IsRunning() const noexcept override
	{
		std::lock_guard Lock(TransportMutex);
		return Transport != nullptr && Transport->IsRunning();
	}

	[[nodiscard]] Maho::EMCPTransportType GetTransportType() const noexcept override
	{
		std::lock_guard Lock(TransportMutex);
		return Transport != nullptr ? Transport->GetTransportType() : Maho::EMCPTransportType::None;
	}

	[[nodiscard]] std::uint16_t GetBoundTcpPort() const noexcept override
	{
		std::lock_guard Lock(TransportMutex);
		return (Transport != nullptr && Transport->GetTransportType() == Maho::EMCPTransportType::Tcp)
			? Transport->GetBoundPort()
			: 0;
	}

	// ── `IMCPService`: the frame safety point + the direct call ───────────────────────────

	std::size_t PumpRequests(Maho::FMCPFrameControl& InOutFrameControl) override
	{
		IMcpTransport* Active = nullptr;
		{
			std::lock_guard Lock(TransportMutex);
			Active = Transport.get();
		}

		// A `stdio` server is a CHILD process: when the parent closes the pipe (or exits), `stdin` reaches
		// EOF and the reader thread retires. The pump is the only place that can talk to the frame loop, so
		// the EOF is turned into an exit request HERE -- otherwise a headless host would linger forever as
		// an orphan with a dead protocol channel. A TCP peer hanging up is ordinary traffic and exits nothing.
		if (Active != nullptr && Active->GetTransportType() == Maho::EMCPTransportType::Stdio
			&& Active->IsPeerClosed())
		{
			InOutFrameControl.bExitRequested = true;
		}

		// The performance window samples ONCE PER FRAME, here, at the frame safety point -- before the
		// request batch is drained, so a `perf.get_report` sent this frame already sees this frame in the
		// window. It is a bounded, non-blocking read of the observables (no GPU wait, no world mutation).
		Maho::MCPDetail::McpPerfCollector().SampleFrame(Maho::GetTaskTrace().GetCurrentFrame());

		std::vector<FPendingRequest> Batch;
		Inbound.Drain(Batch);
		if (Batch.empty())
		{
			return 0;
		}

		for (const FPendingRequest& Request : Batch)
		{
			const std::string Response = HandleJsonRpc(Request.Json, InOutFrameControl);
			if (!Response.empty() && Active != nullptr)
			{
				Active->SendResponse(Request.ConnectionId, Response);
			}
		}
		return Batch.size();
	}

	[[nodiscard]] std::string ProcessJsonRpc(std::string_view RequestJson,
		Maho::FMCPFrameControl& InOutFrameControl) override
	{
		return HandleJsonRpc(RequestJson, InOutFrameControl);
	}

	[[nodiscard]] std::uint64_t GetProcessedRequestCount() const noexcept override
	{
		return ProcessedCount.load();
	}

private:
	/// @brief Stops and destroys the current transport (the caller already holds `TransportMutex`).
	void StopTransportLocked()
	{
		std::unique_ptr<IMcpTransport> Previous = std::move(Transport);
		if (Previous)
		{
			// The lock is held: stopping here is safe because the transport never calls back into the
			// module (it only pushes frames and writes strings).
			Previous->Stop();
		}
	}

	/// @brief The whole JSON-RPC 2.0 surface: parse, dispatch, serialize.
	/// @return The response text, or an EMPTY string for a notification (which must not be answered).
	[[nodiscard]] std::string HandleJsonRpc(std::string_view RequestJson,
		Maho::FMCPFrameControl& InOutFrameControl)
	{
		ProcessedCount.fetch_add(1);

		FJsonValue  Request;
		std::string ParseError;
		if (!ParseJson(RequestJson, Request, ParseError))
		{
			return SerializeError(FJsonValue::Null(), -32700, "Parse error: " + ParseError);
		}
		if (!Request.IsObject())
		{
			return SerializeError(FJsonValue::Null(), -32600,
				"Invalid Request: the frame must be a JSON object");
		}

		const FJsonValue* IdValue      = Request.Find("id");
		const bool        bNotification = (IdValue == nullptr);
		const FJsonValue  Id            = bNotification ? FJsonValue::Null() : *IdValue;

		const FJsonValue* Method = Request.Find("method");
		if (Method == nullptr || !Method->IsString())
		{
			if (bNotification)
			{
				return {}; // nothing to answer, and a notification never gets an error reply
			}
			return SerializeError(Id, -32600, "Invalid Request: 'method' must be a string");
		}
		const std::string_view MethodName = Method->AsString();
		const FJsonValue*      Params     = Request.Find("params");

		/// Serializes a successful result (or swallows it for a notification).
		const auto Reply = [bNotification, &Id](FJsonValue&& Result) -> std::string
		{
			if (bNotification)
			{
				return {};
			}
			FJsonValue Response = FJsonValue::Object();
			Response.Set("jsonrpc", FJsonValue::String("2.0"));
			Response.Set("id", Id);
			Response.Set("result", std::move(Result));
			return Response.Serialize(0);
		};

		if (MethodName == "initialize")
		{
			FJsonValue Capabilities = FJsonValue::Object();
			Capabilities.Set("tools", FJsonValue::Object());
			Capabilities.Set("resources", FJsonValue::Object());

			FJsonValue ServerInfo = FJsonValue::Object();
			ServerInfo.Set("name", FJsonValue::String(KServerName));
			ServerInfo.Set("version", FJsonValue::String(KServerVersion));

			FJsonValue Result = FJsonValue::Object();
			Result.Set("protocolVersion", FJsonValue::String(KProtocolVersion));
			Result.Set("capabilities", std::move(Capabilities));
			Result.Set("serverInfo", std::move(ServerInfo));
			Result.Set("instructions",
				FJsonValue::String("Maho engine MCP server: drive the live scene (scene.*), the asset "
								   "pipeline (asset.*), Lua (script.*), play mode (sim.*), the AI eye "
								   "(inspect.*), the undo history (history.*) and the typed material "
								   "system (material.*: author a .mmat, compile-check it with mapped "
								   "line numbers, derive .mmatinst values and bind them to an entity's "
								   "material slots). Every scene / material write is a Transaction, so "
								   "history.undo is always safe."));
			return Reply(std::move(Result));
		}

		if (MethodName == "notifications/initialized" || MethodName == "notifications/cancelled"
			|| MethodName == "initialized")
		{
			return {}; // notifications carry no id and are never answered
		}

		if (MethodName == "ping")
		{
			return Reply(FJsonValue::Object());
		}

		if (MethodName == "tools/list")
		{
			FJsonValue Tools = FJsonValue::Array();
			for (const Maho::MCPDetail::FToolDescriptor& Descriptor : Maho::MCPDetail::FMcpToolset::GetTools())
			{
				FJsonValue Item = FJsonValue::Object();
				Item.Set("name", FJsonValue::String(Descriptor.Name));
				Item.Set("description", FJsonValue::String(Descriptor.Description));
				Item.Set("inputSchema", Maho::MCPDetail::ParseEmbeddedJson(Descriptor.InputSchema));
				Tools.Push(std::move(Item));
			}
			FJsonValue Result = FJsonValue::Object();
			Result.Set("tools", std::move(Tools));
			return Reply(std::move(Result));
		}

		if (MethodName == "tools/call")
		{
			const FJsonValue* Name = (Params != nullptr && Params->IsObject()) ? Params->Find("name") : nullptr;
			if (Name == nullptr || !Name->IsString() || Name->Text.empty())
			{
				return SerializeError(Id, -32602, "Invalid params: 'name' is required");
			}
			const FJsonValue* Arguments = Params->Find("arguments");
			const FJsonValue  EmptyArguments = FJsonValue::Object();

			FMcpToolset        Toolset(InOutFrameControl);
			FJsonValue         Payload = FJsonValue::Object();
			std::string        Reason;
			bool               bToolFailed = false;
			const FJsonValue&  ActualArguments = (Arguments != nullptr && Arguments->IsObject())
				? *Arguments
				: EmptyArguments;
			if (!Toolset.CallTool(Name->Text, ActualArguments, Payload, Reason, bToolFailed))
			{
				return SerializeError(Id, -32602, "Invalid params: " + Reason);
			}

			FJsonValue ContentItem = FJsonValue::Object();
			ContentItem.Set("type", FJsonValue::String("text"));
			ContentItem.Set("text", FJsonValue::String(Payload.Serialize(0)));

			FJsonValue Content = FJsonValue::Array();
			Content.Push(std::move(ContentItem));

			FJsonValue Result = FJsonValue::Object();
			Result.Set("content", std::move(Content));
			Result.Set("isError", FJsonValue::Bool(bToolFailed));
			return Reply(std::move(Result));
		}

		if (MethodName == "resources/list")
		{
			FJsonValue Resources = FJsonValue::Array();
			for (const Maho::MCPDetail::FResourceDescriptor& Descriptor :
				Maho::MCPDetail::FMcpToolset::GetResources())
			{
				FJsonValue Item = FJsonValue::Object();
				Item.Set("uri", FJsonValue::String(Descriptor.Uri));
				Item.Set("name", FJsonValue::String(Descriptor.Name));
				Item.Set("description", FJsonValue::String(Descriptor.Description));
				Item.Set("mimeType", FJsonValue::String(Descriptor.MimeType));
				Resources.Push(std::move(Item));
			}
			FJsonValue Result = FJsonValue::Object();
			Result.Set("resources", std::move(Resources));
			return Reply(std::move(Result));
		}

		if (MethodName == "resources/read")
		{
			const FJsonValue* Uri = (Params != nullptr && Params->IsObject()) ? Params->Find("uri") : nullptr;
			if (Uri == nullptr || !Uri->IsString() || Uri->Text.empty())
			{
				return SerializeError(Id, -32602, "Invalid params: 'uri' is required");
			}

			FMcpToolset Toolset(InOutFrameControl);
			std::string Text;
			std::string Reason;
			if (!Toolset.ReadResource(Uri->Text, Text, Reason))
			{
				return SerializeError(Id, -32002, "Resource not found: " + Reason);
			}

			FJsonValue Content = FJsonValue::Object();
			Content.Set("uri", FJsonValue::String(Uri->Text));
			Content.Set("mimeType", FJsonValue::String("application/json"));
			Content.Set("text", FJsonValue::String(Text));

			FJsonValue Contents = FJsonValue::Array();
			Contents.Push(std::move(Content));

			FJsonValue Result = FJsonValue::Object();
			Result.Set("contents", std::move(Contents));
			return Reply(std::move(Result));
		}

		if (MethodName == "resources/templates/list")
		{
			FJsonValue Result = FJsonValue::Object();
			Result.Set("resourceTemplates", FJsonValue::Array());
			return Reply(std::move(Result));
		}

		if (bNotification)
		{
			return {}; // an unknown notification is silently ignored, per the JSON-RPC 2.0 contract
		}
		return SerializeError(Id, -32601, "Method not found: " + std::string(MethodName));
	}

	FRequestQueue                    Inbound;
	mutable std::mutex               TransportMutex;
	std::unique_ptr<IMcpTransport>   Transport;
	std::atomic<std::uint64_t>       ProcessedCount{ 0 };
};

/// @brief Module dependencies: everything whose SERVICE a tool resolves, so the batch's topological
///        sort starts `MahoMCP` last and every tool is live on the very first frame.
/// @note `Material` is listed so the `material.*` group of Stage 4 finds a live `IMaterialService` on
///       the first frame. It is still resolved through `GetService<IMaterialService>()` at CALL time
///       (the include is the header-only `Material.Interfaces`, never a `.lib`), so a process that
///       deliberately leaves the plugin out still gets the clean `isError` answer from every tool.
const char* const KMCPDependencies[] = { "Log", "Reflect", "Archive", "ECS", "GameWorld", "Asset",
	"StandardAssets", "Script", "Render", "RenderKit", "Transaction", "AssimpImporter", "Paths",
	"Material", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FMCPModule, "MahoMCP", KMCPDependencies)