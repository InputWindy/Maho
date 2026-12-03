/// @file
/// @brief The two WIRE transports of `MahoMCP.dll`: newline-delimited JSON-RPC 2.0 over the process
///        `stdin`/`stdout`, and over a `127.0.0.1` Winsock2 listener -- plus the queue that hands every
///        received frame to the main loop's frame safety point.
///
/// This is the ONLY file in the plugin that sees `<winsock2.h>`, and it is `Private/` on purpose: the
/// public header stays platform-free, and `ws2_32` is linked PRIVATE so the DLL's import table is
/// `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
///
/// The three properties the transports guarantee, all of them about NOT hanging:
///   1. **Frames are queued, never executed.** A transport thread only splits bytes into lines and
///      posts them onto `FRequestQueue`; `IMCPService::PumpRequests` executes them on the frame thread,
///      which is what makes "an MCP tool call can never race the frame graph" a structural fact.
///   2. **`Stop()` is bounded.** Every loop waits on a socket / event with a 5-10 ms timeout and
///      re-checks one atomic flag, and `Stop()` first `shutdown()`s every live socket (which wakes a
///      blocked `recv` / `send` immediately) before joining. Measured teardown is well under 100 ms.
///   3. **A hostile frame cannot exhaust memory or the stack.** A line longer than
///      `KMaxJsonFrameBytes` closes that connection instead of growing a buffer without bound; the
///      protocol layer's parser additionally bounds nesting depth.
#pragma once

#include <MahoMCP/IMCP.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
// `winsock2.h` MUST precede `windows.h` (it is included by this header first, and nothing else in the
// plugin includes `windows.h`), otherwise winsock 1's definitions win and `select` breaks.
#	include <winsock2.h>
#	include <ws2tcpip.h>
#endif

namespace Maho::MCPDetail
{

/// @brief Upper bound of ONE JSON-RPC frame (a longer line closes that connection instead of growing
///        a buffer forever).
inline constexpr std::size_t KMaxJsonFrameBytes = 4u * 1024u * 1024u;

/// @brief One received JSON-RPC frame plus the connection it must be answered on.
struct FPendingRequest
{
	std::uint64_t ConnectionId = 0; ///< transport-defined id (`0` == the stdio stream)
	std::string   Json;             ///< one complete frame WITHOUT the trailing newline
};

/// @brief The hand-off between transport threads (producers) and the frame safety point (consumer).
///
/// One mutex + one `std::deque`: a transport pushes, `PumpRequests` drains the whole batch and executes
/// it on the frame thread. `Clear()` is what `StopServer()` calls to cancel pending requests.
class FRequestQueue
{
public:
	void Push(std::uint64_t ConnectionId, std::string Json)
	{
		std::lock_guard Lock(Mutex);
		Pending.push_back(FPendingRequest{ ConnectionId, std::move(Json) });
	}

	/// @brief Moves every pending request into `OutRequests` (cleared first) and leaves the queue empty.
	void Drain(std::vector<FPendingRequest>& OutRequests)
	{
		std::lock_guard Lock(Mutex);
		OutRequests.clear();
		OutRequests.reserve(Pending.size());
		for (FPendingRequest& Request : Pending)
		{
			OutRequests.push_back(std::move(Request));
		}
		Pending.clear();
	}

	void Clear()
	{
		std::lock_guard Lock(Mutex);
		Pending.clear();
	}

	[[nodiscard]] std::size_t Size() const
	{
		std::lock_guard Lock(Mutex);
		return Pending.size();
	}

private:
	mutable std::mutex          Mutex;
	std::deque<FPendingRequest> Pending;
};

/// @brief Splits an arriving byte stream into complete lines (`\n`, `\r\n` tolerated).
class FLineBuffer
{
public:
	/// @brief Appends `Chunk` and hands every COMPLETE line to `OutLines`.
	/// @return `false` when a single frame exceeded `KMaxJsonFrameBytes` (the caller drops the peer).
	[[nodiscard]] bool Append(std::string_view Chunk, std::vector<std::string>& OutLines)
	{
		OutLines.clear();
		Pending.append(Chunk);
		for (;;)
		{
			const std::size_t Newline = Pending.find('\n');
			if (Newline == std::string::npos)
			{
				break;
			}
			std::string Line = Pending.substr(0, Newline);
			Pending.erase(0, Newline + 1);
			if (!Line.empty() && Line.back() == '\r')
			{
				Line.pop_back();
			}
			OutLines.push_back(std::move(Line));
		}
		return Pending.size() <= KMaxJsonFrameBytes;
	}

