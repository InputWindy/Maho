/// @file CPU-only held control delivery versus known-input ECS execution.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <ECS/EntityColumns.h>
#include <GameWorld/ControlValues.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <numeric>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::Simulation;
using FContext = Test::FCaseContext;
using FClock = std::chrono::steady_clock;
using FIndex = std::uint32_t;
using FValue = std::uint64_t;
constexpr FIndex KRows = 100'000, KSparse = 10;
#if defined(_DEBUG)
constexpr std::size_t KWarm = 2, KSamples = 8;
#else
constexpr std::size_t KWarm = 16, KSamples = 128;
#endif
using FTimes = std::array<std::int64_t, KSamples>;
using FSelection = std::array<FActiveEntity, KSparse>;

struct FRow { FIndex Id; };
struct FOutput
{
	FValue Total{}, Last{}, Writes{};
	bool operator==(const FOutput&) const = default;
};
using FPlan = TEntityColumns<TWrite<FOutput>, TRead<FRow>>;

std::int64_t Ns(FClock::time_point Start, FClock::time_point End)
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(End - Start).count();
}

struct FPath
{
	IECSRegistry& Registry;
	FPlan Plan;
	std::vector<FEntity> Actors;
	FChangeCursor Cursor{};

	explicit FPath(IECSRegistry& R) : Registry(R), Plan(R.Query()), Actors(KRows) {}

	bool Start()
	{
		const auto Chunks = Registry.GetChunkCount();
		Plan.Reserve(KSparse, Chunks);
		if (Chunks < KSparse || !Registry.ConfigureChanges(Chunks * 2) || !Registry.PublishChanges()) { return false; }
		Cursor = Registry.ReadChanges({}).Upper;
		return true;
	}

	// Both paths consume one prepared scalar per row and run the same update.
	template<class TReadValue>
	bool Execute(bool Dense, std::span<const FActiveEntity> Selected, TReadValue Read)
	{
		bool Complete = true;
		const auto Update = [&](FEntityChunkInfo Info, TWriteSpan<FOutput> Outputs, TReadSpan<FRow> Rows)
		{
			for (std::size_t I = 0; I < Info.Count(); ++I)
			{
				const auto* Value = Read(Rows[I].Id);
				if (!Value) { Complete = false; return; }
				auto& Out = Outputs[I];
				Out.Total += *Value;
				Out.Last = *Value;
				++Out.Writes;
			}
		};
		const bool Ok = Dense ? Plan.ForEachChunk(Update) : Plan.ForEachSelected(Selected, Update);
		return Ok && Complete && Registry.PublishChanges();
	}

	bool CheckWork(FIndex Count)
	{
		const bool Dense = Count == KRows;
		const auto Blocks = Dense ? Registry.GetChunkCount() : Count;
		const auto Input = Dense ? 0u : Count;
		const auto& M = Plan.Stats();
		const auto Log = Registry.ReadChanges(Cursor);
		Cursor = Log.Upper;
		if (M.InputRows != Input || M.LocatedRows != Input || M.CandidateChunks != Blocks
			|| M.BoundChunks != Blocks || M.Ranges != Blocks || M.Rows != Count
			|| Log.Status != EChangeStatusType::Ready || Log.First.size() + Log.Second.size() != Blocks)
		{
			return false;
		}
		for (auto Part : { Log.First, Log.Second })
		{
			for (const auto& Record : Part)
			{
				if (Record.Component != TypeToken<FOutput>()
					|| Record.Type != (Dense ? EEntityChangeType::ColumnIntent : EEntityChangeType::WriteIntent))
				{
					return false;
				}
			}
		}
		return true;
	}

	bool Matches(FIndex Slot, FIndex Id, const FOutput& Expected) const
	{
		const auto& R = std::as_const(Registry);
		const auto* Row = R.GetComponent<FRow>(Actors[Slot]);
		const auto* Out = R.GetComponent<FOutput>(Actors[Slot]);
		return Row && Row->Id == Id && Out && *Out == Expected;
	}
};

struct FCase
{
	const char* Name;
	FIndex Count;
	bool Rotate{}, Handoff{};
};

