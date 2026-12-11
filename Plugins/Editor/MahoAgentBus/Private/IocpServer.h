/// @file
/// @brief The L1 transport of `MahoAgentBus.dll`: a REAL Windows I/O Completion Port server carrying
///        `MASP/1` frames over arbitrarily many long-lived TCP connections.
///
/// Why IOCP and not "one thread per connection + `select()`": 100 concurrent agents must cost a FIXED
/// number of threads (2-4) and must not hit `FD_SETSIZE`, and a per-connection thread that blocks in
/// `recv` is 100 sleeping stacks plus 100 context switches per wake-up. A completion port turns the
/// whole process into `N` kernel queues drained by 2-4 threads, which is the shape that scales to 1000+
/// sockets.
///
/// The four invariants this file has to get right, and how:
///
///   1. **One in-flight `WSASend` per socket, never more.** An `OVERLAPPED` `WSASend` does NOT preserve
///      ordering with respect to a second overlapping send, so two of them can interleave their bytes
///      and corrupt the stream. `FConnection` therefore owns a `SendMutex` + a queue + a
///      `bSendInFlight` flag: the queue is COALESCED into one buffer and exactly one `WSASend` is
///      outstanding; its completion clears the flag and starts the next batch.
///
///   2. **Reassembly across arbitrary TCP splits / coalescing.** TCP is a byte stream, so a frame can
///      arrive in seven pieces and three frames can arrive in one `WSARecv`. Each connection keeps an
///      accumulation buffer and a header-driven framing loop: `28 B` header -> validate magic /
///      version / `PayloadBytes <= 8 MiB` -> wait for the whole payload -> emit one frame.
///
///   3. **Zero dangling pointers with concurrent disconnect + `Stop()`.** `FConnection` is INTRUSIVELY
///      reference counted: the connection table holds one reference, and EVERY posted overlapped I/O
///      takes another which it releases on completion. `CancelIoEx` + `closesocket` make every
///      outstanding completion arrive, so the object can only be destroyed after its last completion --
///      which is what makes "concurrent abort during `Stop()`" a non-event rather than a silent UAF.
///
///   4. **`Stop()` returns in well under 100 ms.** Listener closed -> every client socket cancelled and
///      closed -> the IOCP threads (still running) retire the cancelled operations -> the connection
///      objects die -> one shutdown sentinel per worker -> join -> `WSACleanup`.
///
/// This is the ONLY file in the plugin that sees `<winsock2.h>` / `<windows.h>`.
#pragma once

#if defined(_WIN32)

#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
// `winsock2.h` MUST precede `windows.h`: otherwise winsock 1's definitions win and `WSARecv` /
// `WSAPoll` disappear behind their legacy `recv` / `select` aliases.
#	include <winsock2.h>
#	include <ws2tcpip.h>
#	include <windows.h>

#	include <MahoAgentBus/IAgentBus.h>

#	include <algorithm>
#	include <array>
#	include <atomic>
#	include <chrono>
#	include <cstddef>
#	include <cstdint>
#	include <cstring>
#	include <deque>
#	include <memory>
#	include <mutex>
#	include <string>
#	include <thread>
#	include <unordered_map>
#	include <utility>
#	include <vector>

namespace Maho::AgentBus
{

/// @brief One complete inbound `MASP/1` frame, already reassembled from the byte stream.
struct FMaspInboundFrame
{
	std::uint32_t          SessionId   = 0;
	std::uint64_t          RequestId   = 0;
	EMaspMessageType       MessageType = EMaspMessageType::GenericResponse;
	std::vector<std::byte> Payload;
};

/// @brief The native IOCP long-connection server (a fixed I/O-thread pool for 100+ connections).
class FIocpServer
{
public:
	/// @brief Bytes of one `WSARecv` chunk (one read may deliver several frames).
	static constexpr std::size_t KRecvChunkBytes = 64u * 1024u;

	/// @brief Upper bound on the completion-port worker pool.
	///
	/// The pool used to be clamped to FOUR, which caps how many `WSARecv` completions the transport can
	/// turn into frames per unit time: a 100-connection burst that arrives as ~50 segments per connection
	/// is ~5 000 completions, and four threads turned that into a ~10 000 ops/s ceiling on the wire --
	/// below the design point of a 100-agent matrix. Eight is still far under the connection count: a
	/// completion is a memcpy plus a queue push, and no commit ever holds the inbound lock.
	static constexpr std::uint32_t KIoWorkerCeiling = 8u;