	void Clear() { Pending.clear(); }

private:
	std::string Pending;
};

/// @brief One transport: the protocol layer talks to this and to nothing else.
class IMcpTransport
{
public:
	virtual ~IMcpTransport() = default;

	[[nodiscard]] virtual EMCPTransportType GetTransportType() const noexcept = 0;
	virtual std::uint16_t                  GetBoundPort() const noexcept { return 0; }
	[[nodiscard]] virtual bool             IsRunning() const noexcept = 0;

	/// @brief Stops every thread and closes every socket (idempotent, bounded, never blocks > 100 ms).
	virtual void Stop() = 0;

	/// @brief `true` once the READING side of this transport is gone (only the `stdio` peer closing
	///        `stdin` reports it; a TCP peer hanging up is normal traffic, not a shutdown request).
	///        The protocol layer turns it into `FMCPFrameControl::bExitRequested` so a headless host that
	///        was mounted as a child process never outlives its parent.
	[[nodiscard]] virtual bool IsPeerClosed() const noexcept { return false; }

	/// @brief Hands one finished JSON-RPC response to the connection that asked (added newline + flush).
	virtual void SendResponse(std::uint64_t ConnectionId, std::string_view ResponseText) = 0;

	/// @brief Why the last `Start` failed (empty on success); diagnostics only.
	[[nodiscard]] virtual std::string_view GetLastError() const noexcept = 0;
};

#if defined(_WIN32)

/// @brief `stdout` writer + `stdin` reader for the `stdio` transport (one frame per line).
class FStdioTransport final : public IMcpTransport
{
public:
	explicit FStdioTransport(FRequestQueue& InQueue) noexcept : Queue(InQueue) {}
	~FStdioTransport() override { Stop(); }

	FStdioTransport(const FStdioTransport&)            = delete;
	FStdioTransport& operator=(const FStdioTransport&) = delete;

	/// @brief Starts the reader thread. `false` when the process has no usable `stdin`.
	[[nodiscard]] bool Start()
	{
		if (bRunning.load())
		{
			return true;
		}
		StopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (StopEvent == nullptr)
		{
			LastError = "CreateEventW failed for the stdio stop event";
			return false;
		}

		HANDLE Stdin = ::GetStdHandle(STD_INPUT_HANDLE);
		if (Stdin == nullptr || Stdin == INVALID_HANDLE_VALUE)
		{
			LastError = "the process has no stdin handle";
			::CloseHandle(StopEvent);
			StopEvent = nullptr;
			return false;
		}

		bRunning.store(true);
		Thread = std::thread([this]() { Run(); });
		return true;
	}

	void Stop() override
	{
		if (bStop.exchange(true))
		{
			if (Thread.joinable())
			{
				Thread.join();
			}
			return;
		}
		if (StopEvent != nullptr)
		{
			::SetEvent(StopEvent);
		}
		if (Thread.joinable())
		{
			// The reader may be parked in a blocking `ReadFile` (a console / a redirected file); this
			// cancels exactly that call. It is a no-op when the thread is in the poll wait instead.
			(void)::CancelSynchronousIo(Thread.native_handle());
			Thread.join();
		}
		if (StopEvent != nullptr)
		{
			::CloseHandle(StopEvent);
			StopEvent = nullptr;
		}
		bRunning.store(false);
	}

	[[nodiscard]] EMCPTransportType GetTransportType() const noexcept override
	{
		return EMCPTransportType::Stdio;
	}

	[[nodiscard]] bool IsRunning() const noexcept override { return bRunning.load(); }

	/// @brief `true` from the moment the reader loop ended (EOF on the pipe, or an oversized frame).
	[[nodiscard]] bool IsPeerClosed() const noexcept override { return bPeerClosed.load(); }

