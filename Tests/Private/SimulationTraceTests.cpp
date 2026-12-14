/// @file
/// @brief Verify the player's report against Core's real capture buffers with known microsecond spans.
#include "TestFramework.h"
#include "../../Projects/DefaultGame/App/MahoGamePlayer/Private/SimulationTrace.h"

namespace
{
void CheckSimulationTrace(::Maho::Test::FCaseContext& Context)
{
	using namespace ::Maho;
	using SimulationPerf::BuildTraceJson;

#if MAHO_WITH_TRACE
	auto& Trace = GetTaskTrace();
	constexpr FTaskHandle Root{ 0, 1 };
	constexpr FTaskHandle Slow{ 1, 1 };
	constexpr FTaskHandle Fast{ 2, 1 };
	constexpr FTaskHandle Join{ 3, 1 };
	constexpr FTaskHandle Parents[]{ Slow, Fast };
	FTaskTraceCaptureConfig Config;
	Config.MaxFrames = 1;
	Config.WarmupFrames = 1;
	Trace.BeginCaptureWindow(Config);
	Trace.NotifyFrameBegin(1, 100);
	Trace.RecordSubmit(Root, 1, "warmup", nullptr, 0);
	Trace.RecordExecution(Root, "warmup", 0, 101, 90);
	Trace.NotifyFrameEnd(1, 200);
	Trace.NotifyFrameBegin(2, 200);
	MAHO_TEST_CHECK(Context, BuildTraceJson().find("\"capturing\"") != std::string::npos);
	Trace.RecordSubmit(Root, 2, "start", nullptr, 0);
	Trace.RecordSubmit(Slow, 2, "part", &Root, 1);
	Trace.RecordSubmit(Fast, 2, "part", &Root, 1);
	Trace.RecordSubmit(Join, 2, "end", Parents, 2);
	Trace.RecordExecution(Root, "start", 0, 201, 3);
	Trace.RecordExecution(Fast, "part", 2, 204, 4);
	Trace.RecordExecution(Slow, "part", 1, 204, 8);
	Trace.RecordExecution(Join, "end", 1, 220, 1);
	Trace.RecordScope("TaskGraph.Wait", ETraceSpanCategoryType::Wait, 0, 204, 17, 2);
	Trace.NotifyFrameEnd(2, 225);

	const std::string Json = BuildTraceJson();
	MAHO_TEST_CHECK(Context, Json.find("\"taskSpanCount\":4") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find("warmup\"") == std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find(R"("topTasks":[{"name":"part","count":2,"totalSpanUs":12,"maxSpanUs":8,"maxFrame":2})") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find("\"longestDependencyPathUs\":12,") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find("\"pathTaskIds\":[4294967296,4294967297,4294967299]") != std::string::npos);
	MAHO_TEST_CHECK(Context, Json.find("\"raw\":" + Trace.ExportPerfBundleJson() + "}") != std::string::npos);

	Config.WarmupFrames = 0;
	const auto Begin = [&]()
	{
		Trace.BeginCaptureWindow(Config);
		Trace.NotifyFrameBegin(3, 300);
	};
	const auto CheckMissingPath = [&](std::string_view Reason)
	{
		Trace.NotifyFrameEnd(3, 330);
		const std::string Result = BuildTraceJson();
		MAHO_TEST_CHECK(Context, Result.find("\"pathStatus\":\"" + std::string(Reason) + "\"") != std::string::npos);
		MAHO_TEST_CHECK(Context, Result.find("\"longestDependencyPathUs\":null") != std::string::npos);
	};

	Begin();
	CheckMissingPath("empty");

	Begin();
	Trace.RecordSubmit(Root, 3, "never executed", nullptr, 0);
	CheckMissingPath("missingExecution");

	Begin();
	Trace.RecordSubmit(Slow, 3, "child", &Root, 1);
	Trace.RecordExecution(Slow, "child", 1, 302, 0);
	CheckMissingPath("missingEndpoint");
	const auto Partial = BuildTraceJson();
	MAHO_TEST_CHECK(Context, Partial.find("\"externalPredecessorEdges\":1,") != std::string::npos);
	MAHO_TEST_CHECK(Context, Partial.find("\"withinWindowPathUs\":0,") != std::string::npos);
	MAHO_TEST_CHECK(Context, Partial.find("\"pathTaskIds\":[],\"withinWindowTaskIds\":[4294967297]") != std::string::npos);

	Begin();
	Trace.RecordSubmit(Root, 3, "a", &Slow, 1);
	Trace.RecordSubmit(Slow, 3, "b", &Root, 1);
	Trace.RecordExecution(Root, "a", 0, 301, 1);
	Trace.RecordExecution(Slow, "b", 1, 302, 1);
	CheckMissingPath("cycle");

	Config.MaxSpans = 1;
	Begin();
	Trace.RecordSubmit(Root, 3, "first", nullptr, 0);
	Trace.RecordExecution(Root, "first", 0, 301, 1);
	Trace.RecordScope("extra", ETraceSpanCategoryType::Wait, 0, 310, 1);
	CheckMissingPath("truncated");
#else
	MAHO_TEST_CHECK(Context, BuildTraceJson().find("\"unavailable\"") != std::string::npos);
#endif
}
} // namespace

MAHO_TEST_CASE("Simulation.TaskTrace", CheckSimulationTrace)
