/// @file Stable logical producer order, scoped ownership and recording limits.
#include "TestFramework.h"

#include <ECS/OrderedEntityCommands.h>
#include <Runtime/EngineRuntime.h>

#include <chrono>
#include <format>
#include <latch>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
struct FValue { int Value; };
struct FTag {};
struct alignas(16) FAligned { int Value; };

int Read(const IECSRegistry& Registry, FEntity Target)
{
	const auto* Value = Registry.GetComponent<FValue>(Target);
	return Value ? Value->Value : -1;
}

void CheckRaw(Test::FCaseContext& Context, IECSRegistry& Registry, FEntity Target, FWorkerPool& Pool)
{
	FEntityCommandBuffer Raw(2);
	for (auto Slot : { 0u, 1u })
	{
		MAHO_TEST_REQUIRE(Context, Raw.AsParallelWriter(Slot).AddComponent(Target, FValue{ 111 }));
		MAHO_TEST_REQUIRE(Context, Raw.AsParallelWriter(1u - Slot).AddComponent(Target, FValue{ 222 }));
		Registry.Playback(Raw);
		MAHO_TEST_CHECK(Context, Read(Registry, Target) == (Slot == 0 ? 222 : 111));
	}
	{
		auto Writer = Raw.AsParallelWriter(0);
		MAHO_TEST_REQUIRE(Context, Writer.AddComponent(Target, FValue{ 333 }));
		MAHO_TEST_CHECK(Context, !Raw.CanPlayback());
		Registry.Playback(Raw);
		MAHO_TEST_CHECK(Context, Read(Registry, Target) == 111);
	}
	MAHO_TEST_REQUIRE(Context, Raw.CanPlayback() && Raw.CommandCount() == 1);
	Registry.Playback(Raw);
	MAHO_TEST_CHECK(Context, Read(Registry, Target) == 333);
	MAHO_TEST_REQUIRE(Context, Raw.AsParallelWriter(0).AddComponent(Target, FValue{ 444 }));
	MAHO_TEST_CHECK(Context, !Raw.AsParallelWriter(2).DestroyEntity(Target));
	Registry.Playback(Raw);
	MAHO_TEST_CHECK(Context, Read(Registry, Target) == 333 && !Raw.CanPlayback() && Raw.CommandCount() == 1);
	Raw.Clear();
	MAHO_TEST_CHECK(Context, Raw.CanPlayback() && Raw.Empty());

	FEntityCommandBuffer Small(1);
	MAHO_TEST_CHECK(Context, !Small.AsParallelWriter(Pool).IsValid());
	FWorkerPool OtherPool(1);
	FEntityCommandBuffer Bound(Pool);
	MAHO_TEST_CHECK(Context, !Bound.AsParallelWriter(OtherPool).IsValid());
	Bound.Clear();
	{
		auto Writer = Bound.AsParallelWriter(Pool);
		MAHO_TEST_REQUIRE(Context, Writer.IsValid());
		bool bRefused = false;
		std::thread External([&]
		{
			auto Duplicate = Bound.AsParallelWriter(Pool);
			bRefused = !Duplicate.IsValid() && !Duplicate.DestroyEntity(Target) && !Writer.DestroyEntity(Target);
		});
		External.join();
		MAHO_TEST_CHECK(Context, bRefused);
	}
	MAHO_TEST_CHECK(Context, Bound.Empty() && !Bound.CanPlayback());
}