	/// @brief Completion key of the shutdown sentinel (`0..` are never used as keys).
	static constexpr ULONG_PTR KShutdownCompletionKey = static_cast<ULONG_PTR>(~static_cast<ULONG_PTR>(0));

	/// @brief The two kinds of overlapped operation this server posts.
	enum class EIoOpType : std::uint32_t
	{
		Recv = 1,
		Send = 2,
	};

	FIocpServer() = default;
	~FIocpServer() { Stop(); }

	FIocpServer(const FIocpServer&)            = delete;
	FIocpServer& operator=(const FIocpServer&) = delete;

	// ── Lifecycle ─────────────────────────────────────────────────────────────────────────────────

	/// @brief Starts Winsock, binds `Config.BindAddress:Config.Port`, associates the completion port and
	///        starts the fixed worker count plus ONE lightweight accept thread.
	[[nodiscard]] bool Start(const FAgentBusConfig& Config, std::string& OutError);

	/// @brief Cancels every outstanding operation, joins every thread and frees Winsock (idempotent).
	void Stop();

	[[nodiscard]] bool          IsRunning() const noexcept { return bRunning.load(); }
	[[nodiscard]] std::uint16_t GetBoundPort() const noexcept { return BoundPort.load(); }

	[[nodiscard]] std::uint64_t GetAcceptedTotal() const noexcept { return AcceptedTotal.load(); }
	[[nodiscard]] std::size_t   GetConnectionCount() const;

	// ── The frame hand-off (called from the frame thread) ────────────────────────────────────────

	/// @brief Moves every reassembled inbound frame into `OutFrames` and leaves the queue empty.
	void DrainInbound(std::vector<FMaspInboundFrame>& OutFrames);

	/// @brief Moves the session ids of every connection that went away since the last call.
	void DrainClosedSessions(std::vector<std::uint32_t>& OutSessionIds);

	/// @brief Thread-safe, per-connection SERIALIZED send of one COMPLETE frame (header + payload).
	/// @return `false` when the session is gone or the socket already failed.
	[[nodiscard]] bool SendFrame(std::uint32_t SessionId, std::span<const std::byte> FrameBytes);

private:
	struct FConnection;

	/// @brief One posted overlapped operation. `OVERLAPPED` MUST be the first member: the completion
	///        port hands back a `LPOVERLAPPED` and this struct is recovered by a cast.
	struct FOverlappedOp
	{
		OVERLAPPED   Ov{};
		FConnection* Conn   = nullptr;
		EIoOpType    OpType = EIoOpType::Recv;
		WSABUF       Buf{};
	};

	/// @brief One client socket plus its reassembly / serialized-send state.
	struct FConnection
	{
		explicit FConnection(std::shared_ptr<std::atomic<std::int32_t>> InLiveCounter) noexcept
			: LiveCounter(std::move(InLiveCounter))
		{
		}

		~FConnection()
		{
			if (LiveCounter != nullptr)
			{
				LiveCounter->fetch_sub(1, std::memory_order_acq_rel);
			}
		}

		FConnection(const FConnection&)            = delete;
		FConnection& operator=(const FConnection&) = delete;

		void AddRef() noexcept { RefCount.fetch_add(1, std::memory_order_relaxed); }

		void Release() noexcept
		{
			if (RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
			{
				delete this;
			}
		}

		std::atomic<SOCKET>                Sock{ INVALID_SOCKET };
		std::uint32_t                      SessionId = 0;
		std::atomic<std::int32_t>          RefCount{ 1 };
		std::atomic<bool>                  bClosed{ false };

		/// @brief Serializes `WSASend` so at most ONE overlapped send is in flight per socket.
		std::mutex                         SendMutex;
		std::deque<std::vector<std::byte>> SendQueue;
		bool                               bSendInFlight = false;
		std::vector<std::byte>             SendScratch;

		/// @brief TCP reassembly buffer (a frame may be split across any number of reads).
		std::vector<std::byte>                 RecvAccum;
		std::array<std::byte, KRecvChunkBytes> RecvChunk{};

		FOverlappedOp RecvOp{};
		FOverlappedOp SendOp{};

		std::shared_ptr<std::atomic<std::int32_t>> LiveCounter;
	};