void Measure(FContext& C, IECSRegistry& R, IECSRegistry& DirectR)
{
	FPath Controlled(R), Direct(DirectR);
	std::vector<FControlEndpoint> Endpoints(KRows);
	std::vector<FControlGrant> Grants(KRows);
	std::vector<FValue> Samples(KRows);
	std::vector<FOutput> Expected(KRows);
	const auto Start = FClock::now();
	const auto Initial = FMemory::CaptureSnapshot();
	TControlValues<FValue> Values(KRows, KRows + 1, KRows);
	const auto Reserved = FClock::now();
	const auto Before = FMemory::CaptureSnapshot();
	for (FIndex I = 0; I < KRows; ++I)
	{
		Endpoints[I] = Values.Register({ { 1, I + 1 }, 0 });
		Grants[I] = Values.Grant(Values.Bind(Endpoints[I], { 2, 1 }));
		MAHO_TEST_REQUIRE(C, Grants[I]);
	}
	const auto Bound = FClock::now();
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(C, Before.TotalAllocCount == After.TotalAllocCount && Before.TotalFreeCount == After.TotalFreeCount
		&& Values.Authority().Stats().Bindings == KRows && Values.Authority().Stats().Endpoints == KRows);
	for (FIndex I = 0; I < KRows; ++I)
	{
		auto& Actor = Controlled.Actors[Endpoints[I].Index];
		Actor = R.CreateEntity(FOutput{}, FRow{ I });
		Direct.Actors[I] = DirectR.CreateEntity(FOutput{}, FRow{ I });
		MAHO_TEST_REQUIRE(C, Actor.IsValid() && Direct.Actors[I].IsValid());
	}
	MAHO_TEST_REQUIRE(C, Controlled.Start() && Direct.Start() && R.GetChunkCount() == DirectR.GetChunkCount());
	std::uint64_t Step = 1;
	const auto Prime = FClock::now();
	MAHO_TEST_REQUIRE(C, Values.BeginStep(Step) && Values.Prepare() && Values.Changed().size() == KRows
		&& Values.Stats().Bindings == KRows && !Values.Stats().Samples && Values.Commit());
	const auto Ready = FClock::now();
	C.Report(std::format("controlScale targets={} chunks={} residentBytes={} authorityBytes={} controlLiveBytes={}"
		" planBytesEach={} reserveNs={} registerAndBindNs={} registrationAllocs={} firstPrepareCommitNs={}",
		KRows, R.GetChunkCount(), Values.ResidentBytes(), Values.Authority().ResidentBytes(),
		Before.TotalCurrentBytes - Initial.TotalCurrentBytes, Controlled.Plan.Stats().ReservedBytes,
		Ns(Start, Reserved), Ns(Reserved, Bound), After.TotalAllocCount - Before.TotalAllocCount, Ns(Prime, Ready)));

	const auto Base = Grants[0].Binding;
	FControlBinding Override;
	const auto Verify = [&](FIndex I)
	{
		return Controlled.Matches(Endpoints[I].Index, I, Expected[I]) && Direct.Matches(I, I, Expected[I]);
	};
	for (const auto Case : { FCase{ "fixed", KSparse }, FCase{ "idle", 0 }, FCase{ "rotate", KSparse, true },
		FCase{ "handoff", KSparse, false, true }, FCase{ "dense", KRows } })
	{
		FTimes Total{}, Delivery{}, Baseline{};
		const bool Dense = Case.Count == KRows;
		std::uint64_t Allocs{}, Frees{}, Inputs{}, Visited{}, Chunks{}, Writes{};
		for (std::size_t S = 0; S < KWarm + KSamples; ++S)
		{
			++Step;
			constexpr auto Width = KRows / KSparse;
			static_assert(std::gcd(3571u, Width) == 1);
			const FIndex Offset = Case.Rotate ? static_cast<FIndex>((S + 1) * 3571 % Width) : 0;
			const auto Id = [&](FIndex J) { return Dense ? J : J * Width + Offset; };
			const bool Takeover = Case.Handoff && S % 2 == 0;
			for (FIndex J = 0; J < Case.Count; ++J)
			{
				const auto I = Id(J);
				Samples[I] = Step * KRows + I + (Takeover && I == 0 ? KRows : 0);
			}
			const auto Previous = Grants[0];
			R.BeginFrame(Step);
			DirectR.BeginFrame(Step);
			FSelection Selection{};
			const auto Run = [&]<bool WithControl>()
			{
				auto& Path = WithControl ? Controlled : Direct;
				const auto Begin = FClock::now();
				if constexpr (WithControl)
				{
					// One of ten endpoints changes owner on every handoff step.
					if (Case.Handoff)
					{
						if (Takeover) { Override = Values.Bind(Endpoints[0], { 2, 2 }, 1); }
						else if (!Values.Revoke(Override)) { return false; }
						Grants[0] = Values.Grant(Takeover ? Override : Base);
					}
					if (!Values.BeginStep(Step)) { return false; }
					for (FIndex J = 0; J < Case.Count; ++J)
					{
						const auto I = Id(J);
						if (!Values.Submit(Grants[I], Step, 0, Samples[I])) { return false; }
					}
					if (!Values.Prepare() || Values.Changed().size() != Case.Count) { return false; }
				}
				if (!Dense)
				{
					for (FIndex J = 0; J < Case.Count; ++J)
					{
						const auto Slot = WithControl ? Values.Changed()[J] : Id(J);
						Selection[J].Entity = Path.Actors[Slot];
					}
				}
				const auto Prepared = FClock::now();
				const auto Read = [&](FIndex I) -> const FValue*
				{
					if constexpr (WithControl) { return Values.Read(Endpoints[I]); }
					else { return &Samples[I]; }
				};
				if (!Path.Execute(Dense, std::span{ Selection }.first(Dense ? 0u : Case.Count), Read)) { return false; }
				const auto Published = FClock::now();
				if constexpr (WithControl) { if (!Values.Commit()) { return false; } }
				const auto End = FClock::now();
				if (S >= KWarm)
				{
					(WithControl ? Total : Baseline)[S - KWarm] = Ns(Begin, End);
					if constexpr (WithControl) { Delivery[S - KWarm] = Ns(Begin, Prepared) + Ns(Published, End); }
				}
				return true;
			};
			const auto BeforeTick = FMemory::CaptureSnapshot();
			const bool Ok = S % 2 ? Run.operator()<true>() && Run.operator()<false>()
				: Run.operator()<false>() && Run.operator()<true>();
			const auto AfterTick = FMemory::CaptureSnapshot();
			MAHO_TEST_REQUIRE(C, Ok && Controlled.CheckWork(Case.Count) && Direct.CheckWork(Case.Count));
			const auto Work = Values.Stats();
			MAHO_TEST_REQUIRE(C, Work.Samples == Case.Count && Work.Endpoints == Case.Count
				&& Work.Bindings == Case.Count && Work.Contributions == Case.Count && !Work.Compositions);
			if (Case.Handoff)
			{
				FControlAccess Access;
				MAHO_TEST_REQUIRE(C, !Values.Authority().Resolve(Previous, Access)
					&& Values.Authority().Resolve(Grants[0], Access) && Access.Source.Low == (Takeover ? 2u : 1u));
			}
			if (S >= KWarm)
			{
				Allocs += AfterTick.TotalAllocCount - BeforeTick.TotalAllocCount;
				Frees += AfterTick.TotalFreeCount - BeforeTick.TotalFreeCount;
				Inputs += Work.Samples;
				Visited += Work.Bindings;
				Chunks += Controlled.Plan.Stats().BoundChunks;
				Writes += Controlled.Plan.Stats().Rows;
			}

			// Derive expected state without consulting the submitted or latched values.
			for (FIndex J = 0; J < Case.Count; ++J)
			{
				const auto I = Id(J);
				auto& Out = Expected[I];
				Out.Last = (Step + (Takeover && I == 0 ? 1u : 0u)) * KRows + I;
				Out.Total += Out.Last;
				++Out.Writes;
				if (!Dense) { MAHO_TEST_REQUIRE(C, Verify(I)); }
			}
		}
		MAHO_TEST_REQUIRE(C, !Allocs && !Frees);
		for (FIndex I = 0; I < KRows; ++I) { MAHO_TEST_REQUIRE(C, Verify(I)); }
		const auto Report = [&](const char* Path, FTimes& Times)
		{
			std::ranges::sort(Times);
			C.Report(std::format("controlScale case={} path={} active={} warm={} samples={} p50Ns={} p99Ns={} maxNs={}",
				Case.Name, Path, Case.Count, KWarm, KSamples, Times[(KSamples - 1) / 2],
				Times[(KSamples * 99 + 99) / 100 - 1], Times.back()));
		};
		Report("controlAndEcs", Total);
		Report("controlPrepareSelectCommit", Delivery);
		Report("ecsOnly", Baseline);
		C.Report(std::format("controlScale case={} submissions={} bindingVisits={} handoffs={} boundChunksEach={}"
			" writesEach={} allocsBoth={} freesBoth={} verifiedRowsEach={}", Case.Name, Inputs, Visited,
			Case.Handoff ? KSamples : 0, Chunks, Writes, Allocs, Frees, KRows));
	}
}

void CheckControlScale(FContext& C)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(C, Runtime.Initialize(C.GetArgc(), C.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(C, Service);
	auto* R = Service->CreateRegistry("ControlScale");
	auto* Direct = Service->CreateRegistry("ControlScaleDirect");
	MAHO_TEST_REQUIRE(C, R && Direct && R != Direct);
	Measure(C, *R, *Direct);
	MAHO_TEST_CHECK(C, Service->DestroyRegistry(Direct));
	MAHO_TEST_CHECK(C, Service->DestroyRegistry(R));
}
} // namespace

MAHO_TEST_CASE("World.ControlScale", CheckControlScale)
