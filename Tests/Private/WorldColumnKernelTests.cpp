/// @file Typed arithmetic on actual ECS slices and independent pre-sliced buffers.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/TaskTrace.h>
#include <Core/Task/WorkerPool.h>
#include <ECS/ColumnKernel.h>
#include <ECS/EntityColumns.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <format>
#include <latch>
#include <optional>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
using FContext = Test::FCaseContext;

struct FPosition { float X; };
struct FVelocity { float X; };
using FOutput = TWriteSpan<FPosition>;
using FInput = TReadSpan<FVelocity>;
using FKernel = bool (*)(FOutput, FInput);
constexpr float KDt = 1.0f / 60.0f;

// Independent scalar oracle. Its call overhead is never included in the benchmark.
#if defined(_MSC_VER)
__declspec(noinline)
#else
__attribute__((noinline))
#endif
float ScalarRow(float P, float V)
{
	return P + V * KDt;
}

constexpr auto Integrate = [](const FPosition& P, const FVelocity& V) noexcept
{
	return FPosition{ P.X + V.X * KDt };
};

bool IndexedSlice(FOutput P, FInput V)
{
	for (std::size_t I = 0; I < P.size(); ++I)
	{
		P[I].X += V[I].X * KDt;
	}
	return true;
}

bool TypedSlice(FOutput P, FInput V)
{
	return TransformColumn(P, V, Integrate);
}

bool StandardSlice(FOutput P, FInput V)
{
	std::transform(P.begin(), P.end(), V.begin(), P.begin(), Integrate);
	return true;
}

bool ScaledSlice(FOutput P, FInput V)
{
	return AccumulateScaledColumn<&FPosition::X, &FVelocity::X>(P, V, KDt);
}

// The same entry points serve both the in-memory and whole-step measurements.
constexpr std::array<FKernel, 4> Kernels{ IndexedSlice, TypedSlice, StandardSlice, ScaledSlice };
constexpr std::array Names{ "indexed", "typed", "standard", "scaled" };

float Position(std::size_t I) { return static_cast<float>(static_cast<int>(I % 47) - 23) * 0.702f; }
float Velocity(std::size_t I) { return static_cast<float>(static_cast<int>(I % 29) - 14) * 0.613f; }

bool Identical(float A, float B)
{
	return std::bit_cast<std::uint32_t>(A) == std::bit_cast<std::uint32_t>(B);
}

struct FTwoFloats { float X, Y; };
union FOverlay { float X; int I; };
static_assert(!Detail::CFloatColumn<int, nullptr> && !Detail::CFloatColumn<FPosition, nullptr>);
static_assert(!Detail::CFloatColumn<FTwoFloats, &FTwoFloats::X> && !Detail::CFloatColumn<FOverlay, &FOverlay::X>);

void CheckBounds(FContext& Context)
{
	std::array<int, 6> Data{ 1, 2, 3, 4, 5, 6 };
	const auto Original = Data;
	const auto W = WriteSpan(Data);
	const auto R = W.AsRead();
	const auto Sum = [](int A, int B) { return A + B; };
	MAHO_TEST_REQUIRE(Context, !TransformColumn(W, R.Subspan(0, 5), Sum));
	MAHO_TEST_REQUIRE(Context, !TransformColumn(W.Subspan(0, 5), R.Subspan(1, 5), Sum));
	MAHO_TEST_REQUIRE(Context, !TransformColumn(W.Subspan(1, 5), R.Subspan(0, 5), Sum));
	MAHO_TEST_REQUIRE(Context, Data == Original && TransformColumn(W, R, Sum));
	MAHO_TEST_REQUIRE(Context, TransformColumn(W.Subspan(0, 3), R.Subspan(3, 3), Sum));
	MAHO_TEST_CHECK(Context, Data == (std::array{ 10, 14, 18, 8, 10, 12 }));

	std::array<float, 7> Values{ 1, 2, 3, 4, 5, 6, 7 };
	const auto OriginalFloats = Values;
	const auto Output = WriteSpan(Values);
	const auto Input = Output.AsRead();
	MAHO_TEST_REQUIRE(Context, !AccumulateScaledColumn(Output, Input.Subspan(0, 6), KDt));
	MAHO_TEST_REQUIRE(Context, !AccumulateScaledColumn(Output.Subspan(0, 6), Input.Subspan(1, 6), KDt));
	MAHO_TEST_REQUIRE(Context, !AccumulateScaledColumn(Output.Subspan(1, 6), Input.Subspan(0, 6), KDt));
	MAHO_TEST_REQUIRE(Context, Values == OriginalFloats && AccumulateScaledColumn(Output, Input, KDt));
	for (std::size_t I = 0; I < Values.size(); ++I)
	{
		MAHO_TEST_CHECK(Context, Identical(Values[I], ScalarRow(OriginalFloats[I], OriginalFloats[I])));
	}

	// Offset the input and output differently. Compare the entire destination,
	// including both sentinels, for every short tail through 1025 elements.
	constexpr std::size_t Size = 1032;
	alignas(32) std::array<FPosition, Size> Initial{}, Actual{}, Expected{};
	alignas(32) std::array<FVelocity, Size> Velocities{};
	for (std::size_t I = 0; I < Size; ++I)
	{
		Initial[I].X = Position(I);
		Velocities[I].X = Velocity(I);
	}
	for (std::size_t Offset = 0; Offset < 4; ++Offset)
	{
		const auto Begin = Offset + 1;
		const auto Source = 4 - Offset;
		Expected = Initial;
		for (std::size_t N = 0; N <= 1025; ++N)
		{
			if (N)
			{
				Expected[Begin + N - 1].X = ScalarRow(Initial[Begin + N - 1].X, Velocities[Source + N - 1].X);
			}
			for (const auto Kernel : Kernels)
			{
				Actual = Initial;
				MAHO_TEST_REQUIRE(Context, Kernel(WriteSpan(Actual).Subspan(Begin, N), ReadSpan(Velocities).Subspan(Source, N)));
				MAHO_TEST_REQUIRE(Context, std::ranges::equal(Actual, Expected,
					[](FPosition A, FPosition B) { return Identical(A.X, B.X); }));
			}
		}
	}
}

