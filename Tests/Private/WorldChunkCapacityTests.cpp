/// @file Independent capacity oracle and observable effects of changed chunk boundaries.
#include "TestFramework.h"

#include <ECS/IECS.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;

// The 16 KiB layout places the entity array after two counts, the owner
// pointer and the fixed stamp table. No private plugin headers are used.
constexpr std::size_t KEntityOffset = 2 * sizeof(std::uint32_t) + sizeof(void*)
	+ KMaxArchetypeComponents * sizeof(std::uint64_t);
struct FColumn
{
	std::uint32_t Size;
	std::uint32_t Alignment;
};

// Try each possible count from one upwards, placing arrays in an actual
// aligned scratch buffer. No production bound, padding formula or search.
std::size_t ReferenceCapacity(std::vector<FColumn> Columns)
{
	std::erase_if(Columns, [](FColumn C) { return C.Size == 0; });
	for (auto& C : Columns)
	{
		C.Alignment = (std::max)(C.Alignment, 16u);
	}
	std::ranges::sort(Columns, [](FColumn A, FColumn B)
	{
		return std::pair{ A.Alignment, A.Size } > std::pair{ B.Alignment, B.Size };
	});
	alignas(KChunkAlignment) std::byte Block[KChunkBytes];
	for (std::size_t Rows = 1; ; ++Rows)
	{
		const auto Offset = KEntityOffset + Rows * sizeof(FEntity);
		if (Offset > sizeof(Block))
		{
			return Rows - 1;
		}
		void* Next = Block + Offset;
		std::size_t Space = sizeof(Block) - Offset;
		for (const auto C : Columns)
		{
			if (C.Size > Space / Rows || !std::align(C.Alignment, Rows * C.Size, Next, Space))
			{
				return Rows - 1;
			}
			Next = static_cast<std::byte*>(Next) + Rows * C.Size;
			Space -= Rows * C.Size;
		}
	}
}

void CheckLayout(FContext& Context, IECSService& Service, const std::vector<FColumn>& Columns,
	std::size_t Expected, bool Reverse)
{
	const auto Capacity = ReferenceCapacity(Columns);
	MAHO_TEST_REQUIRE(Context, Capacity == Expected);
	auto* Registry = Service.CreateRegistry("ChunkCapacity");
	MAHO_TEST_REQUIRE(Context, Registry);
	std::vector<const void*> Tokens;
	for (std::size_t I = 0; I < Columns.size(); ++I)
	{
		Tokens.push_back(InternTypeToken(std::format("Capacity.Column.{}", I)));
	}
	std::sort(Tokens.begin(), Tokens.end());
	if (Reverse)
	{
		std::reverse(Tokens.begin(), Tokens.end());
	}
	std::vector<FComponentTypeDesc> Types;
	std::vector<std::vector<std::uint8_t>> Data(Columns.size());
	std::vector<const void*> Input;
	for (std::size_t I = 0; I < Columns.size(); ++I)
	{
		Types.push_back({ Tokens[I], Columns[I].Size, Columns[I].Alignment, "Capacity" });
		if (Capacity)
		{
			Data[I].resize(Columns[I].Size);
			Input.push_back(Data[I].empty() ? nullptr : Data[I].data());
		}
	}
	if (Capacity == 0)
	{
		MAHO_TEST_REQUIRE(Context, !Registry->CreateEntityRaw(Types, {}).IsValid()
			&& Registry->GetChunkCount() == 0 && Registry->GetEntityCount() == 0);
		MAHO_TEST_REQUIRE(Context, Service.DestroyRegistry(Registry));
		return;
	}

	std::vector<FEntity> Rows;
	for (std::size_t Row = 0; Row <= Capacity; ++Row)
	{
		for (std::size_t I = 0; I < Columns.size(); ++I)
		{
			std::ranges::fill(Data[I], static_cast<std::uint8_t>(I + Row + 1));
		}
		const auto Created = Registry->CreateEntityRaw(Types, Input);
		MAHO_TEST_REQUIRE(Context, Created.IsValid() && Registry->GetChunkCount() == (Row < Capacity ? 1u : 2u));
		Rows.push_back(Created);
	}
	std::vector<FEntityChunkView> Views;
	Registry->QueryChunksRaw({}, Views);
	MAHO_TEST_REQUIRE(Context, Views.size() == 2 && Views.front().Count() == Capacity && Views.back().Count() == 1);
	std::size_t Row = 0;
	for (const auto& View : Views)
	{
		const auto Base = reinterpret_cast<std::uintptr_t>(View.Entities) - KEntityOffset;
		MAHO_TEST_REQUIRE(Context, Base % KChunkAlignment == 0);
		std::vector<std::pair<std::uintptr_t, std::uintptr_t>> Intervals;
		for (std::size_t I = 0; I < Columns.size(); ++I)
		{
			const auto Start = reinterpret_cast<std::uintptr_t>(Registry->GetComponentConstRaw(View.Entities[0], Tokens[I]));
			if (Columns[I].Size == 0)
			{
				MAHO_TEST_REQUIRE(Context, Start == 0 && Registry->HasComponentRaw(View.Entities[0], Tokens[I]));
				continue;
			}
			const auto End = Start + Capacity * Columns[I].Size;
			MAHO_TEST_REQUIRE(Context, Start % (std::max)(Columns[I].Alignment, 16u) == 0
				&& Start >= Base + KEntityOffset + Capacity * sizeof(FEntity) && End <= Base + KChunkBytes);
			Intervals.emplace_back(Start, End);
		}
		std::ranges::sort(Intervals);
		for (std::size_t I = 1; I < Intervals.size(); ++I)
		{
			MAHO_TEST_REQUIRE(Context, Intervals[I - 1].second <= Intervals[I].first);
		}
		for (const auto Entity : View.GetEntities())
		{
			MAHO_TEST_REQUIRE(Context, Entity == Rows[Row]);
			for (std::size_t I = 0; I < Columns.size(); ++I)
			{
				if (Data[I].empty())
				{
					continue;
				}
				std::ranges::fill(Data[I], static_cast<std::uint8_t>(I + Row + 1));
				const auto* Actual = Registry->GetComponentConstRaw(Entity, Tokens[I]);
				MAHO_TEST_REQUIRE(Context, Actual && std::memcmp(Actual, Data[I].data(), Data[I].size()) == 0);
			}
			++Row;
		}
	}
	MAHO_TEST_REQUIRE(Context, Row == Rows.size() && Service.DestroyRegistry(Registry));
}