	// ── Accept path ──────────────────────────────────────────────────────────────────────────────

	void AcceptLoop();
	/// @return `true` when a client connection was accepted (the caller keeps draining the backlog).
	[[nodiscard]] bool AcceptOne();
	[[nodiscard]] bool AssociateConnection(FConnection* Connection);

	// ── IOCP worker path ─────────────────────────────────────────────────────────────────────────

	void WorkerLoop();
	void OnRecvComplete(FConnection* Connection, DWORD BytesTransferred, bool bSucceeded);
	void OnSendComplete(FConnection* Connection, bool bSucceeded);

	[[nodiscard]] bool PostRecv(FConnection* Connection);
	/// @brief Appends bytes and starts exactly one `WSASend` when nothing is in flight.
	[[nodiscard]] bool PostSend(FConnection* Connection, std::span<const std::byte> Bytes);
	/// @brief Starts the next coalesced batch; the caller holds `SendMutex`.
	[[nodiscard]] bool StartSendLocked(FConnection* Connection);

	/// @brief Frames as many complete `MASP/1` messages as `RecvAccum` holds.
	/// @return `false` on a protocol violation (the peer is then dropped).
	[[nodiscard]] bool ConsumeAccumulatedFrames(FConnection* Connection);

	/// @brief Marks the connection dead, removes it from the table and releases that table reference.
	void ShutdownConnection(FConnection* Connection);

	// ── State ────────────────────────────────────────────────────────────────────────────────────

	std::atomic<bool>          bRunning{ false };
	std::atomic<bool>          bStopping{ false };
	std::atomic<std::uint16_t> BoundPort{ 0 };
	std::atomic<std::uint64_t> AcceptedTotal{ 0 };
	std::atomic<std::uint32_t> NextSessionId{ 1 };

	SOCKET ListenSocket  = INVALID_SOCKET;
	HANDLE IocpHandle    = INVALID_HANDLE_VALUE;
	bool   bWsaStarted   = false;

	std::uint32_t IoWorkerThreads = 2;
	std::uint32_t MaxConnections  = 256;

	std::thread              AcceptThread;
	std::vector<std::thread> WorkerThreads;

	mutable std::mutex                              ConnectionsMutex;
	std::unordered_map<std::uint32_t, FConnection*> Connections;

	std::mutex                     InboundMutex;
	std::vector<FMaspInboundFrame> InboundFrames;

	std::mutex                 ClosedMutex;
	std::vector<std::uint32_t> ClosedSessions;

	/// @brief Shared with every connection so a destructor can decrement it after `Stop()` returned.
	std::shared_ptr<std::atomic<std::int32_t>> LiveConnections =
		std::make_shared<std::atomic<std::int32_t>>(0);
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Implementation
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline bool FIocpServer::Start(const FAgentBusConfig& Config, std::string& OutError)
{
	if (bRunning.load())
	{
		OutError = "the IOCP server is already running";
		return false;
	}
	bStopping.store(false);
	MaxConnections = (Config.MaxConnections == 0u) ? 256u : Config.MaxConnections;

	WSADATA WsaData{};
	if (::WSAStartup(MAKEWORD(2, 2), &WsaData) != 0)
	{
		OutError = "WSAStartup failed";
		return false;
	}
	bWsaStarted = true;

	// `WSA_FLAG_OVERLAPPED` is what makes an overlapped `WSARecv` / `WSASend` possible on this socket.
	ListenSocket = ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED);
	if (ListenSocket == INVALID_SOCKET)
	{
		OutError = "WSASocketW(listener) failed: " + std::to_string(::WSAGetLastError());
		Stop();
		return false;
	}

	const BOOL bReuseAddress = TRUE;
	(void)::setsockopt(ListenSocket, SOL_SOCKET, SO_REUSEADDR,
		reinterpret_cast<const char*>(&bReuseAddress), sizeof(bReuseAddress));

	sockaddr_in Address{};
	Address.sin_family = AF_INET;
	Address.sin_port   = ::htons(Config.Port);
	if (Config.BindAddress.empty() || Config.BindAddress == "0.0.0.0")
	{
		Address.sin_addr.s_addr = ::htonl(INADDR_ANY);
	}
	else if (::inet_pton(AF_INET, Config.BindAddress.c_str(), &Address.sin_addr) != 1)
	{
		Address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
	}