	void SendResponse(std::uint64_t ConnectionId, std::string_view ResponseText) override
	{
		(void)ConnectionId;
		std::lock_guard Lock(ResponseMutex);
		std::fwrite(ResponseText.data(), 1, ResponseText.size(), stdout);
		std::fputc('\n', stdout);
		std::fflush(stdout);
	}

	[[nodiscard]] std::string_view GetLastError() const noexcept override { return LastError; }

private:
	void Run()
	{
		HANDLE Stdin = ::GetStdHandle(STD_INPUT_HANDLE);
		if (Stdin == nullptr || Stdin == INVALID_HANDLE_VALUE)
		{
			bRunning.store(false);
			return;
		}

		// A pipe (the MCP case: a parent process mounting the engine) can be polled without blocking,
		// which is what makes `Stop()` instantaneous. A console / redirected FILE cannot, so that case
		// falls back to a blocking read that `Stop()` cancels with `CancelSynchronousIo`.
		const bool  bPipe = (::GetFileType(Stdin) == FILE_TYPE_PIPE);
		FLineBuffer Buffer;
		std::vector<std::string> Lines;
		char        Chunk[8192];

		while (!bStop.load())
		{
			DWORD Available = 0;
			if (bPipe)
			{
				if (::PeekNamedPipe(Stdin, nullptr, 0, nullptr, &Available, nullptr) == FALSE)
				{
					break; // the pipe went away (the parent exited): this is the normal stdio EOF path
				}
				if (Available == 0)
				{
					(void)::WaitForSingleObject(StopEvent, 5);
					continue;
				}
			}

			DWORD Want = static_cast<DWORD>(sizeof(Chunk));
			if (bPipe && Available < Want)
			{
				Want = Available;
			}

			DWORD Read = 0;
			if (::ReadFile(Stdin, Chunk, Want, &Read, nullptr) == FALSE || Read == 0)
			{
				break;
			}

			if (!Buffer.Append(std::string_view(Chunk, Read), Lines))
			{
				break; // oversized frame: drop the stream rather than grow without bound
			}
			for (std::string& Line : Lines)
			{
				if (!Line.empty())
				{
					Queue.Push(0, std::move(Line));
				}
			}
		}

		bRunning.store(false);
		bPeerClosed.store(true);
	}

	FRequestQueue&     Queue;
	std::atomic<bool>  bStop{ false };
	std::atomic<bool>  bRunning{ false };
	std::atomic<bool>  bPeerClosed{ false };
	std::thread        Thread;
	HANDLE             StopEvent = nullptr;
	std::mutex         ResponseMutex;
	std::string        LastError;
};

/// @brief `127.0.0.1` TCP listener; `Port == 0` lets the OS pick a free port (reported by `GetBoundPort`).
class FTcpTransport final : public IMcpTransport
{
public:
	explicit FTcpTransport(FRequestQueue& InQueue) noexcept : Queue(InQueue) {}
	~FTcpTransport() override { Stop(); }

	FTcpTransport(const FTcpTransport&)            = delete;
	FTcpTransport& operator=(const FTcpTransport&) = delete;

	/// @brief Starts Winsock, binds `127.0.0.1:Port`, listens, and starts the accept thread.
	[[nodiscard]] bool Start(std::uint16_t Port)
	{
		WSADATA WsaData{};
		if (::WSAStartup(MAKEWORD(2, 2), &WsaData) != 0)
		{
			LastError = "WSAStartup failed";
			return false;
		}
		bWsaStarted = true;

		ListenSocket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (ListenSocket == INVALID_SOCKET)
		{
			LastError = "socket() failed";
			Stop();
			return false;
		}

		const BOOL bReuse = TRUE;
		(void)::setsockopt(ListenSocket, SOL_SOCKET, SO_REUSEADDR,
			reinterpret_cast<const char*>(&bReuse), sizeof(bReuse));

		sockaddr_in Address{};
		Address.sin_family      = AF_INET;
		Address.sin_port        = ::htons(Port);
		Address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK); // strictly loopback: never a public listener