void CheckAdmission(Test::FCaseContext& Context, IECSRegistry& Registry, FEntity Target)
{
	constexpr FEcbSource A{ 1, 0, 9 }, B{ 2, 0, 0 };
	const FEcbSource Duplicates[]{ A, A };
	FOrderedEntityCommands Invalid(Duplicates);
	MAHO_TEST_CHECK(Context, !Invalid.IsValid() && !Invalid.TryPlayback(Registry));
	FOrderedEntityCommands Empty({});
	MAHO_TEST_CHECK(Context, Empty.TryPlayback(Registry));
	const FEcbSource Both[]{ A, B };
	FOrderedEntityCommands Plan(Both);
	MAHO_TEST_CHECK(Context, !Plan.Record({ 1, 2, 3 }).IsValid());
	MAHO_TEST_REQUIRE(Context, Plan.Record(A).IsValid() && Plan.Record(B).IsValid());
	MAHO_TEST_CHECK(Context, !Plan.TryPlayback(Registry));
	Plan.Clear();
	{
		auto Writer = Plan.Record(A);
		MAHO_TEST_REQUIRE(Context, Writer.AddComponent(Target, FValue{ 123 }));
		bool bRefused = false;
		std::thread Overlap([&] { bRefused = !Plan.Record(A).AddComponent(Target, FValue{ 456 }); });
		Overlap.join();
		MAHO_TEST_CHECK(Context, bRefused);
	}
	MAHO_TEST_REQUIRE(Context, Plan.Record(B).IsValid());
	MAHO_TEST_CHECK(Context, !Plan.TryPlayback(Registry) && Read(Registry, Target) == 333);
	Plan.Clear();
	MAHO_TEST_REQUIRE(Context, Plan.Record(A).AddComponent(Target, FValue{ 555 }));
	MAHO_TEST_CHECK(Context, !Plan.TryPlayback(Registry));
	{
		auto Writer = Plan.Record(B);
		MAHO_TEST_REQUIRE(Context, Writer.IsValid());
		MAHO_TEST_CHECK(Context, !Plan.TryPlayback(Registry));
	}
	MAHO_TEST_CHECK(Context, !Plan.Record(A).IsValid());
	MAHO_TEST_CHECK(Context, !Plan.TryPlayback(Registry) && Read(Registry, Target) == 333);
	Plan.Clear();
	MAHO_TEST_REQUIRE(Context, Plan.Record(A).IsValid());
	MAHO_TEST_REQUIRE(Context, Plan.Record(B).IsValid());
	MAHO_TEST_REQUIRE(Context, Plan.TryPlayback(Registry));

	constexpr std::uint32_t Bytes = sizeof(FComponentTypeDesc) + sizeof(FValue);
	FOrderedEntityCommands Limited(Both, { Bytes, 2 });
	{
		auto Writer = Limited.Record(A);
		MAHO_TEST_REQUIRE(Context, Writer.AddComponent(Target, FValue{ 777 }));
		MAHO_TEST_CHECK(Context, !Writer.AddTag<FTag>(Target));
	}
	MAHO_TEST_REQUIRE(Context, Limited.Record(B).IsValid());
	MAHO_TEST_CHECK(Context, !Limited.TryPlayback(Registry) && Read(Registry, Target) == 333);
	FEntityCommandBuffer HeaderLimit(1, { 0, 1 });
	MAHO_TEST_REQUIRE(Context, HeaderLimit.AsParallelWriter(0).CreateEntity());
	MAHO_TEST_CHECK(Context, !HeaderLimit.AsParallelWriter(0).DestroyEntity(Target));
	MAHO_TEST_CHECK(Context, !HeaderLimit.CanPlayback() && HeaderLimit.CommandCount() == 1);

	constexpr auto Payload = EcbAlignUp(sizeof(FComponentTypeDesc) * 3 + sizeof(FValue), alignof(FAligned))
		+ sizeof(FAligned);
	for (std::uint32_t Capacity : { std::uint32_t(Payload - 1), std::uint32_t(Payload) })
	{
		FEntityCommandBuffer Aligned(1, { Capacity, 1 });
		const bool Accepted = Aligned.AsParallelWriter(0).CreateEntity(FValue{ 9 }, FTag{}, FAligned{ 23 });
		MAHO_TEST_REQUIRE(Context, Accepted == (Capacity == Payload));
		const auto Before = Registry.GetEntityCount();
		Registry.Playback(Aligned);
		MAHO_TEST_CHECK(Context, Registry.GetEntityCount() == Before + (Accepted ? 1u : 0u));
	}
	int Found = 0;
	Registry.Query().WithAll<FTag>().ForEach([&](const FValue& Value, const FAligned& Aligned)
	{
		if (Value.Value == 9 && Aligned.Value == 23)
		{
			++Found;
		}
	});
	MAHO_TEST_CHECK(Context, Found == 1);

	// A later stream must observe earlier structural operations. After a
	// destroy, writes to the stale target retain the registry's no-op rule.
	const auto Temporary = Registry.CreateEntity(FValue{ 0 });
	MAHO_TEST_REQUIRE(Context, Temporary.IsValid());
	MAHO_TEST_REQUIRE(Context, Plan.Record(B).RemoveComponent<FTag>(Temporary));
	MAHO_TEST_REQUIRE(Context, Plan.Record(A).AddTag<FTag>(Temporary));
	MAHO_TEST_REQUIRE(Context, Plan.TryPlayback(Registry) && !Registry.HasComponent<FTag>(Temporary));
	MAHO_TEST_REQUIRE(Context, Plan.Record(B).AddComponent(Temporary, FValue{ 123 }));
	MAHO_TEST_REQUIRE(Context, Plan.Record(A).DestroyEntity(Temporary));
	MAHO_TEST_REQUIRE(Context, Plan.TryPlayback(Registry) && !Registry.IsAlive(Temporary));
}