	if (::bind(ListenSocket, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address)) == SOCKET_ERROR)
	{
		OutError = "bind(" + Config.BindAddress + ":" + std::to_string(Config.Port)
			+ ") failed: " + std::to_string(::WSAGetLastError());
		Stop();
		return false;
	}
	if (::listen(ListenSocket, SOMAXCONN) == SOCKET_ERROR)
	{
		OutError = "listen() failed: " + std::to_string(::WSAGetLastError());
		Stop();
		return false;
	}

	sockaddr_in Bound{};
	int         BoundLength = static_cast<int>(sizeof(Bound));
	if (::getsockname(ListenSocket, reinterpret_cast<sockaddr*>(&Bound), &BoundLength) == 0)
	{
		BoundPort.store(::ntohs(Bound.sin_port));
	}

	// The single completion port, and the FIXED worker count that drains it.
	std::uint32_t RequestedWorkers = Config.IoWorkerThreads;
	if (RequestedWorkers == 0)
	{
		const unsigned Hardware = std::thread::hardware_concurrency();
		RequestedWorkers = (std::max)(2u, (std::min)(KIoWorkerCeiling, Hardware / 2u));
	}
	IoWorkerThreads = (std::max)(2u, (std::min)(KIoWorkerCeiling, RequestedWorkers));

	IocpHandle = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, IoWorkerThreads);
	if (IocpHandle == nullptr)
	{
		OutError = "CreateIoCompletionPort failed: " + std::to_string(::GetLastError());
		Stop();
		return false;
	}

	bRunning.store(true);
	WorkerThreads.reserve(IoWorkerThreads);
	for (std::uint32_t Index = 0; Index < IoWorkerThreads; ++Index)
	{
		WorkerThreads.emplace_back([this]() { WorkerLoop(); });
	}
	AcceptThread = std::thread([this]() { AcceptLoop(); });
	return true;
}

inline void FIocpServer::Stop()
{
	// Idempotent: the exchange below makes a concurrent / repeated call fall through to the cleanup,
	// which is written so that every step tolerates "already done".
	const bool bWasStopping = bStopping.exchange(true);
	const bool bWasRunning  = bRunning.exchange(false);
	if (!bWasRunning && bWasStopping && ListenSocket == INVALID_SOCKET && IocpHandle == INVALID_HANDLE_VALUE
		&& !bWsaStarted)
	{
		return;
	}

	// 1) The listener goes first: the accept thread polls it with a short timeout and only ever touches
	//    `ListenSocket`, so closing it here ends the accept loop in ONE poll interval.
	if (ListenSocket != INVALID_SOCKET)
	{
		(void)::closesocket(ListenSocket);
		ListenSocket = INVALID_SOCKET;
	}
	if (AcceptThread.joinable())
	{
		AcceptThread.join();
	}

	// 2) Cancel + close every live client. The snapshot is taken under the lock and the actual shutdown
	//    happens OUTSIDE it (`ShutdownConnection` takes the same lock to unlink itself).
	std::vector<FConnection*> Snapshot;
	{
		std::lock_guard Lock(ConnectionsMutex);
		Snapshot.reserve(Connections.size());
		for (const auto& Entry : Connections)
		{
			Snapshot.push_back(Entry.second);
		}
	}
	for (FConnection* Connection : Snapshot)
	{
		ShutdownConnection(Connection);
	}

	// 3) The workers are STILL running here, which is exactly why the drain below converges: every
	//    cancelled operation delivers one completion, that completion releases its reference, and the
	//    connection object dies when its last reference goes. Bounded so a wedged driver can never hang
	//    the host.
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
		while (LiveConnections->load(std::memory_order_acquire) > 0
			&& std::chrono::steady_clock::now() < Deadline)
		{
			::Sleep(1);
		}
	}

	// 4) One sentinel per worker, then join: `PostQueuedCompletionStatus` with a sentinel key is the only
	//    wake-up a worker blocked in `GetQueuedCompletionStatus` reacts to.
	if (IocpHandle != nullptr)
	{
		for (std::size_t Index = 0; Index < WorkerThreads.size(); ++Index)
		{
			(void)::PostQueuedCompletionStatus(IocpHandle, 0, KShutdownCompletionKey, nullptr);
		}
	}
	for (std::thread& Worker : WorkerThreads)
	{
		if (Worker.joinable())
		{
			Worker.join();
		}
	}
	WorkerThreads.clear();

	if (IocpHandle != nullptr)
	{
		(void)::CloseHandle(IocpHandle);
		IocpHandle = INVALID_HANDLE_VALUE;
	}

	{
		std::lock_guard Lock(ConnectionsMutex);
		// Anything still mapped here would mean a cancelled operation never completed; dropping the
		// table keeps the observable state coherent either way.
		Connections.clear();
	}
	{
		std::lock_guard Lock(InboundMutex);
		InboundFrames.clear();
	}

	if (bWsaStarted)
	{
		(void)::WSACleanup();
		bWsaStarted = false;
	}
	BoundPort.store(0);
}