constexpr std::size_t KRows = 10007;
constexpr std::size_t KWarm = 24;
constexpr std::size_t KSamples = 120;

struct FRange { std::size_t Begin, Count; };

struct FTrial
{
	IECSRegistry& Registry;
	TEntityColumns<TWrite<FPosition>, TRead<FVelocity>> Plan;
	const bool Runs;
	const FKernel Kernel;
	std::vector<FActiveEntity> Selection;
	std::vector<FRange> Ranges;
	std::vector<FPosition> Positions;
	std::vector<FVelocity> Velocities;
	FChangeCursor Cursor{};
	std::array<double, KSamples> Times{};

	FTrial(IECSRegistry& R, bool ShortRanges, FKernel Operation)
		: Registry(R), Plan(R.Query()), Runs(ShortRanges), Kernel(Operation), Positions(KRows), Velocities(KRows) {}

	bool Included(std::size_t I) const { return !Runs || I % 5 != 4; }

	void Initialize(FContext& Context)
	{
		for (std::size_t I = 0; I < KRows; ++I)
		{
			Positions[I].X = Position(I);
			Velocities[I].X = Velocity(I);
			const auto E = Registry.CreateEntity(Positions[I], Velocities[I]);
			MAHO_TEST_REQUIRE(Context, E.IsValid());
		}
		// Mirror the actual chunk boundaries without retaining borrowed pointers.
		std::vector<FEntityChunkView> Chunks;
		Registry.QueryChunksRaw({}, Chunks);
		std::size_t I = 0;
		for (const auto& Chunk : Chunks)
		{
			bool Open = false;
			for (const auto Entity : Chunk.GetEntities())
			{
				if (Included(I))
				{
					Selection.push_back({ Entity, {} });
					if (!Open)
					{
						Ranges.push_back({ I, 0 });
					}
					++Ranges.back().Count;
				}
				Open = Included(I++);
			}
		}
		MAHO_TEST_REQUIRE(Context, I == KRows && !Selection.empty() && Chunks.size() > 1);
		Plan.Reserve(Runs ? Selection.size() : 0, Runs ? 0 : Chunks.size());
		MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(Selection.size()));
		Cursor = Registry.ReadChanges({}).Upper;
	}

	bool Calculate()
	{
		for (const auto& Slice : Ranges)
		{
			if (!Kernel(WriteSpan(Positions).Subspan(Slice.Begin, Slice.Count),
				ReadSpan(Velocities).Subspan(Slice.Begin, Slice.Count)))
			{
				return false;
			}
		}
		return true;
	}

	bool Step(std::size_t Frame)
	{
		Registry.BeginFrame(Frame);
		bool Valid = true;
		const auto Apply = [&](FEntityChunkInfo, FOutput P, FInput V) { Valid &= Kernel(P, V); };
		const bool Done = Runs ? Plan.ForEachSelected(Selection, Apply) : Plan.ForEachChunk(Apply);
		return Valid && Done && Registry.PublishChanges();
	}

	bool Published(std::size_t Frame)
	{
		const auto& Stats = Plan.Stats();
		const auto Window = Registry.ReadChanges(Cursor);
		Cursor = Window.Upper;
		if (Frame == 1)
		{
			for (const auto Batch : { Window.First, Window.Second })
			{
				for (const auto& Record : Batch)
				{
					if (Record.Component != TypeToken<FPosition>() ||
						Record.Type != (Runs ? EEntityChangeType::WriteIntent : EEntityChangeType::ColumnIntent))
					{
						return false;
					}
				}
			}
		}
		return Window.Status == EChangeStatusType::Ready && Stats.Rows == Selection.size()
			&& Stats.Ranges == Ranges.size() && Stats.BoundChunks == Registry.GetChunkCount()
			&& Window.First.size() + Window.Second.size() == (Runs ? Selection.size() : Stats.BoundChunks);
	}

	bool Verify()
	{
		std::size_t I = 0;
		bool Valid = true;
		Registry.Query().ForEach([&](const FPosition& P, const FVelocity& V)
		{
			float Expected = Position(I);
			const float Speed = Velocity(I);
			if (Included(I))
			{
				for (std::size_t StepIndex = 0; StepIndex < KWarm + KSamples; ++StepIndex)
				{
					Expected = ScalarRow(Expected, Speed);
				}
			}
			Valid &= Identical(P.X, Expected) && Identical(Positions[I].X, Expected)
				&& Identical(V.X, Speed) && Identical(Velocities[I].X, Speed);
			++I;
		});
		return Valid && I == KRows;
	}
};