void CheckSchedule(Test::FCaseContext& Context, IECSRegistry& Registry, FEntity Target)
{
	// Each successive key must overwrite the previous one, including within
	// one stream. Reverse the physical order and change the number of workers.
	constexpr FEcbSource Keys[]{ { 2, 1, 3 }, { 2, 1, 2 }, { 2, 0, 99 }, { 1, 9, 9 } };
	FOrderedEntityCommands Plan(Keys);
	for (std::uint32_t Workers : { 1u, 2u, 4u })
	{
		FWorkerPool Pool(Workers);
		for (bool bReverse : { false, true })
		{
			constexpr std::size_t Count = std::size(Keys);
			std::latch Done(Count);
			struct FJob
			{
				FOrderedEntityCommands* Commands;
				FEcbSource Key;
				FEntity Entity;
				int Value;
				std::latch* Done;
			};
			FJob Jobs[Count]{};
			MAHO_TEST_REQUIRE(Context, Registry.AddComponent(Target, FValue{ 0 }));
			const auto Start = FClock::now();
			for (std::size_t I = 0; I < Count; ++I)
			{
				const auto Index = bReverse ? Count - 1 - I : I;
				Jobs[I] = { &Plan, Keys[Index], Target, Index == 0 ? 222 : 111, &Done };
				Pool.Enqueue({ [](void* State)
				{
					const auto& Job = *static_cast<const FJob*>(State);
					{
						auto Writer = Job.Commands->Record(Job.Key);
						Writer.AddComponent(Job.Entity, FValue{ 10 });
						Writer.AddComponent(Job.Entity, FValue{ Job.Value });
					}
					Job.Done->count_down();
				}, &Jobs[I] });
			}
			Done.wait();
			const auto Recorded = FClock::now();
			MAHO_TEST_REQUIRE(Context, Plan.Ready());
			const auto Checked = FClock::now();
			MAHO_TEST_REQUIRE(Context, Plan.TryPlayback(Registry));
			const auto Played = FClock::now();
			MAHO_TEST_CHECK(Context, Read(Registry, Target) == 222);
			MAHO_TEST_CHECK(Context, !Plan.Ready());
			Context.Report(std::format("commandOrder workers={} reverse={} recordAndWaitUs={} readyUs={} submitUs={}",
				Workers, bReverse, std::chrono::duration<double, std::micro>(Recorded - Start).count(),
				std::chrono::duration<double, std::micro>(Checked - Recorded).count(),
				std::chrono::duration<double, std::micro>(Played - Checked).count()));
		}
	}
}

void CheckCommandOrder(Test::FCaseContext& Context)
{
	struct FFixture
	{
		FEngineRuntime Runtime;
		~FFixture() { Runtime.Shutdown(); }
	} Fixture;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Fixture.Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	auto* Registry = Service->CreateRegistry("CommandOrder");
	MAHO_TEST_REQUIRE(Context, Registry);
	const auto Target = Registry->CreateEntity(FValue{ 0 });
	MAHO_TEST_REQUIRE(Context, Target.IsValid());
	CheckRaw(Context, *Registry, Target, *Fixture.Runtime.GetWorkerPool());
	CheckAdmission(Context, *Registry, Target);
	CheckSchedule(Context, *Registry, Target);
	MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
}
} // namespace

MAHO_TEST_CASE("World.CommandOrder", CheckCommandOrder)