inline std::size_t FIocpServer::GetConnectionCount() const
{
	std::lock_guard Lock(ConnectionsMutex);
	return Connections.size();
}

inline void FIocpServer::DrainInbound(std::vector<FMaspInboundFrame>& OutFrames)
{
	std::lock_guard Lock(InboundMutex);
	OutFrames.clear();
	if (InboundFrames.empty())
	{
		return;
	}
	OutFrames.reserve(InboundFrames.size());
	for (FMaspInboundFrame& Frame : InboundFrames)
	{
		OutFrames.push_back(std::move(Frame));
	}
	InboundFrames.clear();
}

inline void FIocpServer::DrainClosedSessions(std::vector<std::uint32_t>& OutSessionIds)
{
	std::lock_guard Lock(ClosedMutex);
	OutSessionIds.clear();
	OutSessionIds.swap(ClosedSessions);
}

inline bool FIocpServer::AcceptOne()
{
	sockaddr_in Peer{};
	int         PeerLength = static_cast<int>(sizeof(Peer));
	const SOCKET Client = ::accept(ListenSocket, reinterpret_cast<sockaddr*>(&Peer), &PeerLength);
	if (Client == INVALID_SOCKET)
	{
		return false;
	}

	{
		std::lock_guard Lock(ConnectionsMutex);
		if (Connections.size() >= static_cast<std::size_t>(MaxConnections))
		{
			(void)::closesocket(Client);
			return false;
		}
	}


	const BOOL bNoDelay = TRUE;
	(void)::setsockopt(Client, IPPROTO_TCP, TCP_NODELAY,
		reinterpret_cast<const char*>(&bNoDelay), sizeof(bNoDelay));

	FConnection* Connection = new FConnection(LiveConnections);
	Connection->Sock.store(Client, std::memory_order_relaxed);
	Connection->SessionId = NextSessionId.fetch_add(1, std::memory_order_relaxed);
	Connection->RecvAccum.reserve(2u * KRecvChunkBytes);
	LiveConnections->fetch_add(1, std::memory_order_acq_rel);
	AcceptedTotal.fetch_add(1, std::memory_order_relaxed);

	if (!AssociateConnection(Connection))
	{
		ShutdownConnection(Connection);
		return false;
	}
	{
		std::lock_guard Lock(ConnectionsMutex);
		Connections.emplace(Connection->SessionId, Connection);
	}
	if (!PostRecv(Connection))
	{
		ShutdownConnection(Connection);
		return false;
	}
	return true;
}

inline bool FIocpServer::AssociateConnection(FConnection* Connection)
{
	const HANDLE Associated = ::CreateIoCompletionPort(
		reinterpret_cast<HANDLE>(Connection->Sock.load(std::memory_order_relaxed)), IocpHandle,
		static_cast<ULONG_PTR>(Connection->SessionId), 0);
	return Associated != nullptr;
}

