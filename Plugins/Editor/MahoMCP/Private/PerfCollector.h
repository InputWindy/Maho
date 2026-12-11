/// @file
/// @brief The MCP-side performance WINDOW collector and the deterministic hotspot analyzer of
///        `MahoMCP.dll` (`Private/`, header-only, zero third-party dependency).
///
/// Why this exists: `FTaskTrace`, `FRDGPassGpuTiming`, `IDiagService`, `FGPUDrivenFrameStats` and
/// `FMemorySnapshot` are five independent observables. An agent that wants ONE answer ("why is this
/// frame slow?") needs them correlated per frame, over a bounded window, at the frame safety point --
/// which is exactly what this file does:
///
///   1. **Bounded, non-blocking capture.** `Start()` opens an `FTaskTrace` capture window
///      (`warmupFrames` skipped, `frames` recorded, hard caps on spans / nodes / edges) and remembers the
///      baseline counters. `SampleFrame(Frame)` is then called once per frame by
///      `IMCPService::PumpRequests` (the frame safety point) -- it NEVER blocks, never waits for the GPU
///      and never calls `vkDeviceWaitIdle`.
///   2. **Per-frame correlation.** Every sample carries that frame's GPU pass timings (deduplicated by
///      `FRDGPassGpuTiming::FrameNumber`, because the readback lags one ring cycle), the `IDiagService`
///      counter DELTA, the `FGPUDrivenFrameStats` delta and the `FMemorySnapshot` totals.
///   3. **Deterministic analysis.** `BuildSummaryJson()` turns the window into the structured hotspot
///      report an agent consumes (`bottleneck` + `reasons`, `frameStats`, `cpuHotspots`, `gpuHotspots`,
///      `criticalPath`, `parallelism`, `diagAnomalies`, `gpuDrivenSummary`, `memoryDelta`), computed from
///      the SAME data the exported `perf_bundle.json` contains -- so the compact answer and the raw
///      bundle can never disagree.
///
/// Every service is reached through `Maho::GetService<T>()` at call time; `Diag` / `GPUDriven` / `Render`
/// are header-only include paths (`*.Interfaces`), never an import library, so
/// `dumpbin /DEPENDENTS MahoMCP.dll` stays `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
#pragma once

#include "MiniJson.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskTrace.h>
#include <Diag/IDiag.h>
#include <GPUDriven/IGPUDriven.h>
#include <MahoMCP/IMCP.h>
#include <Render/IRender.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MCPDetail
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Bounds (every one of them is a memory promise, not a style preference)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Hard cap on one capture window's frames (`perf.capture_window` clamps to it).
inline constexpr std::uint32_t KPerfMaxFrames = 240;

/// @brief Hard cap on `warmupFrames + frames` when the tool drives the frames ITSELF (blocking form).
inline constexpr std::uint32_t KPerfMaxSynchronousFrames = 120;

/// @brief How many memory tags one sample keeps (the top-N by current bytes; a full table is huge).
inline constexpr std::size_t KPerfMemoryTagCount = 8;

/// @brief How many Top-K entries a hotspot table returns when the caller asks for "everything".
inline constexpr std::uint32_t KPerfMaxTopK = 50;

/// @brief A frame whose duration exceeds `max(16.67 ms, p50 * 1.5)` is reported as a spike.
inline constexpr double KPerfSpikeFloorMs  = 16.6667;
inline constexpr double KPerfSpikeFactor   = 1.5;

/// @brief `std::filesystem::path` from a UTF-8 view (the same non-UTF-8 fallback the engine uses).
[[nodiscard]] inline std::filesystem::path PerfPathFromUtf8(std::string_view Text)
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

