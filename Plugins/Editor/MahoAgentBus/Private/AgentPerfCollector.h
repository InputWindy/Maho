/// @file
/// @brief The agent-bus performance window of `MahoAgentBus.dll` (`Private/`, header-only, zero
///        third-party dependency).
///
/// It is the MASP half of the same pipeline `MahoMCP`'s `PerfCollector.h` implements: a bounded
/// multi-frame capture that correlates five observables per frame
/// (`FTaskTrace` CPU spans, `FRDGPassGpuTiming` GPU passes, `IDiagService` deltas,
/// `FGPUDrivenFrameStats` and `FMemorySnapshot`) and answers ONE structured hotspot document.
///
/// Why a second implementation instead of a shared header: the two plugins are separately loadable
/// Editor modules and the architecture forbids one from including the other's `Private/` directory. The
/// state machine is deliberately the same shape, so a reader of one reads the other; the analysis is
/// deterministic and depends only on the records it is handed.
///
/// Bounded by construction: `frames <= 240`, the `FTaskTrace` window carries its own span / node / edge
/// caps, and every per-frame table is a fixed-size struct in a `std::vector` reserved up front. Nothing
/// here ever calls `vkDeviceWaitIdle` or blocks the frame thread.
#pragma once

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskTrace.h>
#include <Diag/IDiag.h>
#include <GPUDriven/IGPUDriven.h>
#include <Render/IRender.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::AgentBus::Perf
{

/// @brief Hard cap on one window's frames (the request decoder clamps to it).
inline constexpr std::uint32_t KMaxPerfFrames = 240;

/// @brief Hard cap on one Top-K table.
inline constexpr std::uint32_t KMaxPerfTopK = 50;

/// @brief A frame above `max(16.67 ms, p50 * 1.5)` counts as a spike.
inline constexpr double KSpikeFloorMs = 16.6667;
inline constexpr double KSpikeFactor  = 1.5;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Tiny JSON value helpers (strings, not a DOM: the analysis is computed in C++ and only rendered here)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Appends one RFC-8259 string literal (quoted and escaped).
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

[[nodiscard]] inline std::string JsonStringValue(std::string_view Text)
{
	std::string Out;
	AppendJsonString(Out, Text);
	return Out;
}

[[nodiscard]] inline std::string JsonUintValue(std::uint64_t Value)
{
	return std::to_string(Value);
}

[[nodiscard]] inline std::string JsonIntValue(std::int64_t Value)
{
	return std::to_string(Value);
}

[[nodiscard]] inline std::string JsonNumberValue(double Value)
{
	if (!(Value == Value) || Value > 1.0e300 || Value < -1.0e300)
	{
		return "0"; // NaN / infinity are not RFC-8259 numbers
	}
	char Buffer[64];
	std::snprintf(Buffer, sizeof(Buffer), "%.6f", Value);
	return std::string(Buffer);
}

[[nodiscard]] inline std::string JsonBoolValue(bool bValue)
{
	return bValue ? std::string("true") : std::string("false");
}

/// @brief `{"k":v,...}` from an ordered field list.
[[nodiscard]] inline std::string JsonObject(
	std::initializer_list<std::pair<std::string_view, std::string>> Fields)
{
	std::string Out;
	Out.push_back('{');
	bool bFirst = true;
	for (const auto& Field : Fields)
	{
		if (!bFirst)
		{
			Out.push_back(',');
		}
		bFirst = false;
		AppendJsonString(Out, Field.first);
		Out.push_back(':');
		Out += Field.second;
	}
	Out.push_back('}');
	return Out;
}

/// @brief `[a,b,...]` from already-rendered items.
[[nodiscard]] inline std::string JsonArray(const std::vector<std::string>& Items)
{
	std::string Out;
	Out.push_back('[');
	for (std::size_t Index = 0; Index < Items.size(); ++Index)
	{
		if (Index != 0u)
		{
			Out.push_back(',');
		}
		Out += Items[Index];
	}
	Out.push_back(']');
	return Out;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] inline std::filesystem::path PathFromUtf8(std::string_view Text)
{
	if (Text.empty())
	{
		return {};
	}
	const std::u8string Utf8(reinterpret_cast<const char8_t*>(Text.data()), Text.size());
	try
	{
		return std::filesystem::path(Utf8);
	}
	catch (const std::exception&)
	{
		return std::filesystem::path(std::string(Text));
	}
}

[[nodiscard]] inline bool WriteTextFile(std::string_view Path, std::string_view Text)
{
	if (Path.empty())
	{
		return false;
	}
	const std::filesystem::path Target = PathFromUtf8(Path);
	std::error_code             Error;
	if (Target.has_parent_path())
	{
		std::filesystem::create_directories(Target.parent_path(), Error);
	}
	std::ofstream Out(Target, std::ios::binary | std::ios::trunc);
	if (!Out)
	{
		return false;
	}
	Out.write(Text.data(), static_cast<std::streamsize>(Text.size()));
	return Out.good();
}

/// @brief Linear-interpolated percentile of an ASCENDING-sorted vector.
[[nodiscard]] inline double Percentile(const std::vector<double>& Sorted, double Percent)
{
	if (Sorted.empty())
	{
		return 0.0;
	}
	if (Sorted.size() == 1u)
	{
		return Sorted.front();
	}
	const double      Position = Percent * static_cast<double>(Sorted.size() - 1u);
	const std::size_t Low      = static_cast<std::size_t>((std::max)(0.0, Position));
	const std::size_t High     = (std::min)(Low + 1u, Sorted.size() - 1u);
	const double      Fraction = Position - static_cast<double>(Low);
	return Sorted[Low] * (1.0 - Fraction) + Sorted[High] * Fraction;
}

/// @brief One memory tag of one sample.
struct FTagSample
{
	std::string   Tag;
	std::uint64_t CurrentBytes = 0;
};

/// @brief Everything the window knows about ONE frame.
struct FSample
{
	std::uint64_t Frame    = 0;
	std::int64_t  SampleUs = 0;

	bool                           bHasGpu  = false;
	std::uint64_t                  GpuFrame = 0;
	std::vector<FRDGPassGpuTiming> GpuTimings;

	bool                                             bHasDiag = false;
	std::array<std::uint64_t, KDiagCounterTypeCount> DiagDeltas{};

	bool          bHasDriven    = false;
	std::uint32_t Instances     = 0;
	std::uint32_t Visible       = 0;
	std::uint32_t Scattered     = 0;
	std::uint32_t DrawCalls     = 0;
	std::uint64_t UploadedBytes = 0;

	bool                        bHasMemory   = false;
	std::uint64_t               CurrentBytes = 0;
	std::uint64_t               PeakBytes    = 0;
	std::uint64_t               AllocCount   = 0;
	std::vector<FTagSample>     TopTags;
};

/// @brief One window request (`PerfCaptureWindowReq` payload, already clamped by the decoder).
struct FOptions
{
	std::uint32_t Frames           = 30;
	std::uint32_t WarmupFrames     = 2;
	std::uint32_t TopK             = 10;
	bool          bIncludeRawTrace = false;
	std::string   OutputPath;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The collector
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The agent-bus performance window (started on the frame thread by `PerfCaptureWindowReq`).
class FCollector
{
public:
	void Start(const FOptions& InOptions)
	{
		Options    = InOptions;
		bCapturing = true;
		bCompleted = false;
		bWrittenOut = false;
		Samples.clear();
		Samples.reserve(static_cast<std::size_t>((std::max)(1u, Options.Frames)));
		bHasLastDiag      = false;
		bHasLastUploaded  = false;
		LastUploadedBytes = 0;
		LastGpuFrame      = 0;
		LastDiag.fill(0);

		FTaskTraceCaptureConfig Config;
		Config.MaxFrames    = (std::max)(1u, Options.Frames);
		Config.WarmupFrames = Options.WarmupFrames;
		Config.MaxSpans     = 262144;
		Config.MaxNodes     = 65536;
		Config.MaxEdges     = 131072;
		GetTaskTrace().BeginCaptureWindow(Config);
	}

	void Reset()
	{
		GetTaskTrace().StopCaptureWindow();
		GetTaskTrace().Clear();
		Samples.clear();
		Options           = FOptions{};
		bCapturing        = false;
		bCompleted        = false;
		bWrittenOut       = false;
		bHasLastDiag      = false;
		bHasLastUploaded  = false;
		LastUploadedBytes = 0;
		LastGpuFrame      = 0;
		LastDiag.fill(0);
	}

	void Stop()
	{
		if (!bCapturing)
		{
			return;
		}
		bCapturing = false;
		bCompleted = true;
		GetTaskTrace().StopCaptureWindow();
		AutoWrite();
	}

	/// @brief Samples ONE frame (`0` == "the trace's current frame"). Called from the frame safety point.
	void SampleFrame(std::uint64_t Frame)
	{
		if (!bCapturing)
		{
			return;
		}
		const std::uint32_t Target = (std::max)(1u, Options.Frames);
		if (Samples.size() >= static_cast<std::size_t>(Target))
		{
			Stop();
			return;
		}

		FTaskTrace&                   Trace  = GetTaskTrace();
		const FTaskTraceCaptureStatus Status = Trace.GetCaptureStatus();
		const std::uint64_t           Current = (Frame != 0) ? Frame : Trace.GetCurrentFrame();
		if (!Status.bActive && !Status.bCompleted)
		{
			return; // warmup: deliberately not part of the profile
		}
		if (!Samples.empty() && Samples.back().Frame == Current)
		{
			return; // one sample per frame
		}

		FSample Sample;
		Sample.Frame    = Current;
		Sample.SampleUs = FTaskTrace::NowMicros();

		if (IRenderService* Render = GetRenderService())
		{
			std::vector<FRDGPassGpuTiming> Timings;
			if (Render->GetLastFrameGpuTimings(Timings) && !Timings.empty())
			{
				const std::uint64_t GpuFrame = Timings.front().FrameNumber;
				const bool bAlready = (GpuFrame != 0)
					&& (GpuFrame == LastGpuFrame
						|| (!Samples.empty() && Samples.back().GpuFrame == GpuFrame));
				if (!bAlready)
				{
					Sample.bHasGpu    = true;
					Sample.GpuFrame   = GpuFrame;
					Sample.GpuTimings = std::move(Timings);
					LastGpuFrame      = GpuFrame;
				}
			}
		}

		if (IDiagService* Diag = GetDiagService())
		{
			std::vector<FDiagSubsystemSnapshot> Snapshots;
			Diag->CopySnapshots(Snapshots);
			std::array<std::uint64_t, KDiagCounterTypeCount> Totals{};
			for (const FDiagSubsystemSnapshot& Snapshot : Snapshots)
			{
				for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
				{
					Totals[Index] += Snapshot.Values[Index];
				}
			}
			Sample.bHasDiag = true;
			for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
			{
				Sample.DiagDeltas[Index] = bHasLastDiag
					? (Totals[Index] >= LastDiag[Index] ? Totals[Index] - LastDiag[Index] : 0u)
					: Totals[Index];
			}
			LastDiag     = Totals;
			bHasLastDiag = true;
		}

		if (IGPUDrivenService* Driven = GetGPUDriven())
		{
			const FGPUDrivenFrameStats Stats       = Driven->GetLastFrameStats();
			const std::uint64_t        UploadedNow = Driven->GetUploadedBytesTotal();
			Sample.bHasDriven    = true;
			Sample.Instances     = Stats.Instances;
			Sample.Visible       = Stats.Visible;
			Sample.Scattered     = Stats.Scattered;
			Sample.DrawCalls     = Stats.DrawCalls;
			Sample.UploadedBytes = bHasLastUploaded
				? (UploadedNow >= LastUploadedBytes ? UploadedNow - LastUploadedBytes : 0u)
				: 0u;
			LastUploadedBytes = UploadedNow;
			bHasLastUploaded  = true;
		}

		{
			const FMemorySnapshot Snapshot = FMemory::CaptureSnapshot();
			Sample.bHasMemory   = true;
			Sample.CurrentBytes = Snapshot.TotalCurrentBytes;
			Sample.PeakBytes    = Snapshot.TotalPeakBytes;
			Sample.AllocCount   = Snapshot.TotalAllocCount;

			std::vector<FTagSample> Tags;
			Tags.reserve(Snapshot.Tags.size());
			for (std::size_t Index = 0; Index < Snapshot.Tags.size(); ++Index)
			{
				const FMemoryTagStats& Stats = Snapshot.Tags[Index];
				if (Stats.CurrentBytes == 0u)
				{
					continue;
				}
				Tags.push_back(FTagSample{ FMemory::GetTagName(static_cast<EMemoryTag>(Index)),
					Stats.CurrentBytes });
			}
			std::sort(Tags.begin(), Tags.end(),
				[](const FTagSample& Left, const FTagSample& Right)
				{ return Left.CurrentBytes > Right.CurrentBytes; });
			if (Tags.size() > 8u)
			{
				Tags.resize(8u);
			}
			Sample.TopTags = std::move(Tags);
		}

		Samples.push_back(std::move(Sample));
		if (Samples.size() >= static_cast<std::size_t>(Target))
		{
			Stop();
		}
	}

	[[nodiscard]] bool               IsCapturing() const noexcept { return bCapturing; }
	[[nodiscard]] bool               IsCompleted() const noexcept { return bCompleted; }
	[[nodiscard]] std::uint32_t      CapturedFrames() const noexcept
	{
		return static_cast<std::uint32_t>(Samples.size());
	}
	[[nodiscard]] const FOptions&    GetOptions() const noexcept { return Options; }
	[[nodiscard]] const std::vector<FSample>& GetSamples() const noexcept { return Samples; }

	[[nodiscard]] std::string PhaseText() const
	{
		if (bCapturing)
		{
			return "capturing";
		}
		return bCompleted ? "completed" : "idle";
	}

	/// @brief `{ status, capturing, completed, capturedFrames, targetFrames, warmupFrames, ... }`.
	[[nodiscard]] std::string BuildStatusJson() const
	{
		const FTaskTraceCaptureStatus Status = GetTaskTrace().GetCaptureStatus();
		return JsonObject({
			{ "status", JsonStringValue(PhaseText()) },
			{ "capturing", JsonBoolValue(bCapturing) },
			{ "completed", JsonBoolValue(bCompleted) },
			{ "capturedFrames", JsonUintValue(CapturedFrames()) },
			{ "targetFrames", JsonUintValue(Options.Frames) },
			{ "warmupFrames", JsonUintValue(Options.WarmupFrames) },
			{ "spanCount", JsonUintValue(static_cast<std::uint64_t>(Status.SpanCount)) },
			{ "nodeCount", JsonUintValue(static_cast<std::uint64_t>(Status.NodeCount)) },
			{ "edgeCount", JsonUintValue(static_cast<std::uint64_t>(Status.EdgeCount)) },
			{ "truncated", JsonBoolValue(Status.bTruncated) },
			{ "startFrame", JsonUintValue(Status.StartFrame) },
			{ "endFrame", JsonUintValue(Status.EndFrame) },
		});
	}

	// ── The analysis ─────────────────────────────────────────────────────────────────────────────

	/// @brief The whole answer of one window: status + summary (+ the per-frame table when asked).
	[[nodiscard]] std::string BuildReportJson(std::uint32_t TopK, bool bIncludeFrames) const
	{
		std::string Status = BuildStatusJson();
		if (!Status.empty() && Status.back() == '}')
		{
			Status.pop_back();
		}
		std::string Out = std::move(Status);
		Out += ",\"ok\":true,\"summary\":";
		Out += BuildSummaryJson(TopK);
		if (bIncludeFrames)
		{
			Out += ",\"frames\":";
			Out += BuildSamplesJson();
		}
		Out.push_back('}');
		return Out;
	}

	/// @brief The per-frame correlation table (`gpuTimings` / `diagDeltas` / `gpuDriven` / `memory`).
	[[nodiscard]] std::string BuildSamplesJson() const
	{
		std::vector<std::string> Items;
		Items.reserve(Samples.size());
		for (const FSample& Sample : Samples)
		{
			std::vector<std::string> Fields;
			Fields.emplace_back("\"frame\":" + JsonUintValue(Sample.Frame));
			if (Sample.bHasGpu)
			{
				std::vector<std::string> Passes;
				double                   TotalMs = 0.0;
				for (const FRDGPassGpuTiming& Timing : Sample.GpuTimings)
				{
					Passes.push_back(JsonObject({
						{ "name", JsonStringValue(Timing.PassName) },
						{ "durationMs", JsonNumberValue(Timing.DurationMs) },
					}));
					TotalMs += Timing.DurationMs;
				}
				Fields.emplace_back("\"gpuFrame\":" + JsonUintValue(Sample.GpuFrame));
				Fields.emplace_back("\"gpuTimings\":" + JsonArray(Passes));
				Fields.emplace_back("\"gpuTotalMs\":" + JsonNumberValue(TotalMs));
			}
			if (Sample.bHasDiag)
			{
				std::string Diag = "{";
				for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
				{
					if (Index != 0u)
					{
						Diag.push_back(',');
					}
					AppendJsonString(Diag, ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index)));
					Diag.push_back(':');
					Diag += JsonUintValue(Sample.DiagDeltas[Index]);
				}
				Diag.push_back('}');
				Fields.emplace_back("\"diagDeltas\":" + Diag);
			}
			if (Sample.bHasDriven)
			{
				Fields.emplace_back("\"gpuDriven\":" + JsonObject({
					{ "instances", JsonUintValue(Sample.Instances) },
					{ "visible", JsonUintValue(Sample.Visible) },
					{ "scattered", JsonUintValue(Sample.Scattered) },
					{ "drawCalls", JsonUintValue(Sample.DrawCalls) },
					{ "uploadedBytes", JsonUintValue(Sample.UploadedBytes) },
				}));
			}
			if (Sample.bHasMemory)
			{
				std::vector<std::string> Tags;
				for (const FTagSample& Tag : Sample.TopTags)
				{
					Tags.push_back(JsonObject({
						{ "tag", JsonStringValue(Tag.Tag) },
						{ "currentBytes", JsonUintValue(Tag.CurrentBytes) },
					}));
				}
				Fields.emplace_back("\"memory\":" + JsonObject({
					{ "currentBytes", JsonUintValue(Sample.CurrentBytes) },
					{ "peakBytes", JsonUintValue(Sample.PeakBytes) },
					{ "allocCount", JsonUintValue(Sample.AllocCount) },
					{ "topTags", JsonArray(Tags) },
				}));
			}

			std::string Entry = "{";
			for (std::size_t Index = 0; Index < Fields.size(); ++Index)
			{
				if (Index != 0u)
				{
					Entry.push_back(',');
				}
				Entry += Fields[Index];
			}
			Entry.push_back('}');
			Items.push_back(std::move(Entry));
		}
		return JsonArray(Items);
	}

	/// @brief The structured hotspot summary (`bottleneck`, hotspots, critical path, parallelism, ...).
	[[nodiscard]] std::string BuildSummaryJson(std::uint32_t TopK) const
	{
		const std::uint32_t Limit = (std::max)(1u, (std::min)(TopK, KMaxPerfTopK));

		FTaskTrace& Trace = GetTaskTrace();
		std::vector<FTaskTraceSpanRecord> Spans;
		std::vector<FTaskTraceEdgeRecord> Edges;
		std::vector<FTaskTraceFrameRecord> Frames;
		Trace.CopySpanRecords(Spans);
		Trace.CopyEdgeRecords(Edges);
		Trace.CopyFrameRecords(Frames);

		// ── frame durations ─────────────────────────────────────────────────────────────────────
		std::vector<std::uint64_t> FrameNumbers;
		std::vector<double>        FrameMs;
		for (const FTaskTraceFrameRecord& Frame : Frames)
		{
			if (Frame.EndUs <= Frame.StartUs)
			{
				continue;
			}
			FrameNumbers.push_back(Frame.Frame);
			FrameMs.push_back(static_cast<double>(Frame.EndUs - Frame.StartUs) / 1000.0);
		}
		if (FrameMs.empty())
		{
			for (std::size_t Index = 1; Index < Samples.size(); ++Index)
			{
				const std::int64_t Delta = Samples[Index].SampleUs - Samples[Index - 1u].SampleUs;
				if (Delta <= 0)
				{
					continue;
				}
				FrameNumbers.push_back(Samples[Index].Frame);
				FrameMs.push_back(static_cast<double>(Delta) / 1000.0);
			}
		}

		double      TotalFrameMs  = 0.0;
		double      MaxFrameMs    = 0.0;
		std::size_t MaxFrameIndex = 0;
		for (std::size_t Index = 0; Index < FrameMs.size(); ++Index)
		{
			TotalFrameMs += FrameMs[Index];
			if (FrameMs[Index] > MaxFrameMs)
			{
				MaxFrameMs    = FrameMs[Index];
				MaxFrameIndex = Index;
			}
		}
		std::vector<double> FrameSorted = FrameMs;
		std::sort(FrameSorted.begin(), FrameSorted.end());

		const double AvgFrameMs = FrameMs.empty() ? 0.0 : TotalFrameMs / static_cast<double>(FrameMs.size());
		const double P50Ms      = Percentile(FrameSorted, 0.50);
		const double P95Ms      = Percentile(FrameSorted, 0.95);
		const double P99Ms      = Percentile(FrameSorted, 0.99);
		const double SpikeLimit = (std::max)(KSpikeFloorMs, P50Ms * KSpikeFactor);

		std::vector<std::string> Spikes;
		std::uint32_t            SpikeCount = 0;
		for (std::size_t Index = 0; Index < FrameMs.size(); ++Index)
		{
			if (FrameMs[Index] <= SpikeLimit)
			{
				continue;
			}
			++SpikeCount;
			if (Spikes.size() < 24u)
			{
				Spikes.push_back(JsonObject({
					{ "frame", JsonUintValue(FrameNumbers[Index]) },
					{ "ms", JsonNumberValue(FrameMs[Index]) },
				}));
			}
		}

		const std::string FrameStats = JsonObject({
			{ "frameCount", JsonUintValue(static_cast<std::uint64_t>(FrameMs.size())) },
			{ "avgMs", JsonNumberValue(AvgFrameMs) },
			{ "p50Ms", JsonNumberValue(P50Ms) },
			{ "p95Ms", JsonNumberValue(P95Ms) },
			{ "p99Ms", JsonNumberValue(P99Ms) },
			{ "maxMs", JsonNumberValue(MaxFrameMs) },
			{ "spikeFrameCount", JsonUintValue(SpikeCount) },
			{ "spikeFrames", JsonArray(Spikes) },
		});

		// ── CPU spans ───────────────────────────────────────────────────────────────────────────
		struct FHotspot
		{
			std::string         Name;
			std::uint64_t       Count   = 0;
			double              TotalMs = 0.0;
			double              MaxMs   = 0.0;
			std::vector<double> Durations;
		};

		std::map<std::string, FHotspot> CpuByName;
		std::map<std::string, FHotspot> GpuByName;
		double        TaskMs = 0.0;
		double        WaitMs = 0.0;
		double        RhiSyncMs = 0.0;
		double        FrameScopeMs = 0.0;
		std::uint64_t TaskSpanCount = 0;

		for (const FTaskTraceSpanRecord& Span : Spans)
		{
			const double DurationMs = static_cast<double>((std::max)(std::int64_t{ 0 }, Span.DurationUs)) / 1000.0;
			switch (Span.Category)
			{
			case ETraceSpanCategoryType::Task:
				TaskMs += DurationMs;
				++TaskSpanCount;
				break;
			case ETraceSpanCategoryType::Wait:
				WaitMs += DurationMs;
				break;
			case ETraceSpanCategoryType::RhiSync:
				RhiSyncMs += DurationMs;
				break;
			case ETraceSpanCategoryType::FrameScope:
				FrameScopeMs += DurationMs;
				break;
			case ETraceSpanCategoryType::GpuPass:
			default:
				continue; // measured by the query pool, not by a CPU span
			}

			FHotspot& Entry = CpuByName[Span.Name];
			Entry.Name      = Span.Name;
			++Entry.Count;
			Entry.TotalMs += DurationMs;
			Entry.MaxMs    = (std::max)(Entry.MaxMs, DurationMs);
			Entry.Durations.push_back(DurationMs);
		}

		double        GpuTotalMs    = 0.0;
		std::uint32_t GpuFrameCount = 0;
		for (const FSample& Sample : Samples)
		{
			if (!Sample.bHasGpu)
			{
				continue;
			}
			++GpuFrameCount;
			for (const FRDGPassGpuTiming& Timing : Sample.GpuTimings)
			{
				GpuTotalMs += Timing.DurationMs;
				FHotspot& Entry = GpuByName[Timing.PassName];
				Entry.Name      = Timing.PassName;
				++Entry.Count;
				Entry.TotalMs += Timing.DurationMs;
				Entry.MaxMs    = (std::max)(Entry.MaxMs, Timing.DurationMs);
				Entry.Durations.push_back(Timing.DurationMs);
			}
		}

		const auto BuildHotspots = [Limit](std::map<std::string, FHotspot>& Table,
			double GrandTotalMs) -> std::string
		{
			std::vector<const FHotspot*> Ordered;
			Ordered.reserve(Table.size());
			for (const auto& Pair : Table)
			{
				Ordered.push_back(&Pair.second);
			}
			std::sort(Ordered.begin(), Ordered.end(),
				[](const FHotspot* Left, const FHotspot* Right)
				{
					if (Left->TotalMs != Right->TotalMs)
					{
						return Left->TotalMs > Right->TotalMs;
					}
					return Left->Name < Right->Name;
				});
			if (Ordered.size() > Limit)
			{
				Ordered.resize(Limit);
			}
			std::vector<std::string> Items;
			Items.reserve(Ordered.size());
			for (const FHotspot* Entry : Ordered)
			{
				std::vector<double> Sorted = Entry->Durations;
				std::sort(Sorted.begin(), Sorted.end());
				Items.push_back(JsonObject({
					{ "name", JsonStringValue(Entry->Name) },
					{ "count", JsonUintValue(Entry->Count) },
					{ "totalMs", JsonNumberValue(Entry->TotalMs) },
					{ "avgMs", JsonNumberValue(Entry->Count == 0u
						? 0.0 : Entry->TotalMs / static_cast<double>(Entry->Count)) },
					{ "p95Ms", JsonNumberValue(Percentile(Sorted, 0.95)) },
					{ "maxMs", JsonNumberValue(Entry->MaxMs) },
					{ "sharePct", JsonNumberValue(GrandTotalMs > 0.0
						? (Entry->TotalMs / GrandTotalMs) * 100.0 : 0.0) },
				}));
			}
			return JsonArray(Items);
		};

		// ── critical path of the slowest frame ──────────────────────────────────────────────────
		std::uint64_t TargetFrame = 0;
		if (!FrameMs.empty())
		{
			TargetFrame = FrameNumbers[MaxFrameIndex];
		}
		else if (!Samples.empty())
		{
			TargetFrame = Samples.front().Frame;
		}

		struct FNodeInfo
		{
			std::string  Name;
			std::int64_t StartUs = 0;
			std::int64_t EndUs   = 0;
		};
		std::map<std::uint64_t, FNodeInfo> NodeById;
		for (const FTaskTraceSpanRecord& Span : Spans)
		{
			if (Span.Frame != TargetFrame || Span.Id == 0)
			{
				continue;
			}
			FNodeInfo Info;
			Info.Name    = Span.Name;
			Info.StartUs = Span.StartUs;
			Info.EndUs   = Span.StartUs + (std::max)(std::int64_t{ 0 }, Span.DurationUs);
			NodeById[Span.Id] = std::move(Info);
		}

		std::map<std::uint64_t, std::vector<std::uint64_t>> Preds;
		std::map<std::uint64_t, std::vector<std::uint64_t>> Succs;
		for (const FTaskTraceEdgeRecord& Edge : Edges)
		{
			if (NodeById.find(Edge.FromId) == NodeById.end() || NodeById.find(Edge.ToId) == NodeById.end())
			{
				continue;
			}
			Succs[Edge.FromId].push_back(Edge.ToId);
			Preds[Edge.ToId].push_back(Edge.FromId);
		}

		std::map<std::uint64_t, std::int64_t>  Best;
		std::map<std::uint64_t, std::uint64_t> BestPred;
		std::map<std::uint64_t, std::size_t>   InDegree;
		for (const auto& Pair : NodeById)
		{
			InDegree[Pair.first] = Preds.count(Pair.first) != 0 ? Preds[Pair.first].size() : 0u;
			Best[Pair.first]     = 0;
			BestPred[Pair.first] = 0;
		}

		std::vector<std::uint64_t>            Ready;
		std::map<std::uint64_t, std::int64_t> Cost;
		for (const auto& Pair : InDegree)
		{
			if (Pair.second == 0u)
			{
				Ready.push_back(Pair.first);
			}
		}

		std::uint64_t BestNode = 0;
		std::int64_t  BestCost = 0;
		std::size_t   Guard    = NodeById.size() + 1u;
		while (!Ready.empty() && Guard > 0u)
		{
			--Guard;
			const std::uint64_t NodeId = Ready.back();
			Ready.pop_back();

			const FNodeInfo&   Info = NodeById[NodeId];
			const std::int64_t Own  = Info.EndUs - Info.StartUs;
			Cost[NodeId] = Best[NodeId] + Own;
			if (Cost[NodeId] > BestCost)
			{
				BestCost = Cost[NodeId];
				BestNode = NodeId;
			}
			for (const std::uint64_t Succ : Succs[NodeId])
			{
				if (Cost[NodeId] > Best[Succ])
				{
					Best[Succ]     = Cost[NodeId];
					BestPred[Succ] = NodeId;
				}
				std::size_t& Degree = InDegree[Succ];
				if (Degree > 0u)
				{
					--Degree;
					if (Degree == 0u)
					{
						Ready.push_back(Succ);
					}
				}
			}
		}

		std::vector<std::uint64_t> Chain;
		{
			std::uint64_t Cursor = BestNode;
			while (Cursor != 0 && Chain.size() < NodeById.size() + 1u)
			{
				Chain.push_back(Cursor);
				Cursor = BestPred[Cursor];
			}
			std::reverse(Chain.begin(), Chain.end());
		}

		std::vector<std::string> PathNodes;
		std::int64_t             PathStartUs = 0;
		std::int64_t             PathEndUs   = 0;
		std::int64_t             WaitGapUs   = 0;
		for (std::size_t Index = 0; Index < Chain.size(); ++Index)
		{
			const FNodeInfo& Info = NodeById[Chain[Index]];
			if (Index == 0)
			{
				PathStartUs = Info.StartUs;
			}
			PathEndUs = (std::max)(PathEndUs, Info.EndUs);

			std::int64_t PredEndUs = -1;
			if (Preds.count(Chain[Index]) != 0)
			{
				for (const std::uint64_t Pred : Preds[Chain[Index]])
				{
					const FNodeInfo& PredInfo = NodeById[Pred];
					PredEndUs = (PredEndUs < 0) ? PredInfo.EndUs : (std::max)(PredEndUs, PredInfo.EndUs);
				}
			}
			if (PredEndUs >= 0 && Info.StartUs > PredEndUs)
			{
				WaitGapUs = (std::max)(WaitGapUs, Info.StartUs - PredEndUs);
			}

			PathNodes.push_back(JsonObject({
				{ "id", JsonUintValue(Chain[Index]) },
				{ "name", JsonStringValue(Info.Name) },
				{ "startUs", JsonIntValue(Info.StartUs) },
				{ "durationMs", JsonNumberValue(
					static_cast<double>(Info.EndUs - Info.StartUs) / 1000.0) },
			}));
		}

		const double PathMs    = static_cast<double>((std::max)(std::int64_t{ 0 }, PathEndUs - PathStartUs)) / 1000.0;
		const double PathShare = (MaxFrameMs > 0.0) ? (PathMs / MaxFrameMs) * 100.0 : 0.0;
		const std::string CriticalPath = JsonObject({
			{ "frame", JsonUintValue(TargetFrame) },
			{ "frameMs", JsonNumberValue(MaxFrameMs) },
			{ "nodeCount", JsonUintValue(static_cast<std::uint64_t>(PathNodes.size())) },
			{ "totalMs", JsonNumberValue(PathMs) },
			{ "sharePct", JsonNumberValue(PathShare) },
			{ "waitGapUs", JsonIntValue(WaitGapUs) },
			{ "nodes", JsonArray(PathNodes) },
		});

		// ── parallelism / saturation ────────────────────────────────────────────────────────────
		const double WallMs = (TotalFrameMs > 0.0)
			? TotalFrameMs
			: (AvgFrameMs * static_cast<double>((std::max)(FrameMs.size(), std::size_t{ 1 })));
		const std::string Parallelism = JsonObject({
			{ "avgConcurrency", JsonNumberValue(WallMs > 0.0 ? TaskMs / WallMs : 0.0) },
			{ "waitSharePct", JsonNumberValue(WallMs > 0.0 ? (WaitMs / WallMs) * 100.0 : 0.0) },
			{ "rhiSyncSharePct", JsonNumberValue(WallMs > 0.0 ? (RhiSyncMs / WallMs) * 100.0 : 0.0) },
			{ "frameScopePct", JsonNumberValue(WallMs > 0.0 ? (FrameScopeMs / WallMs) * 100.0 : 0.0) },
			{ "taskSpanCount", JsonUintValue(TaskSpanCount) },
			{ "gpuFrameCount", JsonUintValue(GpuFrameCount) },
		});

		// ── diag / GPU-Driven / memory ─────────────────────────────────────────────────────────
		std::array<std::uint64_t, KDiagCounterTypeCount> DiagTotals{};
		for (const FSample& Sample : Samples)
		{
			for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
			{
				DiagTotals[Index] += Sample.DiagDeltas[Index];
			}
		}
		std::string DiagAnomalies = "{\"available\":" + JsonBoolValue(GetDiagService() != nullptr);
		for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
		{
			DiagAnomalies.push_back(',');
			AppendJsonString(DiagAnomalies, ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index)));
			DiagAnomalies.push_back(':');
			DiagAnomalies += JsonUintValue(DiagTotals[Index]);
		}
		DiagAnomalies.push_back('}');

		std::uint64_t DrivenInstances = 0;
		std::uint64_t DrivenVisible   = 0;
		std::uint64_t DrivenDrawCalls = 0;
		std::uint64_t DrivenUploaded  = 0;
		std::uint32_t PeakInstances   = 0;
		std::uint32_t DrivenSamples   = 0;
		for (const FSample& Sample : Samples)
		{
			if (!Sample.bHasDriven)
			{
				continue;
			}
			++DrivenSamples;
			DrivenInstances += Sample.Instances;
			DrivenVisible   += Sample.Visible;
			DrivenDrawCalls += Sample.DrawCalls;
			DrivenUploaded  += Sample.UploadedBytes;
			PeakInstances    = (std::max)(PeakInstances, Sample.Instances);
		}
		const std::string GpuDrivenSummary = JsonObject({
			{ "available", JsonBoolValue(DrivenSamples != 0u) },
			{ "sampleCount", JsonUintValue(DrivenSamples) },
			{ "avgInstances", JsonNumberValue(DrivenSamples == 0u
				? 0.0 : static_cast<double>(DrivenInstances) / DrivenSamples) },
			{ "peakInstances", JsonUintValue(PeakInstances) },
			{ "avgVisible", JsonNumberValue(DrivenSamples == 0u
				? 0.0 : static_cast<double>(DrivenVisible) / DrivenSamples) },
			{ "avgDrawCalls", JsonNumberValue(DrivenSamples == 0u
				? 0.0 : static_cast<double>(DrivenDrawCalls) / DrivenSamples) },
			{ "culledRatio", JsonNumberValue(DrivenInstances == 0u
				? 0.0 : 1.0 - static_cast<double>(DrivenVisible) / static_cast<double>(DrivenInstances)) },
			{ "uploadedBytesTotal", JsonUintValue(DrivenUploaded) },
		});

		const FSample* FirstSample = nullptr;
		const FSample* LastSample  = nullptr;
		std::uint64_t  PeakBytes   = 0;
		for (const FSample& Sample : Samples)
		{
			if (!Sample.bHasMemory)
			{
				continue;
			}
			if (FirstSample == nullptr)
			{
				FirstSample = &Sample;
			}
			LastSample = &Sample;
			PeakBytes  = (std::max)(PeakBytes, Sample.PeakBytes);
		}
		const std::uint64_t StartBytes = FirstSample != nullptr ? FirstSample->CurrentBytes : 0u;
		const std::uint64_t EndBytes   = LastSample != nullptr ? LastSample->CurrentBytes : 0u;

		std::vector<FTagSample> Growth;
		if (FirstSample != nullptr && LastSample != nullptr && FirstSample != LastSample)
		{
			for (const FTagSample& After : LastSample->TopTags)
			{
				std::uint64_t Before = 0;
				for (const FTagSample& Prior : FirstSample->TopTags)
				{
					if (Prior.Tag == After.Tag)
					{
						Before = Prior.CurrentBytes;
						break;
					}
				}
				if (After.CurrentBytes > Before)
				{
					Growth.push_back(FTagSample{ After.Tag, After.CurrentBytes - Before });
				}
			}
			std::sort(Growth.begin(), Growth.end(),
				[](const FTagSample& Left, const FTagSample& Right)
				{ return Left.CurrentBytes > Right.CurrentBytes; });
		}
		std::vector<std::string> GrowthItems;
		for (std::size_t Index = 0; Index < Growth.size() && Index < 8u; ++Index)
		{
			GrowthItems.push_back(JsonObject({
				{ "tag", JsonStringValue(Growth[Index].Tag) },
				{ "deltaBytes", JsonUintValue(Growth[Index].CurrentBytes) },
			}));
		}

		const std::string MemoryDelta = JsonObject({
			{ "available", JsonBoolValue(FirstSample != nullptr) },
			{ "startBytes", JsonUintValue(StartBytes) },
			{ "endBytes", JsonUintValue(EndBytes) },
			{ "deltaCurrentBytes", JsonIntValue(
				static_cast<std::int64_t>(EndBytes) - static_cast<std::int64_t>(StartBytes)) },
			{ "peakBytes", JsonUintValue(PeakBytes) },
			{ "allocCount", JsonUintValue(LastSample != nullptr ? LastSample->AllocCount : 0u) },
			{ "topGrowingTags", JsonArray(GrowthItems) },
		});

		// ── bottleneck classification ──────────────────────────────────────────────────────────
		const double FramesForAverage = static_cast<double>((std::max)(std::size_t{ 1 }, FrameMs.size()));
		const double CpuPerFrameMs    = TaskMs / FramesForAverage;
		const double GpuPerFrameMs    = (GpuFrameCount != 0u)
			? GpuTotalMs / static_cast<double>(GpuFrameCount) : 0.0;
		const double SyncPerFrameMs   = (WaitMs + RhiSyncMs) / FramesForAverage;
		const double UploadPerFrameB  = DrivenSamples == 0u
			? 0.0
			: static_cast<double>(DrivenUploaded) / static_cast<double>(DrivenSamples);

		const std::uint64_t EvictedPages = DiagTotals[static_cast<std::size_t>(EDiagCounterType::EvictedPages)];
		const std::uint64_t LostPages    = DiagTotals[static_cast<std::size_t>(EDiagCounterType::LostPages)];
		const std::uint64_t Overflow     = DiagTotals[static_cast<std::size_t>(EDiagCounterType::Overflow)];

		std::string              Bottleneck;
		std::vector<std::string> Reasons;
		if (FrameMs.empty())
		{
			Bottleneck = "unknown";
			Reasons.push_back(JsonStringValue(
				"no frame duration was measured (the host published no frame boundary)"));
		}
		else if (SyncPerFrameMs > AvgFrameMs * 0.30 && SyncPerFrameMs > GpuPerFrameMs)
		{
			Bottleneck = "sync_stall";
			Reasons.push_back(JsonStringValue(
				"wait + rhi_sync dominates the frame: " + JsonNumberValue(SyncPerFrameMs) + " ms of "
				+ JsonNumberValue(AvgFrameMs) + " ms"));
		}
		else if (GpuPerFrameMs > CpuPerFrameMs * 1.2 && GpuPerFrameMs > AvgFrameMs * 0.35)
		{
			Bottleneck = "gpu_bound";
			Reasons.push_back(JsonStringValue(
				"GPU passes total " + JsonNumberValue(GpuPerFrameMs) + " ms/frame vs "
				+ JsonNumberValue(CpuPerFrameMs) + " ms of CPU task work"));
		}
		else if (UploadPerFrameB > 8.0 * 1024.0 * 1024.0 || EvictedPages > 0u || LostPages > 0u
			|| Overflow > 0u)
		{
			Bottleneck = "upload_churn";
			Reasons.push_back(JsonStringValue(
				"uploadedBytes/frame=" + JsonNumberValue(UploadPerFrameB / 1024.0) + " KiB, evictedPages="
				+ JsonUintValue(EvictedPages) + ", lostPages=" + JsonUintValue(LostPages)
				+ ", overflow=" + JsonUintValue(Overflow)));
		}
		else if (CpuPerFrameMs > SyncPerFrameMs && CpuPerFrameMs > GpuPerFrameMs)
		{
			Bottleneck = "cpu_bound";
			Reasons.push_back(JsonStringValue(
				"CPU task work " + JsonNumberValue(CpuPerFrameMs) + " ms/frame dominates GPU "
				+ JsonNumberValue(GpuPerFrameMs) + " ms and sync " + JsonNumberValue(SyncPerFrameMs) + " ms"));
		}
		else
		{
			Bottleneck = "balanced";
			Reasons.push_back(JsonStringValue(
				"CPU " + JsonNumberValue(CpuPerFrameMs) + " ms, GPU " + JsonNumberValue(GpuPerFrameMs)
				+ " ms, sync " + JsonNumberValue(SyncPerFrameMs) + " ms per frame are within noise"));
		}
		if (SpikeCount != 0u)
		{
			Reasons.push_back(JsonStringValue(JsonUintValue(SpikeCount) + " frame(s) exceeded "
				+ JsonNumberValue(SpikeLimit) + " ms"));
		}
		if (GpuFrameCount == 0u)
		{
			Reasons.push_back(JsonStringValue(
				"no GPU timings were published (device without timestamp queries, or a CPU-only host)"));
		}

		return JsonObject({
			{ "bottleneck", JsonStringValue(Bottleneck) },
			{ "reasons", JsonArray(Reasons) },
			{ "frameStats", FrameStats },
			{ "cpuHotspots", BuildHotspots(CpuByName, TaskMs) },
			{ "gpuHotspots", BuildHotspots(GpuByName, GpuTotalMs) },
			{ "criticalPath", CriticalPath },
			{ "parallelism", Parallelism },
			{ "diagAnomalies", DiagAnomalies },
			{ "gpuDrivenSummary", GpuDrivenSummary },
			{ "memoryDelta", MemoryDelta },
		});
	}

	/// @brief The complete `perf_bundle.json`: the CPU trace + the per-frame correlation tables +
	///        the analysis summary (the document `Tools/MahoPerfAgent` consumes).
	[[nodiscard]] std::string BuildBundleJson(std::uint32_t TopK) const
	{
		const std::string Summary = BuildSummaryJson(TopK);

		FTaskTrace&                        Trace = GetTaskTrace();
		std::vector<FTaskTraceSpanRecord>  Spans;
		std::vector<FTaskTraceNodeRecord>  Nodes;
		std::vector<FTaskTraceEdgeRecord>  Edges;
		std::vector<FTaskTraceFrameRecord> Frames;
		Trace.CopySpanRecords(Spans);
		Trace.CopyNodeRecords(Nodes);
		Trace.CopyEdgeRecords(Edges);
		Trace.CopyFrameRecords(Frames);

		std::vector<std::string> FrameItems;
		FrameItems.reserve(Frames.size());
		for (const FTaskTraceFrameRecord& Frame : Frames)
		{
			FrameItems.push_back(JsonObject({
				{ "frame", JsonUintValue(Frame.Frame) },
				{ "startUs", JsonIntValue(Frame.StartUs) },
				{ "endUs", JsonIntValue(Frame.EndUs) },
				{ "durationUs", JsonIntValue((std::max)(std::int64_t{ 0 }, Frame.EndUs - Frame.StartUs)) },
			}));
		}

		std::vector<std::string> NodeItems;
		NodeItems.reserve(Nodes.size());
		for (const FTaskTraceNodeRecord& Node : Nodes)
		{
			NodeItems.push_back(JsonObject({
				{ "id", JsonUintValue(Node.Id) },
				{ "frame", JsonUintValue(Node.Frame) },
				{ "name", JsonStringValue(Node.Name) },
			}));
		}

		std::vector<std::string> EdgeItems;
		EdgeItems.reserve(Edges.size());
		for (const FTaskTraceEdgeRecord& Edge : Edges)
		{
			EdgeItems.push_back(JsonObject({
				{ "from", JsonUintValue(Edge.FromId) },
				{ "to", JsonUintValue(Edge.ToId) },
			}));
		}

		std::vector<std::string> SpanItems;
		SpanItems.reserve(Spans.size());
		for (const FTaskTraceSpanRecord& Span : Spans)
		{
			SpanItems.push_back(JsonObject({
				{ "id", JsonUintValue(Span.Id) },
				{ "frame", JsonUintValue(Span.Frame) },
				{ "name", JsonStringValue(Span.Name) },
				{ "cat", JsonStringValue(ToTraceSpanCategoryName(Span.Category)) },
				{ "tid", JsonUintValue(Span.ThreadSlot) },
				{ "ts", JsonIntValue(Span.StartUs) },
				{ "dur", JsonIntValue(Span.DurationUs) },
			}));
		}

		std::vector<std::string> GpuFrames;
		std::vector<std::string> DiagFrames;
		std::vector<std::string> DrivenFrames;
		std::vector<std::string> MemoryFrames;
		for (const FSample& Sample : Samples)
		{
			if (Sample.bHasGpu)
			{
				std::vector<std::string> Passes;
				double                   TotalMs = 0.0;
				for (const FRDGPassGpuTiming& Timing : Sample.GpuTimings)
				{
					Passes.push_back(JsonObject({
						{ "name", JsonStringValue(Timing.PassName) },
						{ "durationMs", JsonNumberValue(Timing.DurationMs) },
					}));
					TotalMs += Timing.DurationMs;
				}
				GpuFrames.push_back(JsonObject({
					{ "frame", JsonUintValue(Sample.Frame) },
					{ "gpuFrame", JsonUintValue(Sample.GpuFrame) },
					{ "passes", JsonArray(Passes) },
					{ "totalMs", JsonNumberValue(TotalMs) },
				}));
			}
			if (Sample.bHasDiag)
			{
				std::string Counters = "{";
				for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
				{
					if (Index != 0u)
					{
						Counters.push_back(',');
					}
					AppendJsonString(Counters,
						ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index)));
					Counters.push_back(':');
					Counters += JsonUintValue(Sample.DiagDeltas[Index]);
				}
				Counters.push_back('}');
				DiagFrames.push_back(JsonObject({
					{ "frame", JsonUintValue(Sample.Frame) },
					{ "counters", Counters },
				}));
			}
			if (Sample.bHasDriven)
			{
				DrivenFrames.push_back(JsonObject({
					{ "frame", JsonUintValue(Sample.Frame) },
					{ "instances", JsonUintValue(Sample.Instances) },
					{ "visible", JsonUintValue(Sample.Visible) },
					{ "scattered", JsonUintValue(Sample.Scattered) },
					{ "drawCalls", JsonUintValue(Sample.DrawCalls) },
					{ "uploadedBytes", JsonUintValue(Sample.UploadedBytes) },
				}));
			}
			if (Sample.bHasMemory)
			{
				std::vector<std::string> Tags;
				for (const FTagSample& Tag : Sample.TopTags)
				{
					Tags.push_back(JsonObject({
						{ "tag", JsonStringValue(Tag.Tag) },
						{ "currentBytes", JsonUintValue(Tag.CurrentBytes) },
					}));
				}
				MemoryFrames.push_back(JsonObject({
					{ "frame", JsonUintValue(Sample.Frame) },
					{ "currentBytes", JsonUintValue(Sample.CurrentBytes) },
					{ "peakBytes", JsonUintValue(Sample.PeakBytes) },
					{ "allocCount", JsonUintValue(Sample.AllocCount) },
					{ "tags", JsonArray(Tags) },
				}));
			}
		}

		return JsonObject({
			{ "schemaVersion", JsonUintValue(1) },
			{ "bundleType", JsonStringValue("maho.perf_bundle") },
			{ "status", JsonStringValue(PhaseText()) },
			{ "capture", JsonObject({
				{ "targetFrames", JsonUintValue(Options.Frames) },
				{ "warmupFrames", JsonUintValue(Options.WarmupFrames) },
				{ "capturedFrames", JsonUintValue(CapturedFrames()) },
				{ "truncated", JsonBoolValue(Trace.GetCaptureStatus().bTruncated) },
			}) },
			{ "frames", JsonArray(FrameItems) },
			{ "nodes", JsonArray(NodeItems) },
			{ "edges", JsonArray(EdgeItems) },
			{ "spans", JsonArray(SpanItems) },
			{ "gpuFrames", JsonArray(GpuFrames) },
			{ "diagDeltas", JsonArray(DiagFrames) },
			{ "gpuDriven", JsonArray(DrivenFrames) },
			{ "memory", JsonArray(MemoryFrames) },
			{ "analysis", Summary },
		});
	}

	[[nodiscard]] bool WriteBundle(std::string_view Path, std::uint32_t TopK) const
	{
		return WriteTextFile(Path, BuildBundleJson(TopK));
	}

	[[nodiscard]] bool WriteChromeTrace(std::string_view Path) const
	{
		return WriteTextFile(Path, GetTaskTrace().ExportChromeTraceJson());
	}

private:
	void AutoWrite()
	{
		if (bWrittenOut || Options.OutputPath.empty())
		{
			return;
		}
		const std::uint32_t TopK = Options.TopK == 0u ? 10u : Options.TopK;
		bWrittenOut = WriteBundle(Options.OutputPath, TopK);
	}

	FOptions                      Options;
	bool                          bCapturing        = false;
	bool                          bCompleted        = false;
	bool                          bWrittenOut       = false;
	std::vector<FSample>          Samples;
	bool                          bHasLastDiag      = false;
	std::array<std::uint64_t, KDiagCounterTypeCount> LastDiag{};
	bool                          bHasLastUploaded  = false;
	std::uint64_t                 LastUploadedBytes = 0;
	std::uint64_t                 LastGpuFrame      = 0;
};

/// @brief The process-wide collector of this DLL (the pump and the request handler share exactly one).
[[nodiscard]] inline FCollector& Collector()
{
	static FCollector Instance;
	return Instance;
}

} // namespace Maho::AgentBus::Perf