inline void FIocpServer::AcceptLoop()
{
	// ONE socket to poll, so `WSAPoll` here is a 20 ms stop-latency timer, not a connection multiplexer.
	constexpr int KPollTimeoutMs = 20;
	while (!bStopping.load())
	{
		WSAPOLLFD Poll{};
		Poll.fd      = ListenSocket;
		Poll.events  = POLLRDNORM;
		Poll.revents = 0;
		const int Ready = ::WSAPoll(&Poll, 1, KPollTimeoutMs);
		if (bStopping.load())
		{
			break;
		}
		if (Ready <= 0)
		{
			continue; // timeout (or the listener went away): re-check the flag
		}
		if ((Poll.revents & static_cast<SHORT>(POLLRDNORM | POLLIN)) == 0)
		{
			continue;
		}

		// Drain the WHOLE accept backlog per wake-up, not one connection per poll interval. The listen
		// socket is level-triggered for `POLLRDNORM`, so a pending connection makes the zero-timeout probe
		// below return immediately; when the backlog is empty it returns 0 and the loop goes back to the
		// 20 ms poll. Without this a 100-agent storm was admitted one connection per wake-up, which is what
		// paced a whole `--test-agent-bus` matrix at ~6 ms per accept (~0.6 s of pure admission skew).
		for (;;)
		{
			WSAPOLLFD Probe{};
			Probe.fd      = ListenSocket;
			Probe.events  = POLLRDNORM;
			Probe.revents = 0;
			if (::WSAPoll(&Probe, 1, 0) <= 0)
			{
				break;
			}
			if ((Probe.revents & static_cast<SHORT>(POLLRDNORM | POLLIN)) == 0)
			{
				break;
			}
			if (!AcceptOne())
			{
				break;
			}
		}
	}
}

inline void FIocpServer::WorkerLoop()
{
	for (;;)
	{
		DWORD        BytesTransferred = 0;
		ULONG_PTR    CompletionKey    = 0;
		LPOVERLAPPED Overlapped       = nullptr;
		const BOOL   bDequeued = ::GetQueuedCompletionStatus(IocpHandle, &BytesTransferred, &CompletionKey,
			&Overlapped, INFINITE);

		if (CompletionKey == KShutdownCompletionKey)
		{
			break;
		}
		if (Overlapped == nullptr)
		{
			if (!bDequeued && bStopping.load())
			{
				break;
			}
			continue;
		}

		auto*        Op         = reinterpret_cast<FOverlappedOp*>(Overlapped);
		FConnection* Connection = Op->Conn;
		if (Connection == nullptr)
		{
			continue;
		}

		if (Op->OpType == EIoOpType::Recv)
		{
			OnRecvComplete(Connection, BytesTransferred, bDequeued != FALSE);
		}
		else
		{
			OnSendComplete(Connection, bDequeued != FALSE);
		}

		// The reference taken by the post is released HERE, after the handler ran: the object can only
		// die after its last completion, which is the whole point of the intrusive counter.
		Connection->Release();
	}
}

inline void FIocpServer::OnRecvComplete(FConnection* Connection, DWORD BytesTransferred, bool bSucceeded)
{
	if (Connection == nullptr)
	{
		return;
	}
	if (!bSucceeded || BytesTransferred == 0 || Connection->bClosed.load(std::memory_order_acquire))
	{
		ShutdownConnection(Connection);
		return;
	}

	const std::size_t Chunk = static_cast<std::size_t>(BytesTransferred);
	if (Chunk > Connection->RecvChunk.size())
	{
		ShutdownConnection(Connection); // a driver cannot deliver more than the posted buffer
		return;
	}
	Connection->RecvAccum.insert(Connection->RecvAccum.end(), Connection->RecvChunk.begin(),
		Connection->RecvChunk.begin() + static_cast<std::ptrdiff_t>(Chunk));

	if (!ConsumeAccumulatedFrames(Connection))
	{
		ShutdownConnection(Connection);
		return;
	}
	if (!PostRecv(Connection))
	{
		ShutdownConnection(Connection);
	}
}

