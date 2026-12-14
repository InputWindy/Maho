/// @file
/// @brief Post-capture analysis for the player's bounded Core task trace.
#pragma once

#include <Core/Task/TaskTrace.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Maho::SimulationPerf
{
namespace TraceDetail
{

inline constexpr std::size_t KNoIndex = (std::numeric_limits<std::size_t>::max)();

struct FTaskGroup
{
	std::string_view Name;
	std::size_t      Count = 0;
	std::uint64_t    TotalUs = 0;
	std::uint64_t    MaxUs = 0;
	std::uint64_t    MaxFrame = 0;
};

struct FPath
{
	const char*                Status = "complete";
	std::uint64_t              DurationUs = 0;
	std::vector<std::uint64_t> Ids;
	std::size_t                ExternalPredecessorEdges = 0;
};

/// Kahn's topological traversal with maximum predecessor weight. Across the captured window this
/// measures dependency-constrained task span time, including any stalls INSIDE task bodies.
/// Separate wait/frame scopes, inter-task gaps and ready-queue latency are not added. This is
/// neither exclusive CPU work nor the wall time of a frame. Missing predecessors (e.g. a warmup
/// boundary) break the proof of a complete chain and must not silently turn into roots.
[[nodiscard]] inline FPath LongestPath(const FTaskTrace& Trace,
	const std::vector<FTaskTraceSpanRecord>& Spans)
{
	const auto Status = Trace.GetCaptureStatus();
	if (Status.bTruncated)
	{
		return { "truncated", 0, {} };
	}
	if (!Status.bCompleted || Status.CapturedFrames < Status.TargetFrames)
	{
		return { "incompleteWindow", 0, {} };
	}

	std::vector<FTaskTraceNodeRecord> Nodes;
	std::vector<FTaskTraceEdgeRecord> Edges;
	Trace.CopyNodeRecords(Nodes);
	Trace.CopyEdgeRecords(Edges);

	struct FVertex
	{
		std::size_t FirstEdge = KNoIndex;
		std::size_t Pending = 0;
		std::size_t Parent = KNoIndex;
		std::int64_t Duration = -1;
		std::uint64_t Cost = 0;
	};
	struct FArc
	{
		std::size_t Next;
		std::size_t To;
	};
	std::vector<FVertex> Vertices(Nodes.size());
	std::vector<FArc> Arcs;
	Arcs.reserve(Edges.size());
	std::unordered_map<std::uint64_t, std::size_t> Index;
	Index.reserve(Nodes.size());
	for (std::size_t I = 0; I < Nodes.size(); ++I)
	{
		if (!Index.emplace(Nodes[I].Id, I).second)
		{
			return { "duplicateNode", 0, {} };
		}
	}
	for (const auto& Span : Spans)
	{
		if (Span.Category != ETraceSpanCategoryType::Task || Span.Id == 0)
		{
			continue;
		}
		const auto It = Index.find(Span.Id);
		if (It == Index.end())
		{
			return { "missingNode", 0, {} };
		}
		auto& Vertex = Vertices[It->second];
		if (Vertex.Duration >= 0 || Span.DurationUs < 0)
		{
			return { "invalidExecution", 0, {} };
		}
		Vertex.Duration = Span.DurationUs;
	}
	FPath Path;
	for (const auto& Edge : Edges)
	{
		const auto From = Index.find(Edge.FromId);
		const auto To = Index.find(Edge.ToId);
		if (To == Index.end())
		{
			return { "missingEndpoint", 0, {} };
		}
		if (From == Index.end())
		{
			// The predecessor can predate the warmup boundary. Preserve the measured
			// subgraph separately and explicitly withhold the full dependency path.
			++Path.ExternalPredecessorEdges;
			Path.Status = "missingEndpoint";
			continue;
		}
		auto& Head = Vertices[From->second].FirstEdge;
		Arcs.push_back({ Head, To->second });
		Head = Arcs.size() - 1;
		++Vertices[To->second].Pending;
	}

	std::vector<std::size_t> Queue;
	Queue.reserve(Nodes.size());
	for (std::size_t I = 0; I < Nodes.size(); ++I)
	{
		if (Vertices[I].Duration < 0)
		{
			return { "missingExecution", 0, {} };
		}
		if (Vertices[I].Pending == 0)
		{
			Queue.push_back(I);
		}
	}
	std::size_t End = KNoIndex;
	for (std::size_t Cursor = 0; Cursor < Queue.size(); ++Cursor)
	{
		const auto I = Queue[Cursor];
		auto& Current = Vertices[I];
		Current.Cost += static_cast<std::uint64_t>(Current.Duration);
		if (End == KNoIndex || Current.Cost > Vertices[End].Cost)
		{
			End = I;
		}
		for (auto A = Current.FirstEdge; A != KNoIndex; A = Arcs[A].Next)
		{
			auto& Next = Vertices[Arcs[A].To];
			if (Next.Parent == KNoIndex || Current.Cost > Next.Cost)
			{
				Next.Parent = I;
				Next.Cost = Current.Cost;
			}
			if (--Next.Pending == 0)
			{
				Queue.push_back(Arcs[A].To);
			}
		}
	}
	if (Queue.size() != Nodes.size())
	{
		return { "cycle", 0, {} };
	}
	if (End == KNoIndex)
	{
		return { "empty", 0, {} };
	}
	Path.DurationUs = Vertices[End].Cost;
	for (auto I = End; I != KNoIndex; I = Vertices[I].Parent)
	{
		Path.Ids.push_back(Nodes[I].Id);
	}
	std::reverse(Path.Ids.begin(), Path.Ids.end());
	return Path;
}

inline void AppendName(std::string& Out, std::string_view Name)
{
	constexpr char Hex[] = "0123456789abcdef";
	for (const char Ch : Name)
	{
		const auto Byte = static_cast<unsigned char>(Ch);
		if (Byte < 32)
		{
			Out += "\\u00";
			Out += Hex[Byte >> 4];
			Out += Hex[Byte & 15];
		}
		else
		{
			if (Ch == '"' || Ch == '\\')
			{
				Out += '\\';
			}
			Out += Ch;
		}
	}
}

/// Group actual executions (incl. ParallelFor chunks), never nested scopes. The fixed top-K
/// is ranked by aggregate elapsed microseconds, with name as a deterministic tie breaker.
[[nodiscard]] inline std::string Summary(const FTaskTrace& Trace)
{
	std::vector<FTaskTraceSpanRecord> Spans;
	Trace.CopySpanRecords(Spans);
	std::vector<FTaskGroup> Groups;
	std::unordered_map<std::string_view, std::size_t> Index;
	std::size_t Count = 0;
	for (const auto& Span : Spans)
	{
		if (Span.Category != ETraceSpanCategoryType::Task || Span.Id == 0 || Span.DurationUs < 0)
		{
			continue;
		}
		const auto [It, Inserted] = Index.emplace(Span.Name, Groups.size());
		if (Inserted)
		{
			Groups.push_back({ Span.Name });
		}
		auto& Group = Groups[It->second];
		const auto Us = static_cast<std::uint64_t>(Span.DurationUs);
		if (Group.Count == 0 || Us > Group.MaxUs)
		{
			Group.MaxUs = Us;
			Group.MaxFrame = Span.Frame;
		}
		Group.TotalUs += Us;
		++Group.Count;
		++Count;
	}

	const auto Top = (std::min)(Groups.size(), std::size_t{ 10 });
	std::partial_sort(Groups.begin(), Groups.begin() + Top, Groups.end(),
		[](const FTaskGroup& A, const FTaskGroup& B)
		{
			return A.TotalUs != B.TotalUs ? A.TotalUs > B.TotalUs : A.Name < B.Name;
		});
	std::string Json = "{\"taskSpanCount\":" + std::to_string(Count) + ",\"topTasks\":[";
	for (std::size_t I = 0; I < Top; ++I)
	{
		const auto& G = Groups[I];
		if (I != 0)
		{
			Json += ',';
		}
		Json += "{\"name\":\"";
		AppendName(Json, G.Name);
		Json += "\",\"count\":" + std::to_string(G.Count)
			+ ",\"totalSpanUs\":" + std::to_string(G.TotalUs)
			+ ",\"maxSpanUs\":" + std::to_string(G.MaxUs)
			+ ",\"maxFrame\":" + std::to_string(G.MaxFrame) + "}";
	}
	const FPath Path = LongestPath(Trace, Spans);
	Json += "],\"pathStatus\":\"";
	Json += Path.Status;
	Json += "\",\"longestDependencyPathUs\":";
	const auto Weight = Path.Ids.empty() ? std::string("null") : std::to_string(Path.DurationUs);
	Json += Path.ExternalPredecessorEdges == 0 ? Weight : "null";
	Json += ",\"externalPredecessorEdges\":" + std::to_string(Path.ExternalPredecessorEdges);
	Json += ",\"withinWindowPathUs\":";
	Json += Path.ExternalPredecessorEdges == 0 ? "null" : Weight;
	Json += Path.ExternalPredecessorEdges == 0
		? ",\"withinWindowTaskIds\":[],\"pathTaskIds\":["
		: ",\"pathTaskIds\":[],\"withinWindowTaskIds\":[";
	for (std::size_t I = 0; I < Path.Ids.size(); ++I)
	{
		if (I != 0)
		{
			Json += ',';
		}
		Json += std::to_string(Path.Ids[I]);
	}
	Json += ']';
	return Json;
}

} // namespace TraceDetail

/// Called once with workers drained after capture. Drop the analysis scratch space before
/// asking Core for its canonical bundle. No formatting, sorting or graph work on the hot path.
[[nodiscard]] inline std::string BuildTraceJson()
{
#if MAHO_WITH_TRACE
	const auto& Trace = GetTaskTrace();
	if (Trace.IsEnabled())
	{
		return R"({"pathStatus":"capturing","longestDependencyPathUs":null,"raw":null})";
	}
	std::string Json = TraceDetail::Summary(Trace);
	Json += ",\"raw\":";
	Json += Trace.ExportPerfBundleJson();
	Json += '}';
	return Json;
#else
	return R"({"pathStatus":"unavailable","longestDependencyPathUs":null,"raw":null})";
#endif
}

} // namespace Maho::SimulationPerf