void Compare(FContext& Context, IECSService& Service, bool Runs)
{
	std::array<std::optional<FTrial>, Kernels.size()> Trials;
	for (std::size_t I = 0; I < Kernels.size(); ++I)
	{
		auto* Registry = Service.CreateRegistry("ColumnKernel");
		MAHO_TEST_REQUIRE(Context, Registry);
		Trials[I].emplace(*Registry, Runs, Kernels[I]).Initialize(Context);
		if (Context.IsAborted())
		{
			return;
		}
	}
	for (const bool World : { false, true })
	{
		auto& Trace = GetTaskTrace();
		Trace.BeginCaptureWindow({});
		FMemorySnapshot Before{};
		std::array Order{ 0u, 1u, 2u, 3u };
		for (std::size_t Frame = 1; Frame <= KWarm + KSamples; ++Frame)
		{
			if (Frame == KWarm + 1)
			{
				Before = FMemory::CaptureSnapshot();
			}
			for (auto Index : Order)
			{
				auto& Trial = *Trials[Index];
				const auto Start = FClock::now();
				const bool Done = World ? Trial.Step(Frame) : Trial.Calculate();
				const auto End = FClock::now();
				if (Frame > KWarm)
				{
					Trial.Times[Frame - KWarm - 1] = std::chrono::duration<double, std::nano>(End - Start).count();
				}
				if (!Done || (World && !Trial.Published(Frame)))
				{
					Trace.StopCaptureWindow();
					MAHO_TEST_REQUIRE(Context, false);
				}
			}
			(void)std::next_permutation(Order.begin(), Order.end());
		}
		const auto After = FMemory::CaptureSnapshot();
		Trace.StopCaptureWindow();
		const auto Stats = Trace.GetCaptureStatus();
		MAHO_TEST_REQUIRE(Context, Stats.bCompleted && !Stats.bTruncated && Stats.NodeCount == 0);
		MAHO_TEST_REQUIRE(Context, After.TotalAllocCount == Before.TotalAllocCount
			&& After.TotalCurrentBytes == Before.TotalCurrentBytes);
		for (auto I : Order)
		{
			auto& Trial = *Trials[I];
			auto& Times = Trial.Times;
			std::sort(Times.begin(), Times.end());
			Context.Report(std::format("columnKernel scope={} layout={} path={} rows={} targets={} chunks={} ranges={}"
				" samples={} tasks={} allocs={} stepP50Ns={:.0f} stepP99Ns={:.0f} stepMaxNs={:.0f} perRowNs={:.3f}",
				World ? "world" : "inner", Runs ? "runs" : "full", Names[I], KRows, Trial.Selection.size(),
				Trial.Registry.GetChunkCount(), Trial.Ranges.size(), KSamples, Stats.NodeCount,
				After.TotalAllocCount - Before.TotalAllocCount, Times[59], Times[118], Times.back(),
				Times[59] / static_cast<double>(Trial.Selection.size())));
		}
	}
	for (auto& Trial : Trials)
	{
		MAHO_TEST_REQUIRE(Context, Trial->Verify());
		auto* Registry = &Trial->Registry;
		Trial.reset();
		MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Registry));
	}
}

void CheckColumnKernel(FContext& Context)
{
	CheckBounds(Context);
	if (Context.IsAborted())
	{
		return;
	}
	std::latch WorkerReady(1);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	MAHO_TEST_REQUIRE(Context, Pool);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &WorkerReady });
	WorkerReady.wait();
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	Compare(Context, *Service, false);
	if (!Context.IsAborted())
	{
		Compare(Context, *Service, true);
	}
}
} // namespace

MAHO_TEST_CASE("World.ColumnKernel", CheckColumnKernel)