inline bool FIocpServer::ConsumeAccumulatedFrames(FConnection* Connection)
{
	std::vector<FMaspInboundFrame> Emitted;
	std::size_t                    Cursor = 0;

	for (;;)
	{
		const std::size_t Available = Connection->RecvAccum.size() - Cursor;
		if (Available < KMaspHeaderBytes)
		{
			break;
		}
		const FMaspFrameHeader Header = MaspDecodeHeader(Connection->RecvAccum.data() + Cursor);
		if (Header.Magic != KMaspMagic || Header.Version != KMaspProtocolVersion)
		{
			return false;
		}
		if (Header.PayloadBytes > KMaspMaxPayloadBytes)
		{
			return false;
		}
		const std::size_t FrameBytes = KMaspHeaderBytes + static_cast<std::size_t>(Header.PayloadBytes);
		if (Available < FrameBytes)
		{
			break;
		}

		FMaspInboundFrame Frame;
		Frame.SessionId   = Connection->SessionId;
		Frame.RequestId   = Header.RequestId;
		Frame.MessageType = Header.MessageType;
		const std::byte* PayloadBegin = Connection->RecvAccum.data() + Cursor + KMaspHeaderBytes;
		Frame.Payload.assign(PayloadBegin, PayloadBegin + Header.PayloadBytes);
		Emitted.push_back(std::move(Frame));

		Cursor += FrameBytes;
	}

	if (Cursor != 0)
	{
		Connection->RecvAccum.erase(Connection->RecvAccum.begin(),
			Connection->RecvAccum.begin() + static_cast<std::ptrdiff_t>(Cursor));
	}
	if (Connection->RecvAccum.size() > KMaspHeaderBytes + KMaspMaxPayloadBytes)
	{
		return false; // a single frame larger than the hard cap: drop the peer, never grow forever
	}

	if (!Emitted.empty())
	{
		std::lock_guard Lock(InboundMutex);
		for (FMaspInboundFrame& Frame : Emitted)
		{
			InboundFrames.push_back(std::move(Frame));
		}
	}
	return true;
}

inline bool FIocpServer::PostRecv(FConnection* Connection)
{
	if (Connection == nullptr || Connection->bClosed.load(std::memory_order_acquire))
	{
		return false;
	}
	const SOCKET Socket = Connection->Sock.load(std::memory_order_relaxed);
	if (Socket == INVALID_SOCKET)
	{
		return false;
	}

	std::memset(&Connection->RecvOp.Ov, 0, sizeof(OVERLAPPED));
	Connection->RecvOp.Conn    = Connection;
	Connection->RecvOp.OpType  = EIoOpType::Recv;
	Connection->RecvOp.Buf.buf = reinterpret_cast<char*>(Connection->RecvChunk.data());
	Connection->RecvOp.Buf.len = static_cast<ULONG>(Connection->RecvChunk.size());

	DWORD Flags    = 0;
	DWORD Received = 0;
	Connection->AddRef();
	const int Result = ::WSARecv(Socket, &Connection->RecvOp.Buf, 1, &Received, &Flags,
		&Connection->RecvOp.Ov, nullptr);
	if (Result == SOCKET_ERROR)
	{
		const int ErrorCode = ::WSAGetLastError();
		if (ErrorCode != WSA_IO_PENDING)
		{
			// The operation never started, so no completion will arrive: undo the reference here.
			Connection->Release();
			return false;
		}
	}
	return true;
}

inline bool FIocpServer::PostSend(FConnection* Connection, std::span<const std::byte> Bytes)
{
	if (Connection == nullptr)
	{
		return false;
	}
	std::lock_guard Lock(Connection->SendMutex);
	if (Connection->bClosed.load(std::memory_order_acquire))
	{
		return false;
	}
	Connection->SendQueue.emplace_back(Bytes.begin(), Bytes.end());
	if (Connection->bSendInFlight)
	{
		return true; // the in-flight completion will pick the queue up
	}
	return StartSendLocked(Connection);
}