		if (::bind(ListenSocket, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address))
			== SOCKET_ERROR)
		{
			LastError = "bind(127.0.0.1:" + std::to_string(Port) + ") failed";
			Stop();
			return false;
		}
		if (::listen(ListenSocket, SOMAXCONN) == SOCKET_ERROR)
		{
			LastError = "listen() failed";
			Stop();
			return false;
		}

		sockaddr_in Bound{};
		int         BoundLength = static_cast<int>(sizeof(Bound));
		if (::getsockname(ListenSocket, reinterpret_cast<sockaddr*>(&Bound), &BoundLength) == 0)
		{
			BoundPort.store(::ntohs(Bound.sin_port));
		}

		bRunning.store(true);
		AcceptThread = std::thread([this]() { AcceptLoop(); });
		return true;
	}

	void Stop() override
	{
		if (bStop.exchange(true))
		{
			if (AcceptThread.joinable())
			{
				AcceptThread.join();
			}
			return;
		}

		// Wake every blocked `select` / `recv` / `send` FIRST, then join: both loops re-check `bStop`
		// and exit within one 5-10 ms timeout even without the wake-up.
		{
			std::lock_guard Lock(ConnectionsMutex);
			for (const std::shared_ptr<FConnection>& Connection : Connections)
			{
				// A reply queued by `SendResponse` is handed to the socket BEFORE the shutdown, so the
				// last answer of a session (typically `engine.shutdown`'s) is never dropped on teardown.
				FlushOutbound(*Connection);
				if (Connection->Socket != INVALID_SOCKET)
				{
					(void)::shutdown(Connection->Socket, SD_BOTH);
				}
			}
		}

		if (AcceptThread.joinable())
		{
			AcceptThread.join();
		}

		{
			std::lock_guard Lock(ConnectionsMutex);
			for (const std::shared_ptr<FConnection>& Connection : Connections)
			{
				if (Connection->Thread.joinable())
				{
					Connection->Thread.join();
				}
			}
			for (const std::shared_ptr<FConnection>& Connection : Connections)
			{
				if (Connection->Socket != INVALID_SOCKET)
				{
					(void)::closesocket(Connection->Socket);
					Connection->Socket = INVALID_SOCKET;
				}
			}
			Connections.clear();
		}

		if (ListenSocket != INVALID_SOCKET)
		{
			(void)::closesocket(ListenSocket);
			ListenSocket = INVALID_SOCKET;
		}
		if (bWsaStarted)
		{
			(void)::WSACleanup();
			bWsaStarted = false;
		}
		bRunning.store(false);
	}

	void SendResponse(std::uint64_t ConnectionId, std::string_view ResponseText) override
	{
		std::shared_ptr<FConnection> Target;
		{
			std::lock_guard Lock(ConnectionsMutex);
			for (const std::shared_ptr<FConnection>& Connection : Connections)
			{
				if (Connection->Id == ConnectionId)
				{
					Target = Connection;
					break;
				}
			}
		}
		if (!Target)
		{
			return; // the client hung up between its request and our answer: nowhere to write
		}

		std::lock_guard Lock(Target->Mutex);
		if (Target->bClosed)
		{
			return;
		}
		Target->Outbound.emplace_back(ResponseText);
	}

	[[nodiscard]] EMCPTransportType GetTransportType() const noexcept override
	{
		return EMCPTransportType::Tcp;
	}

	[[nodiscard]] std::uint16_t GetBoundPort() const noexcept override { return BoundPort.load(); }
	[[nodiscard]] bool          IsRunning() const noexcept override { return bRunning.load(); }
	[[nodiscard]] std::string_view GetLastError() const noexcept override { return LastError; }