struct FValue { std::uint32_t X; };
struct FTag {};

void CheckMigration(FContext& Context, IECSRegistry& Registry)
{
	Registry.BeginFrame(1);
	constexpr std::size_t Capacity = 1342;
	std::array<FEntity, Capacity + 1> Rows;
	for (std::uint32_t I = 0; I < Rows.size(); ++I)
	{
		Rows[I] = Registry.CreateEntity(FValue{ I });
		MAHO_TEST_REQUIRE(Context, Rows[I].IsValid());
	}
	Registry.BeginFrame(2);
	MAHO_TEST_REQUIRE(Context, Registry.GetComponent<FValue>(Rows[Capacity - 1])
		&& Registry.Query().WithChanged<FValue>(1).Count() == Capacity);
	MAHO_TEST_REQUIRE(Context, Registry.ConfigureChanges(8));
	const auto Cursor = Registry.ReadChanges({}).Upper;
	const FComponentTypeDesc TooLarge{ InternTypeToken("Capacity.Large"), 16064, 64, "Large" };
	MAHO_TEST_REQUIRE(Context, !Registry.AddComponentRaw(Rows[1], TooLarge, nullptr)
		&& Registry.GetChunkCount() == 2 && !Registry.HasComponentRaw(Rows[1], TooLarge.TypeId)
		&& Registry.ReadChanges(Cursor).Status == EChangeStatusType::Ready);
	MAHO_TEST_REQUIRE(Context, Registry.AddTag<FTag>(Rows[1]) && Registry.PublishChanges());
	const auto Log = Registry.ReadChanges(Cursor);
	MAHO_TEST_REQUIRE(Context, Log.Status == EChangeStatusType::Ready && Log.First.size() == 2 && Log.Second.empty());
	const auto& Added = Log.First[0];
	const auto& Moved = Log.First[1];
	MAHO_TEST_REQUIRE(Context, Added.Type == EEntityChangeType::Added && Added.Entity == Rows[1]
		&& Added.Before.ChunkIndex == 0 && Added.Before.RowIndex == 1 && Added.After.RowIndex == 0
		&& Added.Before.ArchetypeId != Added.After.ArchetypeId);
	MAHO_TEST_REQUIRE(Context, Moved.Type == EEntityChangeType::Relocated && Moved.Entity == Rows[Capacity - 1]
		&& Moved.Before.ChunkIndex == 0 && Moved.Before.RowIndex == Capacity - 1
		&& Moved.After.ChunkIndex == 0 && Moved.After.RowIndex == 1);
	MAHO_TEST_REQUIRE(Context, Registry.RemoveComponent<FTag>(Rows[1]));
	for (std::size_t I = 0; I < Rows.size(); ++I)
	{
		FChangeLocation Location{};
		const auto* Value = std::as_const(Registry).GetComponent<FValue>(Rows[I]);
		const auto Expected = I == 1 ? Capacity - 1 : I == Capacity - 1 ? 1 : I % Capacity;
		MAHO_TEST_REQUIRE(Context, Value && Value->X == I && Registry.LocateEntity(Rows[I], Location)
			&& Location.ChunkIndex == I / Capacity && Location.RowIndex == Expected);
	}
}

void CheckCapacity(FContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "ECS" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	const auto Check = [&](const std::vector<FColumn>& Columns, std::size_t Rows, bool Reverse = false)
	{
		if (!Context.IsAborted())
		{
			CheckLayout(Context, *Service, Columns, Rows, Reverse);
		}
	};
	Check({}, 2014);
	Check(std::vector<FColumn>(32, { 0, 1 }), 2014);
	Check(std::vector<FColumn>(32, { 1, 1 }), 400);
	Check(std::vector<FColumn>(4, { 4, 4 }), 670);
	Check({ { 16096, 1 } }, 1);
	Check({ { 16097, 1 } }, 0);
	Check({ { (std::numeric_limits<std::uint32_t>::max)(), 1 }, { 1, 1 } }, 0);
	for (const bool Reverse : { false, true })
	{
		Check({ { 4, 4 }, { 64, 64 } }, 211, Reverse);
		Check({ { 4, 4 }, { 16064, 64 } }, 0, Reverse);
		Check({ { 1, 1 }, { 64, 64 }, { 4, 4 }, { 3, 1 }, { 32, 32 }, { 0, 1 } }, 143, Reverse);
	}
	if (!Context.IsAborted())
	{
		auto* Registry = Service->CreateRegistry("CapacityMigration");
		MAHO_TEST_REQUIRE(Context, Registry);
		CheckMigration(Context, *Registry);
		MAHO_TEST_REQUIRE(Context, Service->DestroyRegistry(Registry));
	}
}
} // namespace

MAHO_TEST_CASE("World.ChunkCapacity", CheckCapacity)