inline bool FIocpServer::StartSendLocked(FConnection* Connection)
{
	if (Connection->bSendInFlight || Connection->SendQueue.empty())
	{
		return true;
	}
	if (Connection->bClosed.load(std::memory_order_acquire))
	{
		return false;
	}

	// COALESCE the whole queue into one buffer: fewer completions, and one `WSASend` per wake-up.
	Connection->SendScratch.clear();
	std::size_t Total = 0;
	for (const std::vector<std::byte>& Queued : Connection->SendQueue)
	{
		Total += Queued.size();
	}
	Connection->SendScratch.reserve(Total);
	for (const std::vector<std::byte>& Queued : Connection->SendQueue)
	{
		Connection->SendScratch.insert(Connection->SendScratch.end(), Queued.begin(), Queued.end());
	}
	Connection->SendQueue.clear();
	if (Connection->SendScratch.empty())
	{
		return true;
	}

	const SOCKET Socket = Connection->Sock.load(std::memory_order_relaxed);
	if (Socket == INVALID_SOCKET)
	{
		return false;
	}

	std::memset(&Connection->SendOp.Ov, 0, sizeof(OVERLAPPED));
	Connection->SendOp.Conn    = Connection;
	Connection->SendOp.OpType  = EIoOpType::Send;
	Connection->SendOp.Buf.buf = reinterpret_cast<char*>(Connection->SendScratch.data());
	Connection->SendOp.Buf.len = static_cast<ULONG>(Connection->SendScratch.size());
	Connection->bSendInFlight  = true;

	DWORD Sent = 0;
	Connection->AddRef();
	const int Result = ::WSASend(Socket, &Connection->SendOp.Buf, 1, &Sent, 0,
		&Connection->SendOp.Ov, nullptr);
	if (Result == SOCKET_ERROR)
	{
		const int ErrorCode = ::WSAGetLastError();
		if (ErrorCode != WSA_IO_PENDING)
		{
			Connection->bSendInFlight = false;
			Connection->SendScratch.clear();
			Connection->Release();
			return false;
		}
	}
	return true;
}

inline void FIocpServer::OnSendComplete(FConnection* Connection, bool bSucceeded)
{
	if (Connection == nullptr)
	{
		return;
	}
	bool bFailed = false;
	{
		std::lock_guard Lock(Connection->SendMutex);
		Connection->bSendInFlight = false;
		Connection->SendScratch.clear();
		if (!bSucceeded)
		{
			Connection->SendQueue.clear();
			bFailed = true;
		}
		else if (!Connection->bClosed.load(std::memory_order_acquire))
		{
			if (!StartSendLocked(Connection))
			{
				bFailed = true;
			}
		}
	}
	if (bFailed)
	{
		ShutdownConnection(Connection);
	}
}

inline void FIocpServer::ShutdownConnection(FConnection* Connection)
{
	if (Connection == nullptr)
	{
		return;
	}
	// Exactly one thread wins the transition; every other path is a no-op. That is what makes
	// `closesocket` happen once and the table reference be released exactly once.
	if (Connection->bClosed.exchange(true, std::memory_order_acq_rel))
	{
		return;
	}

	{
		std::lock_guard Lock(ConnectionsMutex);
		const auto It = Connections.find(Connection->SessionId);
		if (It != Connections.end() && It->second == Connection)
		{
			Connections.erase(It);
		}
	}
	{
		std::lock_guard Lock(ClosedMutex);
		ClosedSessions.push_back(Connection->SessionId);
	}

	// The close is serialized against `WSASend` by the connection's own `SendMutex`: after this block no
	// poster can observe a live handle, so a recycled SOCKET value can never be written to by mistake.
	{
		std::lock_guard Lock(Connection->SendMutex);
		const SOCKET Socket = Connection->Sock.exchange(INVALID_SOCKET, std::memory_order_acq_rel);
		if (Socket != INVALID_SOCKET)
		{
			// `CancelIoEx` retires every operation issued BEFORE this call (each delivers one
			// completion) and `closesocket` wakes anything still parked in the kernel. Both are needed:
			// cancel alone leaves the pending `WSARecv` armed, close alone does not touch an already
			// queued completion.
			(void)::CancelIoEx(reinterpret_cast<HANDLE>(Socket), nullptr);
			(void)::shutdown(Socket, SD_BOTH);
			(void)::closesocket(Socket);
		}
	}

	// The connection table's reference. Pending operations still hold their own, so the object stays
	// alive until the last cancellation completion has been processed.
	Connection->Release();
}

inline bool FIocpServer::SendFrame(std::uint32_t SessionId, std::span<const std::byte> FrameBytes)
{
	FConnection* Target = nullptr;
	{
		std::lock_guard Lock(ConnectionsMutex);
		const auto It = Connections.find(SessionId);
		if (It == Connections.end())
		{
			return false;
		}
		Target = It->second;
		// Take a reference while the table is locked: `ShutdownConnection` unlinks under the same lock,
		// so a pointer observed here cannot be freed before this method is done with it.
		Target->AddRef();
	}

	const bool bPosted = PostSend(Target, FrameBytes);
	if (!bPosted)
	{
		ShutdownConnection(Target);
	}
	Target->Release();
	return bPosted;
}

} // namespace Maho::AgentBus

#endif // _WIN32