/// @file
/// @brief Verify bounded collection, requested-byte accounting and offline statistics.
#include "TestFramework.h"
#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/SimulationMetrics.h"

#include <limits>

namespace
{

using namespace Maho;
using SimulationPerf::FStepMetrics;

void CheckTiming(Test::FCaseContext& Context)
{
	FStepMetrics Metrics;
	Metrics.Reserve(100);
	Metrics.Begin();
	const auto Before = FMemory::CaptureSnapshot();
	for (std::uint64_t Step = 1; Step <= 100; ++Step)
	{
		Metrics.Record(Step, static_cast<double>(101 - Step), 42);
	}
	Metrics.Record(101, 1000.0, 1);
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, After.TotalAllocCount == Before.TotalAllocCount);
	MAHO_TEST_CHECK(Context, After.TotalFreeCount == Before.TotalFreeCount);

	const std::string Json = Metrics.ToJson();
	MAHO_TEST_CHECK(Context, Json == Metrics.ToJson());
	MAHO_TEST_CHECK(Context, Json.find(R"("sampleCount":100,"maxSteps":100,"droppedSteps":1,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("p50Ms":50,"p95Ms":95,"p99Ms":99,"maxMs":100,"totalMeasuredMs":5050,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("samples":[{"step":1,"elapsedMs":100,"entityCount":42)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("step":101,)") == std::string::npos);

	Metrics.Begin();
	Metrics.Record(500, 0.25, 0);
	Metrics.Record(501, 0.75, 1);
	const std::string Restarted = Metrics.ToJson();
	MAHO_TEST_CHECK(Context, Restarted.find(R"("sampleCount":2,"maxSteps":100,"droppedSteps":0,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Restarted.find(R"("p50Ms":0.25,"p95Ms":0.75,"p99Ms":0.75,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Restarted.find(R"("stepsPerSecond":2000,)") != std::string::npos);
}

void CheckBoundaries(Test::FCaseContext& Context)
{
	FStepMetrics Metrics;
	Metrics.Begin();
	Metrics.Record(1, 1.0, 0);
	const std::string Empty = Metrics.ToJson();
	MAHO_TEST_CHECK(Context, Empty.find(R"("sampleCount":0,"maxSteps":0,"droppedSteps":1,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Empty.find(R"("summary":null,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Empty.ends_with(R"("samples":[]})"));

	Metrics.Reserve(4);
	Metrics.Begin();
	Metrics.Record(1, std::numeric_limits<double>::quiet_NaN(), 2);
	Metrics.Record(2, std::numeric_limits<double>::infinity(), 2);
	Metrics.Record(3, -1.0, 2);
	MAHO_TEST_CHECK(Context, Metrics.ToJson().find(R"("summary":null,)") != std::string::npos);
	Metrics.Record(4, 0.0, 2);
	const std::string Json = Metrics.ToJson();
	MAHO_TEST_CHECK(Context, Json.find(R"("invalidTimings":3,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("validTimings":1,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("stepsPerSecond":null,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("step":1,"elapsedMs":null,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("step":2,"elapsedMs":null,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("step":3,"elapsedMs":null,)") != std::string::npos);
}

void CheckMemory(Test::FCaseContext& Context)
{
	FStepMetrics Metrics;
	Metrics.Reserve(2);
	Metrics.Begin();
#if MAHO_WITH_STATS
	const auto Before = FMemory::CaptureSnapshot();
	const auto& Tag = Before.Tags[static_cast<std::size_t>(EMemoryTag::Asset)];
	void* Block = nullptr;
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Asset);
		Block = FMemory::Malloc(256);
	}
	MAHO_TEST_REQUIRE(Context, Block != nullptr);
	Metrics.Record(1, 1.0, 1);
	FMemory::Free(Block);
	Metrics.Record(2, 1.0, 2);
	const std::string Json = Metrics.ToJson();
	MAHO_TEST_CHECK(Context, Json.find(R"("memory":{"available":true,)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(std::format(
		R"("tag":"Asset","baselineBytes":{},"currentBytes":{},"baselinePeakBytes":{},"peakBytes":{},"allocCount":1,"freeCount":1)",
		Tag.CurrentBytes, Tag.CurrentBytes, Tag.PeakBytes, (std::max)(Tag.PeakBytes, Tag.CurrentBytes + 256))) != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(std::format(
		R"("entityCount":1,"currentBytes":{},"allocCount":1,"freeCount":0)", Before.TotalCurrentBytes + 256)) != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(std::format(
		R"("entityCount":2,"currentBytes":{},"allocCount":0,"freeCount":1)", Before.TotalCurrentBytes)) != std::string::npos);
#else
	Metrics.Record(1, 1.0, 1);
	const std::string Json = Metrics.ToJson();
	MAHO_TEST_CHECK(Context, Json.find(R"("memory":{"available":false,"reason":"memoryStatsDisabled"})") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find("currentBytes") == std::string::npos);
#endif
}

void RunMetrics(Test::FCaseContext& Context)
{
	CheckTiming(Context);
	CheckBoundaries(Context);
	CheckMemory(Context);
}

} // namespace

MAHO_TEST_CASE("Simulation.StepMetrics", RunMetrics)