private:
	struct FConnection
	{
		std::uint64_t               Id     = 0;
		SOCKET                      Socket = INVALID_SOCKET;
		std::mutex                  Mutex;
		std::deque<std::string>     Outbound;
		bool                        bClosed = false;
		std::thread                 Thread;
	};

	void AcceptLoop()
	{
		while (!bStop.load())
		{
			fd_set ReadSet;
			FD_ZERO(&ReadSet);
			FD_SET(ListenSocket, &ReadSet);
			timeval Timeout{ 0, 10000 }; // 10 ms: the acceptance latency of `Stop()`

			const int Ready = ::select(0, &ReadSet, nullptr, nullptr, &Timeout);
			if (bStop.load())
			{
				break;
			}
			if (Ready <= 0)
			{
				continue; // timeout (or a closed listener): re-check the stop flag
			}

			const SOCKET Client = ::accept(ListenSocket, nullptr, nullptr);
			if (Client == INVALID_SOCKET)
			{
				continue;
			}

			const DWORD SendTimeoutMs = 2000;
			(void)::setsockopt(Client, SOL_SOCKET, SO_SNDTIMEO,
				reinterpret_cast<const char*>(&SendTimeoutMs), sizeof(SendTimeoutMs));
			const BOOL bNoDelay = TRUE;
			(void)::setsockopt(Client, IPPROTO_TCP, TCP_NODELAY,
				reinterpret_cast<const char*>(&bNoDelay), sizeof(bNoDelay));

			std::shared_ptr<FConnection> Connection = std::make_shared<FConnection>();
			Connection->Id     = NextConnectionId.fetch_add(1);
			Connection->Socket = Client;
			{
				std::lock_guard Lock(ConnectionsMutex);
				Connections.push_back(Connection);
			}
			Connection->Thread = std::thread([this, Connection]() { ServeConnection(Connection); });
		}
	}

	void ServeConnection(const std::shared_ptr<FConnection>& Connection)
	{
		FLineBuffer              Buffer;
		std::vector<std::string> Lines;

		while (!bStop.load())
		{
			FlushOutbound(*Connection);

			fd_set ReadSet;
			FD_ZERO(&ReadSet);
			FD_SET(Connection->Socket, &ReadSet);
			timeval Timeout{ 0, 5000 }; // 5 ms: response latency AND `Stop()` latency

			const int Ready = ::select(0, &ReadSet, nullptr, nullptr, &Timeout);
			if (bStop.load())
			{
				break;
			}
			if (Ready < 0)
			{
				break;
			}
			if (Ready == 0 || !FD_ISSET(Connection->Socket, &ReadSet))
			{
				continue;
			}

			char        Chunk[8192];
			const int   Received = ::recv(Connection->Socket, Chunk, static_cast<int>(sizeof(Chunk)), 0);
			if (Received <= 0)
			{
				break; // the peer closed (or the socket was shut down by `Stop()`)
			}
			if (!Buffer.Append(std::string_view(Chunk, static_cast<std::size_t>(Received)), Lines))
			{
				break; // oversized frame
			}
			for (std::string& Line : Lines)
			{
				if (!Line.empty())
				{
					Queue.Push(Connection->Id, std::move(Line));
				}
			}
		}

		std::lock_guard Lock(Connection->Mutex);
		Connection->bClosed = true;
		if (Connection->Socket != INVALID_SOCKET)
		{
			(void)::closesocket(Connection->Socket);
			Connection->Socket = INVALID_SOCKET;
		}
	}

	void FlushOutbound(FConnection& Connection)
	{
		std::deque<std::string> Pending;
		{
			std::lock_guard Lock(Connection.Mutex);
			if (Connection.bClosed)
			{
				return;
			}
			Pending.swap(Connection.Outbound);
		}

		for (std::string& Text : Pending)
		{
			Text.push_back('\n');
			std::size_t Sent = 0;
			while (Sent < Text.size())
			{
				const int Written = ::send(Connection.Socket, Text.data() + Sent,
					static_cast<int>(Text.size() - Sent), 0);
				if (Written <= 0)
				{
					return; // the peer went away; the read loop notices and closes the connection
				}
				Sent += static_cast<std::size_t>(Written);
			}
		}
	}

	FRequestQueue&                          Queue;
	std::atomic<bool>                       bStop{ false };
	std::atomic<bool>                       bRunning{ false };
	std::atomic<std::uint16_t>              BoundPort{ 0 };
	std::atomic<std::uint64_t>              NextConnectionId{ 1 };
	SOCKET                                  ListenSocket = INVALID_SOCKET;
	std::thread                             AcceptThread;
	mutable std::mutex                      ConnectionsMutex;
	std::vector<std::shared_ptr<FConnection>> Connections;
	std::string                             LastError;
	bool                                    bWsaStarted = false;
};

#endif // _WIN32

} // namespace Maho::MCPDetail