/// @brief Writes `Text` to `Path` (creating the parent directory when it is missing).
[[nodiscard]] inline bool WritePerfFile(std::string_view Path, std::string_view Text)
{
	if (Path.empty())
	{
		return false;
	}
	const std::filesystem::path Target = PerfPathFromUtf8(Path);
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

/// @brief Linear-interpolated percentile of an ASCENDING-sorted vector (`0.0` for an empty one).
[[nodiscard]] inline double PerfPercentile(const std::vector<double>& Sorted, double Percent)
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The per-frame sample
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One memory tag's current bytes (the Top-N table of one sample).
struct FPerfTagSample
{
	std::string   Tag;
	std::uint64_t CurrentBytes = 0;
};

/// @brief Everything the window knows about ONE frame, gathered at the frame safety point.
struct FPerfFrameSample
{
	std::uint64_t Frame = 0;

	/// @brief Timestamp (microseconds, `FTaskTrace` epoch) of the sample itself: the frame cadence
	///        fallback for a host that never publishes `NotifyFrameEnd`.
	std::int64_t SampleUs = 0;

	bool                           bHasGpu   = false;
	std::uint64_t                  GpuFrame  = 0;
	std::vector<FRDGPassGpuTiming> GpuTimings;

	bool                                             bHasDiag = false;
	std::array<std::uint64_t, KDiagCounterTypeCount> DiagDeltas{};

	bool          bHasDriven     = false;
	std::uint32_t Instances      = 0;
	std::uint32_t Visible        = 0;
	std::uint32_t Scattered      = 0;
	std::uint32_t DrawCalls      = 0;
	std::uint64_t UploadedBytes  = 0; ///< delta over the window's previous sample

	bool          bHasMemory   = false;
	std::uint64_t CurrentBytes = 0;
	std::uint64_t PeakBytes    = 0;
	std::uint64_t AllocCount   = 0;
	std::vector<FPerfTagSample> TopTags;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The collector
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The MCP performance window: bounded capture, per-frame sampling, deterministic analysis.
///
/// Threading contract: `Start` / `SampleFrame` / `Stop` / `Reset` / the `Build*Json` methods are all
/// called from the frame thread (the MCP tools run at the frame safety point), so the class needs no
/// lock of its own. The service probes inside are all thread safe by their own contracts.
class FMcpPerfCollector
{
public:
	/// @brief One window request (`perf.capture_window` arguments, already clamped by the tool).
	struct FOptions
	{
		std::uint32_t Frames          = 30;
		std::uint32_t WarmupFrames    = 2;
		std::uint32_t TopK            = 10;
		bool          bIncludeRawTrace = false;
		std::string   OutputPath;
	};

	/// @brief Opens a window: resets every buffer, starts the bounded `FTaskTrace` capture.
	void Start(const FOptions& InOptions)
	{
		Options     = InOptions;
		bCapturing  = true;
		bCompleted  = false;
		bWrittenOut = false;
		Samples.clear();
		Samples.reserve(static_cast<std::size_t>(Options.Frames));
		bHasLastDiag      = false;
		bHasLastUploaded  = false;
		LastUploadedBytes = 0;
		LastDiag.fill(0);

		FTaskTraceCaptureConfig Config;
		Config.MaxFrames    = Options.Frames;
		Config.WarmupFrames = Options.WarmupFrames;
		Config.MaxSpans     = 262144;
		Config.MaxNodes     = 65536;
		Config.MaxEdges     = 131072;
		GetTaskTrace().BeginCaptureWindow(Config);
	}

	/// @brief The `perf.reset` tool: stop the window and throw every buffer away.
	void Reset()
	{
		GetTaskTrace().StopCaptureWindow();
		GetTaskTrace().Clear();
		Samples.clear();
		Options      = FOptions{};
		bCapturing   = false;
		bCompleted   = false;
		bWrittenOut  = false;
		bHasLastDiag = false;
		bHasLastUploaded = false;
		LastUploadedBytes = 0;
		LastDiag.fill(0);
	}

	/// @brief Stops recording (the window keeps its samples, so `perf.get_report` still works).
	void Stop()
	{
		if (!bCapturing)
		{
			return;
		}
		bCapturing = false;
		bCompleted = true;
		GetTaskTrace().StopCaptureWindow();
		AutoWriteIfRequested();
	}

	/// @brief Samples ONE frame. Must be called once per frame at the frame safety point.
	///
	/// A no-op while idle, while the window is still in its warmup, or once the frame budget is met.
	void SampleFrame(std::uint64_t Frame)
	{
		if (!bCapturing)
		{
			return;
		}
		if (Samples.size() >= static_cast<std::size_t>(Options.Frames))
		{
			Stop();
			return;
		}
		if (!Samples.empty() && Samples.back().Frame == Frame)
		{
			return; // one sample per frame, even if the pump runs twice for it
		}

		FTaskTrace&                  Trace  = GetTaskTrace();
		const FTaskTraceCaptureStatus Status = Trace.GetCaptureStatus();
		if (!Status.bActive && !Status.bCompleted)
		{
			return; // still warming up: this frame is deliberately not part of the profile
		}

		FPerfFrameSample Sample;
		Sample.Frame    = Frame;
		Sample.SampleUs = FTaskTrace::NowMicros();

		// ── GPU passes: deduplicated by the frame the timestamps were SUBMITTED for ─────────────────
		if (IRenderService* Render = GetRenderService())
		{
			std::vector<FRDGPassGpuTiming> Timings;
			if (Render->GetLastFrameGpuTimings(Timings) && !Timings.empty())
			{
				const std::uint64_t GpuFrame = Timings.front().FrameNumber;
				const bool bAlreadySampled = (GpuFrame != 0)
					&& (GpuFrame == LastGpuFrame || (!Samples.empty() && Samples.back().GpuFrame == GpuFrame));
				if (!bAlreadySampled)
				{
					Sample.bHasGpu   = true;
					Sample.GpuFrame  = GpuFrame;
					Sample.GpuTimings = std::move(Timings);
					LastGpuFrame      = GpuFrame;
				}
			}
		}

		// ── `IDiagService`: the whole counter table, reduced to ONE row and differenced ──────────────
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
			LastDiag    = Totals;
			bHasLastDiag = true;
		}

		// ── GPU-Driven pipeline counters ────────────────────────────────────────────────────────────
		if (IGPUDrivenService* Driven = GetGPUDriven())
		{
			const FGPUDrivenFrameStats Stats        = Driven->GetLastFrameStats();
			const std::uint64_t        UploadedNow  = Driven->GetUploadedBytesTotal();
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

		// ── `FMemory::CaptureSnapshot()`: totals plus the Top-N tags ────────────────────────────────
		{
			const FMemorySnapshot Snapshot = FMemory::CaptureSnapshot();
			Sample.bHasMemory   = true;
			Sample.CurrentBytes = Snapshot.TotalCurrentBytes;
			Sample.PeakBytes    = Snapshot.TotalPeakBytes;
			Sample.AllocCount   = Snapshot.TotalAllocCount;

			std::vector<FPerfTagSample> Tags;
			Tags.reserve(Snapshot.Tags.size());
			for (std::size_t Index = 0; Index < Snapshot.Tags.size(); ++Index)
			{
				const FMemoryTagStats& Stats = Snapshot.Tags[Index];
				if (Stats.CurrentBytes == 0u)
				{
					continue;
				}
				Tags.push_back(FPerfTagSample{
					FMemory::GetTagName(static_cast<EMemoryTag>(Index)), Stats.CurrentBytes });
			}
			std::sort(Tags.begin(), Tags.end(),
				[](const FPerfTagSample& Left, const FPerfTagSample& Right)
				{ return Left.CurrentBytes > Right.CurrentBytes; });
			if (Tags.size() > KPerfMemoryTagCount)
			{
				Tags.resize(KPerfMemoryTagCount);
			}
			Sample.TopTags = std::move(Tags);
		}

		Samples.push_back(std::move(Sample));

		if (Samples.size() >= static_cast<std::size_t>(Options.Frames))
		{
			// The window is full: close it and (when a path was given) write the bundle immediately, so a
			// fire-and-forget capture still leaves its `perf_bundle.json` on disk.
			Stop();
		}
	}

	[[nodiscard]] bool          IsCapturing() const noexcept { return bCapturing; }
	[[nodiscard]] bool          IsCompleted() const noexcept { return bCompleted; }
	[[nodiscard]] std::uint32_t CapturedFrames() const noexcept
	{
		return static_cast<std::uint32_t>(Samples.size());
	}
	[[nodiscard]] std::uint32_t TargetFrames() const noexcept { return Options.Frames; }
	[[nodiscard]] std::uint32_t WarmupFrames() const noexcept { return Options.WarmupFrames; }
	[[nodiscard]] const std::string& OutputPath() const noexcept { return Options.OutputPath; }
	[[nodiscard]] const std::vector<FPerfFrameSample>& GetSamples() const noexcept { return Samples; }

	/// @brief `"idle"` / `"capturing"` / `"completed"` (the string every reply carries).
	[[nodiscard]] std::string PhaseText() const
	{
		if (bCapturing)
		{
			return "capturing";
		}
		return bCompleted ? "completed" : "idle";
	}

	/// @brief The compact status object every reply starts with.
	[[nodiscard]] FJsonValue BuildStatusJson() const
	{
		const FTaskTraceCaptureStatus TraceStatus = GetTaskTrace().GetCaptureStatus();
		FJsonValue                    Result      = FJsonValue::Object();
		Result.Set("status", FJsonValue::String(PhaseText()));
		Result.Set("capturing", FJsonValue::Bool(bCapturing));
		Result.Set("completed", FJsonValue::Bool(bCompleted));
		Result.Set("capturedFrames", FJsonValue::Integer(CapturedFrames()));
		Result.Set("targetFrames", FJsonValue::Integer(Options.Frames));
		Result.Set("warmupFrames", FJsonValue::Integer(Options.WarmupFrames));
		Result.Set("spanCount", FJsonValue::Integer(static_cast<std::int64_t>(TraceStatus.SpanCount)));
		Result.Set("nodeCount", FJsonValue::Integer(static_cast<std::int64_t>(TraceStatus.NodeCount)));
		Result.Set("edgeCount", FJsonValue::Integer(static_cast<std::int64_t>(TraceStatus.EdgeCount)));
		Result.Set("truncated", FJsonValue::Bool(TraceStatus.bTruncated));
		Result.Set("startFrame", FJsonValue::Integer(static_cast<std::int64_t>(TraceStatus.StartFrame)));
		Result.Set("endFrame", FJsonValue::Integer(static_cast<std::int64_t>(TraceStatus.EndFrame)));
		if (!Options.OutputPath.empty())
		{
			Result.Set("outputPath", FJsonValue::String(Options.OutputPath));
			Result.Set("bundleWritten", FJsonValue::Bool(bWrittenOut));
		}
		return Result;
	}

	// ── The analysis ─────────────────────────────────────────────────────────────────────────────

	/// @brief The structured hotspot summary (`bottleneck`, hotspots, critical path, saturation, ...).
	[[nodiscard]] FJsonValue BuildSummaryJson(std::uint32_t TopK) const
	{
		const std::uint32_t Limit = (std::max)(1u, (std::min)(TopK, KPerfMaxTopK));

		FJsonValue Bundle;
		std::string ParseError;
		if (!ParseJson(GetTaskTrace().ExportPerfBundleJson(), Bundle, ParseError))
		{
			Bundle = FJsonValue::Object();
		}

		const FJsonValue* FramesArray = Bundle.Find("frames");
		const FJsonValue* SpansArray  = Bundle.Find("spans");
		const FJsonValue* NodesArray  = Bundle.Find("nodes");
		const FJsonValue* EdgesArray  = Bundle.Find("edges");

		// ── 1) frame durations ─────────────────────────────────────────────────────────────────────
		std::vector<double>                     FrameMs;
		std::vector<std::uint64_t>              FrameNumbers;
		std::vector<double>                     FrameSorted;
		if (FramesArray != nullptr && FramesArray->IsArray())
		{
			for (const FJsonValue& Entry : FramesArray->Items)
			{
				const FJsonValue* Number = Entry.Find("frame");
				const FJsonValue* Dur    = Entry.Find("durationUs");
				if (Number == nullptr || Dur == nullptr || !Dur->IsNumber())
				{
					continue;
				}
				const double DurationUs = static_cast<double>(Dur->AsInt(0));
				if (!(DurationUs > 0.0))
				{
					continue; // a start-only host records a boundary but no end: not a measurement
				}
				FrameNumbers.push_back(static_cast<std::uint64_t>((std::max)(std::int64_t{ 0 }, Number->AsInt())));
				FrameMs.push_back(DurationUs / 1000.0);
			}
		}
		if (FrameMs.empty())
		{
			// Fallback: the delta between two consecutive samples IS the frame cadence of a host that
			// drives its own loop and never publishes `NotifyFrameEnd`.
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

		double TotalFrameMs = 0.0;
		double MaxFrameMs   = 0.0;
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
		FrameSorted = FrameMs;
		std::sort(FrameSorted.begin(), FrameSorted.end());

		const double AvgFrameMs = FrameMs.empty() ? 0.0 : TotalFrameMs / static_cast<double>(FrameMs.size());
		const double P50Ms      = PerfPercentile(FrameSorted, 0.50);
		const double P95Ms      = PerfPercentile(FrameSorted, 0.95);
		const double P99Ms      = PerfPercentile(FrameSorted, 0.99);
		const double SpikeLimit = (std::max)(KPerfSpikeFloorMs, P50Ms * KPerfSpikeFactor);

		FJsonValue Spikes = FJsonValue::Array();
		std::uint32_t SpikeCount = 0;
		for (std::size_t Index = 0; Index < FrameMs.size(); ++Index)
		{
			if (FrameMs[Index] <= SpikeLimit)
			{
				continue;
			}
			++SpikeCount;
			if (Spikes.GetSize() < 24u)
			{
				FJsonValue Spike = FJsonValue::Object();
				Spike.Set("frame", FJsonValue::Integer(static_cast<std::int64_t>(FrameNumbers[Index])));
				Spike.Set("ms", FJsonValue::Number(FrameMs[Index]));
				Spikes.Push(std::move(Spike));
			}
		}

		FJsonValue FrameStats = FJsonValue::Object();
		FrameStats.Set("frameCount", FJsonValue::Integer(static_cast<std::int64_t>(FrameMs.size())));
		FrameStats.Set("avgMs", FJsonValue::Number(AvgFrameMs));
		FrameStats.Set("p50Ms", FJsonValue::Number(P50Ms));
		FrameStats.Set("p95Ms", FJsonValue::Number(P95Ms));
		FrameStats.Set("p99Ms", FJsonValue::Number(P99Ms));
		FrameStats.Set("maxMs", FJsonValue::Number(MaxFrameMs));
		FrameStats.Set("spikeFrameCount", FJsonValue::Integer(static_cast<std::int64_t>(SpikeCount)));
		FrameStats.Set("spikeFrames", std::move(Spikes));

		// ── 2) CPU spans: per-name aggregation and the category totals ─────────────────────────────
		struct FHotspot
		{
			std::string             Name;
			std::uint64_t           Count     = 0;
			double                  TotalMs   = 0.0;
			double                  MaxMs     = 0.0;
			std::vector<double>     Durations;
		};

		std::map<std::string, FHotspot> CpuByName;
		std::map<std::string, FHotspot> GpuByName;
		double                          TaskMs = 0.0;
		double                          WaitMs = 0.0;
		double                          RhiSyncMs = 0.0;
		double                          FrameScopeMs = 0.0;
		std::uint64_t                   TaskSpanCount = 0;

		if (SpansArray != nullptr && SpansArray->IsArray())
		{
			for (const FJsonValue& Span : SpansArray->Items)
			{
				const FJsonValue* Name   = Span.Find("name");
				const FJsonValue* Cat    = Span.Find("cat");
				const FJsonValue* Dur    = Span.Find("dur");
				if (Name == nullptr || Dur == nullptr || !Name->IsString() || !Dur->IsNumber())
				{
					continue;
				}
				const double DurationMs = static_cast<double>((std::max)(std::int64_t{ 0 }, Dur->AsInt(0))) / 1000.0;
				const std::string_view Category = (Cat != nullptr && Cat->IsString()) ? Cat->Text : std::string_view("task");

				if (Category == "task")
				{
					TaskMs += DurationMs;
					++TaskSpanCount;
				}
				else if (Category == "wait")
				{
					WaitMs += DurationMs;
				}
				else if (Category == "rhi_sync")
				{
					RhiSyncMs += DurationMs;
				}
				else if (Category == "frame")
				{
					FrameScopeMs += DurationMs;
				}

				if (Category == "gpu")
				{
					continue; // a GPU pass has no CPU span of its own (it is measured by the query pool)
				}

				FHotspot& Entry = CpuByName[std::string(Name->Text)];
				Entry.Name      = std::string(Name->Text);
				++Entry.Count;
				Entry.TotalMs += DurationMs;
				Entry.MaxMs    = (std::max)(Entry.MaxMs, DurationMs);
				Entry.Durations.push_back(DurationMs);
			}
		}

		// ── 3) GPU passes: per-name aggregation from the per-frame samples ─────────────────────────
		double        GpuTotalMs = 0.0;
		std::uint32_t GpuFrameCount = 0;
		for (const FPerfFrameSample& Sample : Samples)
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

		const auto BuildHotspotArray = [Limit](std::map<std::string, FHotspot>& Table,
			double GrandTotalMs) -> FJsonValue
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

			FJsonValue Array = FJsonValue::Array();
			for (const FHotspot* Entry : Ordered)
			{
				std::vector<double> Sorted = Entry->Durations;
				std::sort(Sorted.begin(), Sorted.end());
				FJsonValue Item = FJsonValue::Object();
				Item.Set("name", FJsonValue::String(Entry->Name));
				Item.Set("count", FJsonValue::Integer(static_cast<std::int64_t>(Entry->Count)));
				Item.Set("totalMs", FJsonValue::Number(Entry->TotalMs));
				Item.Set("avgMs", FJsonValue::Number(
					Entry->Count == 0u ? 0.0 : Entry->TotalMs / static_cast<double>(Entry->Count)));
				Item.Set("p95Ms", FJsonValue::Number(PerfPercentile(Sorted, 0.95)));
				Item.Set("maxMs", FJsonValue::Number(Entry->MaxMs));
				Item.Set("sharePct", FJsonValue::Number(
					GrandTotalMs > 0.0 ? (Entry->TotalMs / GrandTotalMs) * 100.0 : 0.0));
				Array.Push(std::move(Item));
			}
			return Array;
		};

		// ── 4) critical path of the slowest measured frame ────────────────────────────────────────
		FJsonValue CriticalPath = FJsonValue::Object();
		{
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
				std::string   Name;
				std::int64_t  StartUs = 0;
				std::int64_t  EndUs   = 0;
			};
			std::map<std::uint64_t, FNodeInfo> NodeById;
			if (SpansArray != nullptr && SpansArray->IsArray())
			{
				for (const FJsonValue& Span : SpansArray->Items)
				{
					const FJsonValue* FrameValue = Span.Find("frame");
					const FJsonValue* Id         = Span.Find("id");
					const FJsonValue* Name       = Span.Find("name");
					const FJsonValue* Ts         = Span.Find("ts");
					const FJsonValue* Dur        = Span.Find("dur");
					if (FrameValue == nullptr || Id == nullptr || Name == nullptr || Ts == nullptr
						|| Dur == nullptr || !Name->IsString())
					{
						continue;
					}
					if (static_cast<std::uint64_t>((std::max)(std::int64_t{ 0 }, FrameValue->AsInt())) != TargetFrame)
					{
						continue;
					}
					const std::uint64_t NodeId = static_cast<std::uint64_t>((std::max)(std::int64_t{ 0 }, Id->AsInt()));
					if (NodeId == 0)
					{
						continue; // a `RecordScope` span has no DAG node: it cannot be on the critical path
					}
					FNodeInfo Info;
					Info.Name    = std::string(Name->Text);
					Info.StartUs = Ts->AsInt();
					Info.EndUs   = Info.StartUs + (std::max)(std::int64_t{ 0 }, Dur->AsInt());
					NodeById[NodeId] = std::move(Info);
				}
				(void)NodesArray;
			}

			std::map<std::uint64_t, std::vector<std::uint64_t>> Preds;
			std::map<std::uint64_t, std::vector<std::uint64_t>> Succs;
			if (EdgesArray != nullptr && EdgesArray->IsArray())
			{
				for (const FJsonValue& Edge : EdgesArray->Items)
				{
					const FJsonValue* From = Edge.Find("from");
					const FJsonValue* To   = Edge.Find("to");
					if (From == nullptr || To == nullptr)
					{
						continue;
					}
					const std::uint64_t FromId = static_cast<std::uint64_t>((std::max)(std::int64_t{ 0 }, From->AsInt()));
					const std::uint64_t ToId   = static_cast<std::uint64_t>((std::max)(std::int64_t{ 0 }, To->AsInt()));
					if (NodeById.find(FromId) == NodeById.end() || NodeById.find(ToId) == NodeById.end())
					{
						continue; // an edge whose endpoint belongs to another frame
					}
					Succs[FromId].push_back(ToId);
					Preds[ToId].push_back(FromId);
				}
			}

			// Kahn's algorithm: the DAG is small (one frame's tasks), so an O(V + E) sweep is enough and
			// the longest path falls out of the same pass (dp[Node] = its own duration + the best pred).
			std::map<std::uint64_t, std::int64_t> Best;
			std::map<std::uint64_t, std::uint64_t> BestPred;
			std::map<std::uint64_t, std::size_t>   InDegree;
			for (const auto& Pair : NodeById)
			{
				InDegree[Pair.first] = Preds.count(Pair.first) != 0 ? Preds[Pair.first].size() : 0u;
				Best[Pair.first]     = 0;
				BestPred[Pair.first] = 0;
			}

			std::vector<std::uint64_t> Ready;
			for (const auto& Pair : InDegree)
			{
				if (Pair.second == 0u)
				{
					Ready.push_back(Pair.first);
				}
			}
			std::map<std::uint64_t, std::int64_t> Cost;
			std::size_t                           Guard = NodeById.size() + 1u;
			std::uint64_t                         BestNode = 0;
			std::int64_t                          BestCost = 0;
			while (!Ready.empty() && Guard > 0u)
			{
				--Guard;
				const std::uint64_t NodeId = Ready.back();
				Ready.pop_back();

				const FNodeInfo& Info = NodeById[NodeId];
				const std::int64_t Own = Info.EndUs - Info.StartUs;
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

			// Reconstruct the chain (backwards from the best end node) and measure the largest dispatch
			// bubble on it: the gap between a node's start and the end of every one of its predecessors.
			FJsonValue PathNodes = FJsonValue::Array();
			std::int64_t PathStartUs = 0;
			std::int64_t PathEndUs   = 0;
			std::int64_t WaitGapUs   = 0;
			std::size_t  PathLength  = 0;
			std::uint64_t Cursor     = BestNode;
			std::vector<std::uint64_t> Chain;
			while (Cursor != 0 && Chain.size() < NodeById.size() + 1u)
			{
				Chain.push_back(Cursor);
				Cursor = BestPred[Cursor];
			}
			std::reverse(Chain.begin(), Chain.end());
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

				FJsonValue Node = FJsonValue::Object();
				Node.Set("id", FJsonValue::Integer(static_cast<std::int64_t>(Chain[Index])));
				Node.Set("name", FJsonValue::String(Info.Name));
				Node.Set("startUs", FJsonValue::Integer(Info.StartUs));
				Node.Set("durationMs", FJsonValue::Number(static_cast<double>(Info.EndUs - Info.StartUs) / 1000.0));
				PathNodes.Push(std::move(Node));
				++PathLength;
			}

			const double PathMs     = static_cast<double>((std::max)(std::int64_t{ 0 }, PathEndUs - PathStartUs)) / 1000.0;
			const double PathShare  = (MaxFrameMs > 0.0) ? (PathMs / MaxFrameMs) * 100.0 : 0.0;

			CriticalPath.Set("frame", FJsonValue::Integer(static_cast<std::int64_t>(TargetFrame)));
			CriticalPath.Set("frameMs", FJsonValue::Number(MaxFrameMs));
			CriticalPath.Set("nodeCount", FJsonValue::Integer(static_cast<std::int64_t>(PathLength)));
			CriticalPath.Set("totalMs", FJsonValue::Number(PathMs));
			CriticalPath.Set("sharePct", FJsonValue::Number(PathShare));
			CriticalPath.Set("waitGapUs", FJsonValue::Integer(WaitGapUs));
			CriticalPath.Set("nodes", std::move(PathNodes));
		}

		// ── 5) parallelism / sync saturation ──────────────────────────────────────────────────────
		const double WallMs = (TotalFrameMs > 0.0) ? TotalFrameMs : (AvgFrameMs * static_cast<double>((std::max)(FrameMs.size(), std::size_t{ 1 })));
		FJsonValue Parallelism = FJsonValue::Object();
		Parallelism.Set("avgConcurrency", FJsonValue::Number(WallMs > 0.0 ? TaskMs / WallMs : 0.0));
		Parallelism.Set("waitSharePct", FJsonValue::Number(WallMs > 0.0 ? (WaitMs / WallMs) * 100.0 : 0.0));
		Parallelism.Set("rhiSyncSharePct", FJsonValue::Number(WallMs > 0.0 ? (RhiSyncMs / WallMs) * 100.0 : 0.0));
		Parallelism.Set("frameScopePct", FJsonValue::Number(WallMs > 0.0 ? (FrameScopeMs / WallMs) * 100.0 : 0.0));
		Parallelism.Set("taskSpanCount", FJsonValue::Integer(static_cast<std::int64_t>(TaskSpanCount)));
		Parallelism.Set("gpuFrameCount", FJsonValue::Integer(static_cast<std::int64_t>(GpuFrameCount)));

		// ── 6) diag anomalies / GPU-Driven summary / memory delta ─────────────────────────────────
		std::array<std::uint64_t, KDiagCounterTypeCount> DiagTotals{};
		for (const FPerfFrameSample& Sample : Samples)
		{
			for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
			{
				DiagTotals[Index] += Sample.DiagDeltas[Index];
			}
		}
		FJsonValue DiagAnomalies = FJsonValue::Object();
		DiagAnomalies.Set("available", FJsonValue::Bool(GetDiagService() != nullptr));
		for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
		{
			DiagAnomalies.Set(ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index)),
				FJsonValue::Integer(static_cast<std::int64_t>(DiagTotals[Index])));
		}

		std::uint64_t DrivenInstances = 0;
		std::uint64_t DrivenVisible   = 0;
		std::uint64_t DrivenDrawCalls = 0;
		std::uint64_t DrivenUploaded  = 0;
		std::uint32_t PeakInstances   = 0;
		std::uint32_t DrivenSamples   = 0;
		for (const FPerfFrameSample& Sample : Samples)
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
		FJsonValue GpuDrivenSummary = FJsonValue::Object();
		GpuDrivenSummary.Set("available", FJsonValue::Bool(DrivenSamples != 0u));
		GpuDrivenSummary.Set("sampleCount", FJsonValue::Integer(static_cast<std::int64_t>(DrivenSamples)));
		GpuDrivenSummary.Set("avgInstances", FJsonValue::Number(
			DrivenSamples == 0u ? 0.0 : static_cast<double>(DrivenInstances) / DrivenSamples));
		GpuDrivenSummary.Set("peakInstances", FJsonValue::Integer(PeakInstances));
		GpuDrivenSummary.Set("avgVisible", FJsonValue::Number(
			DrivenSamples == 0u ? 0.0 : static_cast<double>(DrivenVisible) / DrivenSamples));
		GpuDrivenSummary.Set("avgDrawCalls", FJsonValue::Number(
			DrivenSamples == 0u ? 0.0 : static_cast<double>(DrivenDrawCalls) / DrivenSamples));
		GpuDrivenSummary.Set("culledRatio", FJsonValue::Number(
			DrivenInstances == 0u ? 0.0
								  : 1.0 - static_cast<double>(DrivenVisible) / static_cast<double>(DrivenInstances)));
		GpuDrivenSummary.Set("uploadedBytesTotal", FJsonValue::Integer(static_cast<std::int64_t>(DrivenUploaded)));

		FJsonValue MemoryDelta = FJsonValue::Object();
		{
			const FPerfFrameSample* First = nullptr;
			const FPerfFrameSample* Last  = nullptr;
			std::uint64_t           PeakBytes = 0;
			for (const FPerfFrameSample& Sample : Samples)
			{
				if (!Sample.bHasMemory)
				{
					continue;
				}
				if (First == nullptr)
				{
					First = &Sample;
				}
				Last = &Sample;
				PeakBytes = (std::max)(PeakBytes, Sample.PeakBytes);
			}
			const std::uint64_t FirstBytes = First != nullptr ? First->CurrentBytes : 0u;
			const std::uint64_t LastBytes  = Last != nullptr ? Last->CurrentBytes : 0u;
			MemoryDelta.Set("available", FJsonValue::Bool(First != nullptr));
			MemoryDelta.Set("startBytes", FJsonValue::Integer(static_cast<std::int64_t>(FirstBytes)));
			MemoryDelta.Set("endBytes", FJsonValue::Integer(static_cast<std::int64_t>(LastBytes)));
			MemoryDelta.Set("deltaCurrentBytes", FJsonValue::Integer(
				static_cast<std::int64_t>(LastBytes) - static_cast<std::int64_t>(FirstBytes)));
			MemoryDelta.Set("peakBytes", FJsonValue::Integer(static_cast<std::int64_t>(PeakBytes)));
			MemoryDelta.Set("allocCount", FJsonValue::Integer(
				static_cast<std::int64_t>(Last != nullptr ? Last->AllocCount : 0u)));

			// Top growing tags: the difference between the LAST and the FIRST sample of the window.
			std::vector<FPerfTagSample> Growth;
			if (First != nullptr && Last != nullptr && First != Last)
			{
				for (const FPerfTagSample& After : Last->TopTags)
				{
					std::uint64_t Before = 0;
					for (const FPerfTagSample& Prior : First->TopTags)
					{
						if (Prior.Tag == After.Tag)
						{
							Before = Prior.CurrentBytes;
							break;
						}
					}
					if (After.CurrentBytes > Before)
					{
						Growth.push_back(FPerfTagSample{ After.Tag, After.CurrentBytes - Before });
					}
				}
				std::sort(Growth.begin(), Growth.end(),
					[](const FPerfTagSample& Left, const FPerfTagSample& Right)
					{ return Left.CurrentBytes > Right.CurrentBytes; });
			}
			FJsonValue Growing = FJsonValue::Array();
			for (std::size_t Index = 0; Index < Growth.size() && Index < 8u; ++Index)
			{
				FJsonValue Item = FJsonValue::Object();
				Item.Set("tag", FJsonValue::String(Growth[Index].Tag));
				Item.Set("deltaBytes", FJsonValue::Integer(
					static_cast<std::int64_t>(Growth[Index].CurrentBytes)));
				Growing.Push(std::move(Item));
			}
			MemoryDelta.Set("topGrowingTags", std::move(Growing));
		}

		// ── 7) bottleneck classification (deterministic, quantified evidence only) ─────────────────
		const double FramesForAverage = static_cast<double>((std::max)(std::size_t{ 1 }, FrameMs.size()));
		const double CpuPerFrameMs    = TaskMs / FramesForAverage;
		const double GpuPerFrameMs    = (GpuFrameCount != 0u) ? GpuTotalMs / static_cast<double>(GpuFrameCount) : 0.0;
		const double SyncPerFrameMs   = (WaitMs + RhiSyncMs) / FramesForAverage;
		const double UploadPerFrameB  = DrivenSamples == 0u
			? 0.0
			: static_cast<double>(DrivenUploaded) / static_cast<double>(DrivenSamples);
		const std::uint64_t EvictedPages = DiagTotals[static_cast<std::size_t>(EDiagCounterType::EvictedPages)];
		const std::uint64_t LostPages    = DiagTotals[static_cast<std::size_t>(EDiagCounterType::LostPages)];
		const std::uint64_t Overflow     = DiagTotals[static_cast<std::size_t>(EDiagCounterType::Overflow)];

		std::string  Bottleneck = "unknown";
		FJsonValue   Reasons    = FJsonValue::Array();
		const auto   AddReason  = [&Reasons](std::string_view Text)
		{ Reasons.Push(FJsonValue::String(Text)); };

		const auto FormatDouble = [](double Value) -> std::string
		{
			char Buffer[64];
			std::snprintf(Buffer, sizeof(Buffer), "%.3f", Value);
			return std::string(Buffer);
		};

		if (FrameMs.empty())
		{
			Bottleneck = "unknown";
			AddReason("no frame duration was measured (the host published no frame boundary)");
		}
		else if (SyncPerFrameMs > AvgFrameMs * 0.30 && SyncPerFrameMs > GpuPerFrameMs)
		{
			Bottleneck = "sync_stall";
			AddReason("wait + rhi_sync = " + FormatDouble(SyncPerFrameMs) + " ms of a "
				+ FormatDouble(AvgFrameMs) + " ms frame (" + FormatDouble(
					AvgFrameMs > 0.0 ? (SyncPerFrameMs / AvgFrameMs) * 100.0 : 0.0) + "%): the CPU stalls on fences/waits");
		}
		else if (GpuPerFrameMs > CpuPerFrameMs * 1.2 && GpuPerFrameMs > AvgFrameMs * 0.35)
		{
			Bottleneck = "gpu_bound";
			AddReason("GPU passes total " + FormatDouble(GpuPerFrameMs) + " ms/frame vs "
				+ FormatDouble(CpuPerFrameMs) + " ms of CPU task work");
		}
		else if (UploadPerFrameB > 8.0 * 1024.0 * 1024.0 || EvictedPages > 0u || LostPages > 0u || Overflow > 0u)
		{
			Bottleneck = "upload_churn";
			AddReason("uploadedBytes/frame = " + FormatDouble(UploadPerFrameB / 1024.0) + " KiB, evictedPages="
				+ std::to_string(EvictedPages) + ", lostPages=" + std::to_string(LostPages)
				+ ", overflow=" + std::to_string(Overflow));
		}
		else if (CpuPerFrameMs > SyncPerFrameMs && CpuPerFrameMs > GpuPerFrameMs)
		{
			Bottleneck = "cpu_bound";
			AddReason("CPU task work " + FormatDouble(CpuPerFrameMs) + " ms/frame dominates GPU "
				+ FormatDouble(GpuPerFrameMs) + " ms and sync " + FormatDouble(SyncPerFrameMs) + " ms");
		}
		else
		{
			Bottleneck = "balanced";
			AddReason("CPU " + FormatDouble(CpuPerFrameMs) + " ms, GPU " + FormatDouble(GpuPerFrameMs)
				+ " ms, sync " + FormatDouble(SyncPerFrameMs) + " ms per frame are within one another's noise");
		}

		if (SpikeCount != 0u)
		{
			AddReason(std::to_string(SpikeCount) + " frame(s) exceeded " + FormatDouble(SpikeLimit)
				+ " ms (p50 x " + FormatDouble(KPerfSpikeFactor) + ")");
		}
		if (!FrameMs.empty())
		{
			AddReason("p99/p50 = " + FormatDouble(P50Ms > 0.0 ? P99Ms / P50Ms : 0.0)
				+ ", avg = " + FormatDouble(AvgFrameMs) + " ms over " + std::to_string(FrameMs.size()) + " frame(s)");
		}
		if (GpuFrameCount == 0u)
		{
			AddReason("no GPU timings were published (device without timestamp queries, or a CPU-only host)");
		}

		FJsonValue Summary = FJsonValue::Object();
		Summary.Set("bottleneck", FJsonValue::String(Bottleneck));
		Summary.Set("reasons", std::move(Reasons));
		Summary.Set("frameStats", std::move(FrameStats));
		Summary.Set("cpuHotspots", BuildHotspotArray(CpuByName, TaskMs));
		Summary.Set("gpuHotspots", BuildHotspotArray(GpuByName, GpuTotalMs));
		Summary.Set("criticalPath", std::move(CriticalPath));
		Summary.Set("parallelism", std::move(Parallelism));
		Summary.Set("diagAnomalies", std::move(DiagAnomalies));
		Summary.Set("gpuDrivenSummary", std::move(GpuDrivenSummary));
		Summary.Set("memoryDelta", std::move(MemoryDelta));
		return Summary;
	}

	/// @brief `perf.get_report` / `perf.capture_window(renderFramesNow=true)` result.
	[[nodiscard]] FJsonValue BuildReportJson(std::uint32_t TopK, bool bIncludeFrames) const
	{
		FJsonValue Report = BuildStatusJson();
		Report.Set("ok", FJsonValue::Bool(true));
		Report.Set("summary", BuildSummaryJson(TopK));
		if (bIncludeFrames)
		{
			Report.Set("frames", BuildSamplesJson());
		}
		return Report;
	}

	/// @brief The per-frame correlation table (`gpuFrames` / `diagDeltas` / `gpuDriven` / `memory`).
	[[nodiscard]] FJsonValue BuildSamplesJson() const
	{
		FJsonValue Frames = FJsonValue::Array();
		for (const FPerfFrameSample& Sample : Samples)
		{
			FJsonValue Item = FJsonValue::Object();
			Item.Set("frame", FJsonValue::Integer(static_cast<std::int64_t>(Sample.Frame)));

			if (Sample.bHasGpu)
			{
				Item.Set("gpuFrame", FJsonValue::Integer(static_cast<std::int64_t>(Sample.GpuFrame)));
				FJsonValue Passes = FJsonValue::Array();
				double     TotalMs = 0.0;
				for (const FRDGPassGpuTiming& Timing : Sample.GpuTimings)
				{
					FJsonValue Pass = FJsonValue::Object();
					Pass.Set("name", FJsonValue::String(Timing.PassName));
					Pass.Set("durationMs", FJsonValue::Number(Timing.DurationMs));
					Passes.Push(std::move(Pass));
					TotalMs += Timing.DurationMs;
				}
				Item.Set("gpuTimings", std::move(Passes));
				Item.Set("gpuTotalMs", FJsonValue::Number(TotalMs));
			}

			if (Sample.bHasDiag)
			{
				FJsonValue Diag = FJsonValue::Object();
				for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
				{
					Diag.Set(ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index)),
						FJsonValue::Integer(static_cast<std::int64_t>(Sample.DiagDeltas[Index])));
				}
				Item.Set("diagDeltas", std::move(Diag));
			}

			if (Sample.bHasDriven)
			{
				FJsonValue Driven = FJsonValue::Object();
				Driven.Set("instances", FJsonValue::Integer(Sample.Instances));
				Driven.Set("visible", FJsonValue::Integer(Sample.Visible));
				Driven.Set("scattered", FJsonValue::Integer(Sample.Scattered));
				Driven.Set("drawCalls", FJsonValue::Integer(Sample.DrawCalls));
				Driven.Set("uploadedBytes", FJsonValue::Integer(
					static_cast<std::int64_t>(Sample.UploadedBytes)));
				Item.Set("gpuDriven", std::move(Driven));
			}

			if (Sample.bHasMemory)
			{
				FJsonValue Memory = FJsonValue::Object();
				Memory.Set("currentBytes", FJsonValue::Integer(static_cast<std::int64_t>(Sample.CurrentBytes)));
				Memory.Set("peakBytes", FJsonValue::Integer(static_cast<std::int64_t>(Sample.PeakBytes)));
				Memory.Set("allocCount", FJsonValue::Integer(static_cast<std::int64_t>(Sample.AllocCount)));
				FJsonValue Tags = FJsonValue::Array();
				for (const FPerfTagSample& Tag : Sample.TopTags)
				{
					FJsonValue TagItem = FJsonValue::Object();
					TagItem.Set("tag", FJsonValue::String(Tag.Tag));
					TagItem.Set("currentBytes", FJsonValue::Integer(
						static_cast<std::int64_t>(Tag.CurrentBytes)));
					Tags.Push(std::move(TagItem));
				}
				Memory.Set("topTags", std::move(Tags));
				Item.Set("memory", std::move(Memory));
			}

			Frames.Push(std::move(Item));
		}
		return Frames;
	}

	/// @brief The complete `perf_bundle.json`: CPU trace (frames/nodes/edges/spans) + the GPU / diag /
	///        GPU-Driven / memory per-frame tables + the analysis summary.
	[[nodiscard]] FJsonValue BuildBundleJson(std::uint32_t TopK) const
	{
		const FJsonValue Summary = BuildSummaryJson(TopK);

		FJsonValue TraceBundle;
		std::string ParseError;
		if (!ParseJson(GetTaskTrace().ExportPerfBundleJson(), TraceBundle, ParseError))
		{
			TraceBundle = FJsonValue::Object();
		}

		FJsonValue Bundle = FJsonValue::Object();
		Bundle.Set("schemaVersion", FJsonValue::Integer(1));
		Bundle.Set("bundleType", FJsonValue::String("maho.perf_bundle"));
		Bundle.Set("status", FJsonValue::String(PhaseText()));

		// The capture block comes from the trace (it owns the window), enriched with the tool's request.
		if (const FJsonValue* Capture = TraceBundle.Find("capture"))
		{
			FJsonValue Enriched = *Capture;
			Enriched.Set("targetFrames", FJsonValue::Integer(Options.Frames));
			Enriched.Set("warmupFrames", FJsonValue::Integer(Options.WarmupFrames));
			Enriched.Set("capturedFrames", FJsonValue::Integer(CapturedFrames()));
			Bundle.Set("capture", std::move(Enriched));
		}

		// ── the CPU trace, verbatim ────────────────────────────────────────────────────────────────
		static const char* const KTraceKeys[] = { "frames", "nodes", "edges", "spans" };
		for (const char* Key : KTraceKeys)
		{
			if (const FJsonValue* Value = TraceBundle.Find(Key))
			{
				Bundle.Set(Key, *Value);
			}
			else
			{
				Bundle.Set(Key, FJsonValue::Array());
			}
		}

		// ── the per-frame correlation tables ───────────────────────────────────────────────────────
		FJsonValue GpuFrames  = FJsonValue::Array();
		FJsonValue DiagDeltas = FJsonValue::Array();
		FJsonValue GpuDriven  = FJsonValue::Array();
		FJsonValue Memory     = FJsonValue::Array();
		for (const FPerfFrameSample& Sample : Samples)
		{
			const auto FrameValue = FJsonValue::Integer(static_cast<std::int64_t>(Sample.Frame));

			if (Sample.bHasGpu)
			{
				FJsonValue Entry = FJsonValue::Object();
				Entry.Set("frame", FrameValue);
				Entry.Set("gpuFrame", FJsonValue::Integer(static_cast<std::int64_t>(Sample.GpuFrame)));
				FJsonValue Passes = FJsonValue::Array();
				double     TotalMs = 0.0;
				for (const FRDGPassGpuTiming& Timing : Sample.GpuTimings)
				{
					FJsonValue Pass = FJsonValue::Object();
					Pass.Set("name", FJsonValue::String(Timing.PassName));
					Pass.Set("durationMs", FJsonValue::Number(Timing.DurationMs));
					Passes.Push(std::move(Pass));
					TotalMs += Timing.DurationMs;
				}
				Entry.Set("passes", std::move(Passes));
				Entry.Set("totalMs", FJsonValue::Number(TotalMs));
				GpuFrames.Push(std::move(Entry));
			}

			if (Sample.bHasDiag)
			{
				FJsonValue Entry = FJsonValue::Object();
				Entry.Set("frame", FrameValue);
				FJsonValue Counters = FJsonValue::Object();
				for (std::size_t Index = 0; Index < KDiagCounterTypeCount; ++Index)
				{
					Counters.Set(ToDiagCounterTypeName(static_cast<EDiagCounterType>(Index)),
						FJsonValue::Integer(static_cast<std::int64_t>(Sample.DiagDeltas[Index])));
				}
				Entry.Set("counters", std::move(Counters));
				DiagDeltas.Push(std::move(Entry));
			}

			if (Sample.bHasDriven)
			{
				FJsonValue Entry = FJsonValue::Object();
				Entry.Set("frame", FrameValue);
				Entry.Set("instances", FJsonValue::Integer(Sample.Instances));
				Entry.Set("visible", FJsonValue::Integer(Sample.Visible));
				Entry.Set("scattered", FJsonValue::Integer(Sample.Scattered));
				Entry.Set("drawCalls", FJsonValue::Integer(Sample.DrawCalls));
				Entry.Set("uploadedBytes", FJsonValue::Integer(
					static_cast<std::int64_t>(Sample.UploadedBytes)));
				GpuDriven.Push(std::move(Entry));
			}

			if (Sample.bHasMemory)
			{
				FJsonValue Entry = FJsonValue::Object();
				Entry.Set("frame", FrameValue);
				Entry.Set("currentBytes", FJsonValue::Integer(static_cast<std::int64_t>(Sample.CurrentBytes)));
				Entry.Set("peakBytes", FJsonValue::Integer(static_cast<std::int64_t>(Sample.PeakBytes)));
				Entry.Set("allocCount", FJsonValue::Integer(static_cast<std::int64_t>(Sample.AllocCount)));
				FJsonValue Tags = FJsonValue::Array();
				for (const FPerfTagSample& Tag : Sample.TopTags)
				{
					FJsonValue TagItem = FJsonValue::Object();
					TagItem.Set("tag", FJsonValue::String(Tag.Tag));
					TagItem.Set("currentBytes", FJsonValue::Integer(
						static_cast<std::int64_t>(Tag.CurrentBytes)));
					Tags.Push(std::move(TagItem));
				}
				Entry.Set("tags", std::move(Tags));
				Memory.Push(std::move(Entry));
			}
		}
		Bundle.Set("gpuFrames", std::move(GpuFrames));
		Bundle.Set("diagDeltas", std::move(DiagDeltas));
		Bundle.Set("gpuDriven", std::move(GpuDriven));
		Bundle.Set("memory", std::move(Memory));
		Bundle.Set("analysis", Summary);
		return Bundle;
	}

	/// @brief Writes `ExportPerfBundleJson()`-shaped JSON to `Path` (`outputPath` / `exportBundlePath`).
	[[nodiscard]] bool WriteBundle(std::string_view Path, std::uint32_t TopK) const
	{
		const FJsonValue Bundle = BuildBundleJson(TopK);
		return WritePerfFile(Path, Bundle.Serialize(0));
	}

	/// @brief Writes the Chrome Trace JSON of the current capture (`exportChromeTracePath`).
	[[nodiscard]] bool WriteChromeTrace(std::string_view Path) const
	{
		return WritePerfFile(Path, GetTaskTrace().ExportChromeTraceJson());
	}

private:
	/// @brief Writes `Options.OutputPath` once when the window closes (fire-and-forget capture).
	void AutoWriteIfRequested()
	{
		if (bWrittenOut || Options.OutputPath.empty())
		{
			return;
		}
		bWrittenOut = WriteBundle(Options.OutputPath, Options.TopK == 0 ? 10u : Options.TopK);
	}

	FOptions                      Options;
	bool                          bCapturing   = false;
	bool                          bCompleted   = false;
	bool                          bWrittenOut  = false;
	std::vector<FPerfFrameSample> Samples;

	bool                                             bHasLastDiag = false;
	std::array<std::uint64_t, KDiagCounterTypeCount> LastDiag{};
	bool                                             bHasLastUploaded = false;
	std::uint64_t                                    LastUploadedBytes = 0;
	std::uint64_t                                    LastGpuFrame = 0;
};

/// @brief The process-wide collector of this DLL (the tools and the frame pump share exactly one).
[[nodiscard]] inline FMcpPerfCollector& McpPerfCollector()
{
	static FMcpPerfCollector Instance;
	return Instance;
}

} // namespace Maho::MCPDetail
