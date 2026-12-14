/// @file
/// @brief Bounded host-thread capture. Keep raw observations in step order and compute
///        exact nearest-rank statistics only when exporting the completed measurement.
#pragma once

#include <Core/Memory/Memory.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <string>
#include <vector>

namespace Maho::SimulationPerf
{

class FStepMetrics
{
public:
	/// Allocate and touch the recording buffer before establishing the baseline.
	void Reserve(std::size_t MaxSteps)
	{
		Samples = std::vector<FSample>(MaxSteps);
		Count = Dropped = 0;
		bStarted = false;
	}

	void Begin() noexcept
	{
		Count = Dropped = 0;
		bStarted = true;
		Baseline = Last = FMemory::CaptureSnapshot();
	}

	/// Called at the step boundary, after stopping the step timer. The allocation
	/// counts cover the interval since Begin or the previous recorded boundary.
	void Record(std::uint64_t Step, double ElapsedMs, std::size_t EntityCount) noexcept
	{
		if (!bStarted || Count == Samples.size())
		{
			++Dropped;
			return;
		}
		const FMemorySnapshot Now = FMemory::CaptureSnapshot();
		Samples[Count++] = { Step, ElapsedMs, EntityCount, Now.TotalCurrentBytes,
			Now.TotalAllocCount - Last.TotalAllocCount, Now.TotalFreeCount - Last.TotalFreeCount };
		Last = Now;
	}

	[[nodiscard]] std::string ToJson() const
	{
		std::vector<double> Times;
		Times.reserve(Count);
		double TotalMs = 0.0;
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const double Ms = Samples[Index].ElapsedMs;
			if (Valid(Ms))
			{
				Times.push_back(Ms);
				TotalMs += Ms;
			}
		}
		std::sort(Times.begin(), Times.end());

		std::string Json = std::format(
			"{{\"sampleCount\":{},\"maxSteps\":{},\"droppedSteps\":{},\"invalidTimings\":{},"
			"\"sampleBufferBytes\":{},\"summary\":",
			Count, Samples.size(), Dropped, Count - Times.size(), Samples.capacity() * sizeof(FSample));
		if (Times.empty())
		{
			Json += "null";
		}
		else
		{
			const auto Percentile = [&Times](std::size_t Percent)
			{
				const std::size_t Rank = (Times.size() * Percent + 99) / 100;
				return Times[Rank - 1];
			};
			const double Rate = TotalMs > 0.0 ? 1000.0 * static_cast<double>(Times.size()) / TotalMs : 0.0;
			std::format_to(std::back_inserter(Json),
				"{{\"validTimings\":{},\"percentileMethod\":\"nearestRank\",\"p50Ms\":{},"
				"\"p95Ms\":{},\"p99Ms\":{},\"maxMs\":{},\"totalMeasuredMs\":{},\"stepsPerSecond\":{},"
				"\"scope\":\"Valid timed intervals only. Small samples cannot establish tail latency.\"}}",
				Times.size(), Percentile(50), Percentile(95), Percentile(99), Times.back(),
				Number(TotalMs), Rate > 0.0 ? Number(Rate) : "null");
		}

		Json += ",\"memory\":";
		AppendMemory(Json);
		Json += ",\"samples\":[";
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const FSample& S = Samples[Index];
			std::format_to(std::back_inserter(Json),
				"{}{{\"step\":{},\"elapsedMs\":{},\"entityCount\":{}",
				Index == 0 ? "" : ",", S.Step, Number(S.ElapsedMs), S.EntityCount);
#if MAHO_WITH_STATS
			std::format_to(std::back_inserter(Json),
				",\"currentBytes\":{},\"allocCount\":{},\"freeCount\":{}",
				S.CurrentBytes, S.AllocCount, S.FreeCount);
#endif
			Json += '}';
		}
		Json += "]}";
		return Json;
	}

private:
	struct FSample
	{
		std::uint64_t Step;
		double        ElapsedMs;
		std::size_t   EntityCount;
		std::uint64_t CurrentBytes;
		std::uint64_t AllocCount;
		std::uint64_t FreeCount;
	};

	[[nodiscard]] static bool Valid(double Ms) noexcept { return std::isfinite(Ms) && Ms >= 0.0; }

	[[nodiscard]] static std::string Number(double Value)
	{
		return Valid(Value) ? std::format("{}", Value) : "null";
	}

	void AppendMemory(std::string& Json) const
	{
#if MAHO_WITH_STATS
		if (!bStarted)
		{
			Json += R"({"available":false,"reason":"captureNotStarted"})";
			return;
		}
		std::format_to(std::back_inserter(Json),
			"{{\"available\":true,\"scope\":\"Process FMemory requests including probes. "
			"Peaks are lifetime high-water marks. Counts are interval deltas. "
			"Concurrent counter reads are individually atomic.\","
			"\"baselineBytes\":{},\"currentBytes\":{},\"baselinePeakBytes\":{},\"peakBytes\":{},"
			"\"allocCount\":{},\"freeCount\":{},\"tags\":[",
			Baseline.TotalCurrentBytes, Last.TotalCurrentBytes, Baseline.TotalPeakBytes,
			Last.TotalPeakBytes, Last.TotalAllocCount - Baseline.TotalAllocCount,
			Last.TotalFreeCount - Baseline.TotalFreeCount);
		for (std::size_t Index = 0; Index < Last.Tags.size(); ++Index)
		{
			const auto& Start = Baseline.Tags[Index];
			const auto& End   = Last.Tags[Index];
			std::format_to(std::back_inserter(Json),
				"{}{{\"tag\":\"{}\",\"baselineBytes\":{},\"currentBytes\":{},\"baselinePeakBytes\":{},"
				"\"peakBytes\":{},\"allocCount\":{},\"freeCount\":{}}}",
				Index == 0 ? "" : ",", FMemory::GetTagName(static_cast<EMemoryTag>(Index)),
				Start.CurrentBytes, End.CurrentBytes, Start.PeakBytes, End.PeakBytes,
				End.AllocCount - Start.AllocCount, End.FreeCount - Start.FreeCount);
		}
		Json += "]}";
#else
		Json += R"({"available":false,"reason":"memoryStatsDisabled"})";
#endif
	}

	std::vector<FSample> Samples;
	std::size_t          Count = 0;
	std::size_t          Dropped = 0;
	bool                 bStarted = false;
	FMemorySnapshot      Baseline{};
	FMemorySnapshot      Last{};
};

} // namespace Maho::SimulationPerf
