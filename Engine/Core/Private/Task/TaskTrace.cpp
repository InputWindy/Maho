#include <Core/Task/TaskTrace.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <vector>

namespace Maho
{
namespace
{

const auto GTraceEpoch = std::chrono::steady_clock::now();

[[nodiscard]] std::uint64_t PackHandle(FTaskHandle Handle) noexcept
{
	return (static_cast<std::uint64_t>(Handle.Generation) << 32) | static_cast<std::uint64_t>(Handle.Index);
}

[[nodiscard]] std::string EscapeJson(std::string_view Input)
{
	std::string Out;
	Out.reserve(Input.size());
	for (char Ch : Input)
	{
		if (Ch == '"' || Ch == '\\')
		{
			Out.push_back('\\');
			Out.push_back(Ch);
		}
		else if (Ch == '\n')
		{
			Out += "\\n";
		}
		else if (static_cast<unsigned char>(Ch) >= 0x20)
		{
			Out.push_back(Ch);
		}
	}
	return Out;
}

} // namespace

struct FTaskTrace::FImpl
{
	struct FNodeEntry
	{
		std::uint64_t PackedId = 0;
		std::uint64_t Frame    = 0;
		std::string   Name;
	};

	struct FEdgeEntry
	{
		std::uint64_t FromId = 0;
		std::uint64_t ToId   = 0;
	};

	struct FSpanEntry
	{
		std::uint64_t PackedId   = 0;
		std::string   Name;
		std::uint32_t ThreadSlot = 0;
		std::int64_t  StartUs    = 0;
		std::int64_t  DurationUs = 0;
	};

	std::atomic<bool>       bEnabled{ false };
	mutable std::mutex      Mutex;
	std::vector<FNodeEntry> Nodes;
	std::vector<FEdgeEntry> Edges;
	std::vector<FSpanEntry> Spans;
};

FTaskTrace::FTaskTrace()
	: Impl(std::make_unique<FImpl>())
{
}

FTaskTrace::~FTaskTrace() = default;

void FTaskTrace::SetEnabled(bool bInEnabled) noexcept
{
#if MAHO_WITH_TRACE
	Impl->bEnabled.store(bInEnabled, std::memory_order_release);
#else
	(void)bInEnabled;
#endif
}

bool FTaskTrace::IsEnabled() const noexcept
{
#if MAHO_WITH_TRACE
	return Impl->bEnabled.load(std::memory_order_acquire);
#else
	return false;
#endif
}

void FTaskTrace::Clear()
{
	std::lock_guard Lock(Impl->Mutex);
	Impl->Nodes.clear();
	Impl->Edges.clear();
	Impl->Spans.clear();
}

void FTaskTrace::RecordSubmit(FTaskHandle Handle, std::uint64_t Frame, std::string_view Name,
	const FTaskHandle* Predecessors, std::size_t PredCount)
{
#if MAHO_WITH_TRACE
	if (!Impl->bEnabled.load(std::memory_order_acquire) || !Handle.IsValid())
	{
		return;
	}
	const std::uint64_t ToId = PackHandle(Handle);
	std::lock_guard Lock(Impl->Mutex);
	Impl->Nodes.push_back(FImpl::FNodeEntry{ ToId, Frame, Name.empty() ? std::string("(unnamed)") : std::string(Name) });
	if (Predecessors != nullptr)
	{
		for (std::size_t I = 0; I < PredCount; ++I)
		{
			if (Predecessors[I].IsValid())
			{
				Impl->Edges.push_back(FImpl::FEdgeEntry{ PackHandle(Predecessors[I]), ToId });
			}
		}
	}
#else
	(void)Handle;
	(void)Frame;
	(void)Name;
	(void)Predecessors;
	(void)PredCount;
#endif
}

void FTaskTrace::RecordExecution(FTaskHandle Handle, std::string_view Name, std::uint32_t ThreadSlot,
	std::int64_t StartUs, std::int64_t DurationUs)
{
#if MAHO_WITH_TRACE
	if (!Impl->bEnabled.load(std::memory_order_acquire))
	{
		return;
	}
	std::lock_guard Lock(Impl->Mutex);
	Impl->Spans.push_back(FImpl::FSpanEntry{
		PackHandle(Handle),
		Name.empty() ? std::string("(unnamed)") : std::string(Name),
		ThreadSlot,
		StartUs,
		DurationUs
	});
#else
	(void)Handle;
	(void)Name;
	(void)ThreadSlot;
	(void)StartUs;
	(void)DurationUs;
#endif
}

std::string FTaskTrace::ExportChromeTraceJson() const
{
	std::lock_guard Lock(Impl->Mutex);
	std::ostringstream Out;
	Out << "{\"traceEvents\":[\n";
	for (std::size_t I = 0; I < Impl->Spans.size(); ++I)
	{
		const auto& Span = Impl->Spans[I];
		Out << "  {\"name\":\"" << EscapeJson(Span.Name)
			<< "\",\"cat\":\"task\",\"ph\":\"X\",\"pid\":1,\"tid\":" << Span.ThreadSlot
			<< ",\"ts\":" << Span.StartUs
			<< ",\"dur\":" << Span.DurationUs << "}";
		if (I + 1 < Impl->Spans.size())
		{
			Out << ',';
		}
		Out << '\n';
	}
	Out << "]}\n";
	return Out.str();
}

std::string FTaskTrace::ExportGraphvizDot() const
{
	std::lock_guard Lock(Impl->Mutex);
	std::ostringstream Out;
	Out << "digraph MahoTaskGraph {\n";
	Out << "  rankdir=LR;\n";
	for (const auto& Node : Impl->Nodes)
	{
		Out << "  n" << Node.PackedId << " [label=\"" << EscapeJson(Node.Name)
			<< "\\nF" << Node.Frame << "\"];\n";
	}
	for (const auto& Edge : Impl->Edges)
	{
		Out << "  n" << Edge.FromId << " -> n" << Edge.ToId << ";\n";
	}
	Out << "}\n";
	return Out.str();
}

bool FTaskTrace::WriteChromeTraceFile(std::string_view FilePath) const
{
	std::ofstream Out{ std::string(FilePath) };
	if (!Out)
	{
		return false;
	}
	Out << ExportChromeTraceJson();
	return Out.good();
}

bool FTaskTrace::WriteGraphvizDotFile(std::string_view FilePath) const
{
	std::ofstream Out{ std::string(FilePath) };
	if (!Out)
	{
		return false;
	}
	Out << ExportGraphvizDot();
	return Out.good();
}

std::size_t FTaskTrace::RecordedEventCount() const noexcept
{
	std::lock_guard Lock(Impl->Mutex);
	return Impl->Spans.size();
}

std::size_t FTaskTrace::RecordedEdgeCount() const noexcept
{
	std::lock_guard Lock(Impl->Mutex);
	return Impl->Edges.size();
}

std::int64_t FTaskTrace::NowMicros() noexcept
{
	const auto Delta = std::chrono::steady_clock::now() - GTraceEpoch;
	return std::chrono::duration_cast<std::chrono::microseconds>(Delta).count();
}

FTaskTrace& GetTaskTrace() noexcept
{
	static FTaskTrace* const Instance = new FTaskTrace();
	return *Instance;
}

} // namespace Maho
