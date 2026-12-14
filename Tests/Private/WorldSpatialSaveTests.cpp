/// @file Logical save chains, immutable readers, real ECS rebind and incremental cost.
#include "TestFramework.h"

#include <Core/Memory/Memory.h>
#include <Core/Task/WorkerPool.h>
#include <GameWorld/SpatialSaveObjects.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <latch>

namespace
{
using namespace Maho;
using FContext = Test::FCaseContext;
using FDirectory = FSpatialSaveDirectory;
using FRow = FSpatialObjectState;
using FBytes = std::vector<std::byte>;
using FClock = std::chrono::steady_clock;
using enum ESpatialSaveType;
namespace FS = std::filesystem;
constexpr FEntityGuid KWorld{ 19, 71 }, KA{ 1, 1 }, KB{ 1, 2 }, KC{ 1, 3 };

FRow Make(FEntityGuid Id, FVec3d Position = {})
{
	FRow Row;
	Row.Id = Id;
	Row.Position = Position;
	(void)TryWorldCell({}, Position, Row.Cell);
	return Row;
}

bool Equal(const FDirectory& A, const FDirectory& B)
{
	if (A.Revision() != B.Revision() || A.Ordered().size() != B.Ordered().size()) { return false; }
	auto It = B.Ordered().begin();
	for (const auto& Entry : A.Ordered())
	{
		if (*Entry.second != *(It++)->second) { return false; }
	}
	return true;
}

void CheckBatch(FContext& Context)
{
	auto A = Make(KA, { -256.000001, 3, 1000000000.000001 });
	auto B = Make(KB);
	auto C = Make(KC);
	A.References = { KB };
	B.Parent = KA;
	C.Parent = KB;
	C.References = { KA, KB };
	C.WeakReferences = { { 7, 42 } };
	FDirectory Main(KWorld), Other(KWorld);
	MAHO_TEST_REQUIRE(Context, Main.Apply(std::array{ B, C, A }) && Other.Apply(std::array{ A, B, C }));
	MAHO_TEST_CHECK(Context, Main.Revision() == 1 && Main.DirtyCount() == 3);
	MAHO_TEST_REQUIRE(Context, Main.Apply(std::array{ A }) && Main.Revision() == 1);
	auto Full = Main.BeginSave(Baseline);
	auto Ordered = Other.BeginSave(Baseline);
	MAHO_TEST_REQUIRE(Context, Full && Ordered && Full->Bytes == Ordered->Bytes);
	MAHO_TEST_REQUIRE(Context, !Other.Acknowledge(Full) && Main.Acknowledge(Full) && Other.Acknowledge(Ordered));
	MAHO_TEST_CHECK(Context, !Main.BeginSave(Delta) && !Main.Acknowledge(Full));
	std::vector<FEntityGuid> Seen;
	Main.ForEachReferrer(KB, [&](auto Id) { Seen.push_back(Id); });
	MAHO_TEST_CHECK(Context, (Seen == std::vector{ KA, KC }));
	Seen.clear();
	Main.ForEachChild(KA, [&](auto Id) { Seen.push_back(Id); });
	MAHO_TEST_CHECK(Context, Seen == std::vector{ KB });
	const auto Old = Main.Find(KB);
	auto Invalid = A;
	Invalid.Parent = KC;
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ Invalid }));
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ A, A }));
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ B }, std::array{ KB }));
	MAHO_TEST_CHECK(Context, !Main.Apply({}, std::array{ KWorld }));
	MAHO_TEST_CHECK(Context, !Main.Apply({}, std::array{ KB }));
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ B, C }, std::array{ KA }));
	Invalid = A;
	Invalid.References = { KC, KB };
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ Invalid }));
	Invalid.References = { KB, KB };
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ Invalid }));
	Invalid.References = { KWorld };
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ Invalid }));
	Invalid.References = { KB };
	Invalid.WeakReferences = { KB };
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ Invalid }));
	Invalid = B;
	Invalid.Cell.Z = 1;
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ Invalid }));
	Invalid = C;
	Invalid.Local.Scale.X = std::numeric_limits<float>::infinity();
	MAHO_TEST_CHECK(Context, !Main.Apply(std::array{ Invalid }));
	MAHO_TEST_REQUIRE(Context, Main.DirtyCount() == 0 && Main.Find(KB) == Old && Equal(Main, Other));

	B.Parent = {};
	A.References.clear();
	C.Parent = KA;
	C.References = { KA };
	FDirectory::FBatch Batch, Stale;
	MAHO_TEST_REQUIRE(Context, Main.Prepare(std::array{ B }, {}, Stale));
	MAHO_TEST_REQUIRE(Context, Main.Prepare(std::array{ C, A }, std::array{ KB }, Batch) && Batch.ChangeCount() == 3);
	MAHO_TEST_CHECK(Context, !Other.Commit(Batch) && Main.Find(KB) == Old);
	const auto Before = FMemory::CaptureSnapshot();
	const bool Ok = Main.Commit(Batch);
	const auto After = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Ok && Before.TotalAllocCount == After.TotalAllocCount);
	MAHO_TEST_CHECK(Context, !Main.Commit(Batch) && !Main.Commit(Stale));
	MAHO_TEST_CHECK(Context, !Main.Find(KB) && Old->Parent == KA && Main.Revision() == 2);
	Seen.clear();
	Main.ForEachReferrer(KB, [&](auto Id) { Seen.push_back(Id); });
	Main.ForEachChild(KB, [&](auto Id) { Seen.push_back(Id); });
	Main.ForEachChild(KA, [&](auto Id) { Seen.push_back(Id); });
	MAHO_TEST_CHECK(Context, Seen == std::vector{ KC });
	auto Changes = Main.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Changes && Changes->RecordCount == 3 && Other.Restore(Changes->Bytes));
	MAHO_TEST_REQUIRE(Context, Main.Acknowledge(Changes) && Equal(Main, Other));
	MAHO_TEST_REQUIRE(Context, Main.Prepare(std::array{ B }, {}, Batch));
	auto Compacted = Other.BeginSave(Baseline);
	MAHO_TEST_REQUIRE(Context, Compacted && Main.Restore(Compacted->Bytes) && !Main.Commit(Batch));
	MAHO_TEST_REQUIRE(Context, Main.Apply(std::array{ B }));
	MAHO_TEST_CHECK(Context, Main.Find(KB) != Old && Old->Parent == KA && !Main.Find(KB)->Parent.IsValid());
}

struct FSlot
{
	FS::path Path = FS::temp_directory_path() / std::format("maho-spatial-{}", FClock::now().time_since_epoch().count());
	bool Created = FS::create_directory(Path);
	~FSlot()
	{
		std::error_code Error;
		if (Created) { FS::remove_all(Path, Error); }
	}

	static FBytes Load(const FS::path& Name)
	{
		std::ifstream In(Name, std::ios::binary | std::ios::ate);
		if (!In || In.tellg() < 0) { return {}; }
		FBytes Result(static_cast<std::size_t>(In.tellg()));
		In.seekg(0);
		In.read(reinterpret_cast<char*>(Result.data()), static_cast<std::streamsize>(Result.size()));
		return In ? Result : FBytes{};
	}

	// Separate files per revision. The previous recoverable chain is never opened for writing.
	static bool Write(const FS::path& Name, const FBytes& Bytes)
	{
		std::ofstream Out(Name, std::ios::binary);
		Out.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
		Out.close();
		return Out && Load(Name) == Bytes;
	}
};

void Seal(FBytes& Bytes)
{
	Bytes.resize(Bytes.size() - 8);
	AssetContainerDetail::AppendU64(Bytes, SpatialSaveDetail::Hash(Bytes));
}

void CheckGraphAndBounds(FContext& Context)
{
	// Reverse order forces a single long walk from leaf to root.
	constexpr std::size_t Depth = 4096;
	std::vector<FRow> Chain;
	for (std::size_t I = 1; I <= Depth; ++I)
	{
		auto& Node = Chain.emplace_back(Make({ 4, I }));
		if (I < Depth) { Node.Parent = { 4, I + 1 }; }
	}
	FDirectory Source(KWorld), Loaded(KWorld);
	MAHO_TEST_REQUIRE(Context, Source.Apply(Chain));
	auto Root = Chain.back();
	Root.Parent = Chain.front().Id;
	MAHO_TEST_CHECK(Context, !Source.Apply(std::array{ Root }));
	MAHO_TEST_CHECK(Context, !Source.Apply(std::array{ Chain.front() }, std::array{ Chain[1].Id }));
	const auto Full = Source.BeginSave(Baseline);
	MAHO_TEST_REQUIRE(Context, Full && Loaded.Restore(Full->Bytes));
	const auto Reader = Loaded.Find(Chain.back().Id);
	auto Bad = Full->Bytes;
	const auto First = Bad.begin() + SpatialSaveDetail::KHeaderBytes;
	std::copy_n(First, 16, First + SpatialSaveDetail::KObjectBytes);
	Seal(Bad);
	MAHO_TEST_CHECK(Context, !Loaded.Restore(Bad));
	Bad = Full->Bytes;
	// Rebuild a syntactically valid cycle by replacing the final root's parent.
	std::copy_n(Bad.begin() + SpatialSaveDetail::KHeaderBytes, 16,
		Bad.end() - SpatialSaveDetail::KTrailerBytes - SpatialSaveDetail::KObjectBytes + 92);
	Seal(Bad);
	MAHO_TEST_CHECK(Context, !Loaded.Restore(Bad) && Loaded.Find(Chain.back().Id) == Reader && Equal(Loaded, Source));
	Bad = Full->Bytes;
	std::fill_n(Bad.begin() + 76, 8, std::byte{ 0xff });
	Seal(Bad);
	MAHO_TEST_REQUIRE(Context, Loaded.Restore(Bad));
	MAHO_TEST_CHECK(Context, Loaded.Revision() == (std::numeric_limits<std::uint64_t>::max)()
		&& !Loaded.Apply(std::array{ Make(KB) }) && !Loaded.Find(KB) && Loaded.DirtyCount() == 0);

	// Alter a pending baseline, abort a deletion, then reinsert before its
	// successful acknowledgement. The next delta must recreate the logical row.
	MAHO_TEST_REQUIRE(Context, Loaded.Restore(Full->Bytes) && Source.Apply({}, std::array{ Chain.front().Id }));
	MAHO_TEST_REQUIRE(Context, Source.Acknowledge(Full) && Source.DirtyCount() == 1);
	auto Delete = Source.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Delete && Delete->Bytes.size() == 120 && Source.Cancel(Delete));
	MAHO_TEST_REQUIRE(Context, Source.Apply(std::array{ Chain.front() }) && Source.DirtyCount() == 0);
	MAHO_TEST_REQUIRE(Context, Source.Apply({}, std::array{ Chain.front().Id }));
	Delete = Source.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Delete && Source.Apply(std::array{ Chain.front() }) && Source.Acknowledge(Delete));
	MAHO_TEST_REQUIRE(Context, Loaded.Restore(Delete->Bytes) && !Loaded.Find(Chain.front().Id));
	auto Recreate = Source.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Recreate && Source.Acknowledge(Recreate)
		&& Loaded.Restore(Recreate->Bytes) && Equal(Loaded, Source));
}

void CheckStorage(FContext& Context)
{
	FSlot Slot;
	MAHO_TEST_REQUIRE(Context, Slot.Created);
	auto A = Make(KA);
	A.State = { 1, 3, 5 };
	auto B = Make(KB);
	B.Parent = KA;
	FDirectory Source(KWorld), Loaded(KWorld), Fork(KWorld);
	MAHO_TEST_REQUIRE(Context, Source.Apply(std::array{ B, A }) && !Source.BeginSave(Delta));
	auto Base = Source.BeginSave(Baseline);
	MAHO_TEST_REQUIRE(Context, Base && FSlot::Write(Slot.Path / "base", Base->Bytes));
	MAHO_TEST_REQUIRE(Context, Source.Acknowledge(Base) && Loaded.Restore(FSlot::Load(Slot.Path / "base")));
	const auto First = Loaded.Find(KA);
	MAHO_TEST_REQUIRE(Context, First && *First == A);
	MAHO_TEST_CHECK(Context, !FDirectory(KA).Restore(Base->Bytes));
	MAHO_TEST_CHECK(Context, !(FDirectory(KWorld, { {}, 1 }).Restore(Base->Bytes)));
	MAHO_TEST_CHECK(Context, !FDirectory(FEntityGuid{}).BeginSave(Baseline));
	MAHO_TEST_REQUIRE(Context, Fork.Apply(std::array{ Make(KA), B }));
	const auto Other = Fork.BeginSave(Baseline);
	MAHO_TEST_REQUIRE(Context, Other && Fork.Acknowledge(Other));
	A.State[0] = 2;
	MAHO_TEST_REQUIRE(Context, Source.Apply(std::array{ A }));
	A.State[0] = 3;
	MAHO_TEST_REQUIRE(Context, Source.Apply(std::array{ A }) && Source.DirtyCount() == 1);
	const auto Write = Source.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Write && Write->RecordCount == 1 && !Source.BeginSave(Baseline));
	MAHO_TEST_REQUIRE(Context, !FSlot::Write(Slot.Path / "missing" / "delta", Write->Bytes));
	MAHO_TEST_CHECK(Context, Source.SavedRevision() == 1 && Source.DirtyCount() == 1 && !Source.Restore(Base->Bytes));
	MAHO_TEST_CHECK(Context, FSlot::Load(Slot.Path / "base") == Base->Bytes);
	A.State[0] = 1; // Return to the pre-save value while an older image is in flight.
	MAHO_TEST_REQUIRE(Context, Source.Apply(std::array{ A }) && Source.DirtyCount() == 1);
	MAHO_TEST_REQUIRE(Context, FSlot::Write(Slot.Path / "delta", Write->Bytes) && Source.Acknowledge(Write));
	MAHO_TEST_CHECK(Context, Source.SavedRevision() == 3 && Source.DirtyCount() == 1);
	MAHO_TEST_CHECK(Context, !Fork.Restore(Write->Bytes) && !FDirectory(KWorld).Restore(Write->Bytes));
	for (std::size_t Cut = 0; Cut < Write->Bytes.size(); ++Cut)
	{
		MAHO_TEST_REQUIRE(Context, !Loaded.Restore(std::span(Write->Bytes).first(Cut)));
	}
	auto Broken = Write->Bytes;
	Broken[Broken.size() - 9] ^= std::byte{ 42 };
	MAHO_TEST_CHECK(Context, !Loaded.Restore(Broken));
	// Recompute valid checksums to exercise the decoder independently of bit-rot detection.
	for (const auto Offset : { 0u, 4u, 8u, 84u, 108u, 112u, 184u, 248u })
	{
		Broken = Write->Bytes;
		Broken.at(Offset) ^= std::byte{ 0xff };
		Seal(Broken);
		MAHO_TEST_CHECK_MSG(Context, !Loaded.Restore(Broken), std::format("offset={}", Offset));
	}
	Broken = Write->Bytes;
	Broken.insert(Broken.end() - 8, std::byte{});
	Seal(Broken);
	MAHO_TEST_CHECK(Context, !Loaded.Restore(Broken));
	MAHO_TEST_CHECK(Context, Loaded.Find(KA) == First && Loaded.Revision() == 1 && Loaded.DirtyCount() == 0);
	MAHO_TEST_REQUIRE(Context, Loaded.Restore(FSlot::Load(Slot.Path / "delta")) && !Loaded.Restore(Write->Bytes));
	MAHO_TEST_CHECK(Context, Loaded.Find(KA)->State[0] == 3 && First->State[0] == 1);
	auto Retry = Source.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Retry && Source.Cancel(Retry) && !Source.Acknowledge(Retry));
	auto Retried = Source.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Retried && Retried->Bytes == Retry->Bytes && !Source.Acknowledge(Retry));
	MAHO_TEST_REQUIRE(Context, Loaded.Restore(Retried->Bytes) && Source.Acknowledge(Retried) && Equal(Loaded, Source));

	// Create then delete cancels the record, while preserving the revision advance.
	MAHO_TEST_REQUIRE(Context, Source.Apply(std::array{ Make(KC) }) && Source.Apply({}, std::array{ KC }));
	auto Empty = Source.BeginSave(Delta);
	MAHO_TEST_REQUIRE(Context, Empty && Empty->RecordCount == 0 && Source.DirtyCount() == 0);
	MAHO_TEST_CHECK(Context, Loaded.Restore(Empty->Bytes) && Source.Acknowledge(Empty) && Equal(Loaded, Source));
}

// Project-owned version, timer, pseudo-random stream and queued commands.
// Identical spatial poses alone cannot establish continuation equivalence.
bool ValidGame(const FRow& Row)
{
	return Row.Id == KA ? Row.State.size() == 5 && Row.State[0] == 1 && Row.State[1] <= 4 : Row.State.empty();
}

void CheckEcs(FContext& Context, IGameWorld& World)
{
	using FBridge = FSpatialObjectBridge;
	auto* Service = GetECSService();
	MAHO_TEST_REQUIRE(Context, Service);
	auto* Live = World.GetRegistry();
	auto* Rebound = Service->CreateRegistry("SpatialRestore");
	MAHO_TEST_REQUIRE(Context, Live && Rebound);
	FWorldObjects Original, Reloaded;
	FDirectory Source(KWorld, {}, ValidGame), Mirror(KWorld, {}, ValidGame), Log(KWorld, {}, ValidGame);
	const FWorldOriginState Origin{ { 1000000000.125, -1024.0, -512.0 } };
	const auto Root = World.CreateEntity(FTransformComponent{ { 2, 3, 4 }, { 0, 0, 0.5f }, { 2, 1, 3 } });
	const auto Extra = World.CreateEntity(FTransformComponent{ { 2, 3, 4 }, {}, { 1, 1, 2 } });
	const auto Child = World.CreateEntity(FTransformComponent{});
	const auto Unloaded = World.CreateEntity(FTransformComponent{ { 0, 0, -0.25f } });
	MAHO_TEST_REQUIRE(Context, Original.Add(World, KA, "root", { Root, Extra })
		&& Original.Add(World, KB, "child", { Child }) && Original.Add(World, KC, "away", { Unloaded }));
	MAHO_TEST_REQUIRE(Context, Original.Attach(World, Child, Root, { { 1, 0, 2 }, { 0, 0.3f, 0 } }));
	MAHO_TEST_REQUIRE(Context, FBridge::Capture(Source, Original, *Live, Origin, std::array{ KC, KB, KA },
		[](auto Id, auto& Data)
		{
			if (Id == KA) { Data = { 1, 2, 99, 7, 8 }; }
			return true;
		}));
	MAHO_TEST_REQUIRE(Context, Original.Destroy(World, Unloaded));
	const auto Offline = Source.Find(KC);
	MAHO_TEST_REQUIRE(Context, Offline && Offline->Position.Z == -512.25 && Source.DirtyCount() == 3);
	MAHO_TEST_CHECK(Context, !FBridge::Capture(Source, Original, *Live, Origin, std::array{ KA, KC }));
	const auto Full = Source.BeginSave(Baseline);
	MAHO_TEST_REQUIRE(Context, Full && Source.Acknowledge(Full) && Mirror.Restore(Full->Bytes)
		&& Log.Restore(Full->Bytes) && Equal(Source, Mirror));
	auto InvalidGame = *Source.Find(KA);
	InvalidGame.State[0] = 2;
	MAHO_TEST_CHECK(Context, !Source.Apply(std::array{ InvalidGame }));
	auto Bad = Full->Bytes;
	// First record has one additional part and no references.
	Bad.at(SpatialSaveDetail::KHeaderBytes + SpatialSaveDetail::KObjectBytes
		+ SpatialSaveDetail::KPoseBytes) = std::byte{ 2 };
	Seal(Bad);
	MAHO_TEST_CHECK(Context, !Mirror.Restore(Bad) && Equal(Mirror, Source));

	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(Rebound));
	const auto NewChild = World.CreateEntity();
	const auto NewExtra = World.CreateEntity(FTransformComponent{});
	const auto NewRoot = World.CreateEntity(FTransformComponent{ { 7, 0, 0 } });
	MAHO_TEST_REQUIRE(Context, Reloaded.Add(World, KB, "child", { NewChild })
		&& Reloaded.Add(World, KA, "root", { NewRoot, NewExtra }));
	MAHO_TEST_REQUIRE(Context, NewRoot != Root && !World.IsAlive(Child) && Rebound->ConfigureChanges(16));
	const auto Before = Rebound->ReadChanges({}).Upper;
	MAHO_TEST_REQUIRE(Context, !FBridge::RestoreResident(Mirror, Reloaded, *Rebound, Origin));
	MAHO_TEST_CHECK(Context, Rebound->ReadChanges(Before).Upper == Before
		&& !Reloaded.Find(KB)->Parent.IsValid() && Reloaded.Find(KA)->Children.empty()
		&& std::as_const(World).GetComponent<FTransformComponent>(NewRoot)->Position.X == 7);
	MAHO_TEST_REQUIRE(Context, World.AddComponent(NewChild, FTransformComponent{}));
	MAHO_TEST_CHECK(Context, !FBridge::RestoreResident(Mirror, Reloaded, *Rebound, {}));
	MAHO_TEST_CHECK(Context, !FBridge::RestoreResident(Mirror, Reloaded, *Live, Origin));
	MAHO_TEST_CHECK(Context, !FBridge::Capture(Mirror, Reloaded, *Live, Origin, std::array{ KA }));
	MAHO_TEST_REQUIRE(Context, FBridge::RestoreResident(Mirror, Reloaded, *Rebound, Origin));
	MAHO_TEST_CHECK(Context, Reloaded.Find(KB)->Parent == KA && Reloaded.Find(KA)->Children == std::vector{ KB }
		&& Reloaded.Find(KB)->Local.Position.Z == 2 && std::as_const(World).GetComponent<FTransformComponent>(NewExtra)->Scale.Z == 2);
	MAHO_TEST_REQUIRE(Context, FBridge::Capture(Mirror, Reloaded, *Rebound, Origin, std::array{ KB, KA })
		&& Equal(Mirror, Source) && Mirror.DirtyCount() == 0);

	const auto Step = [&](FDirectory& Dir, FWorldObjects& Objects, IECSRegistry* Registry,
		FEntity Parent, std::vector<std::uint8_t>& Events)
	{
		if (!World.SetActiveRegistry(Registry)) { return false; }
		auto State = Dir.Find(KA)->State;
		State[2] = static_cast<std::uint8_t>(State[2] * 17u + 11u);
		if (State[1] == 0)
		{
			Events.push_back(State[3]);
			State[3] = State[4];
			State[4] = State[2];
			State[1] = 4;
		}
		--State[1];
		if (!Objects.SetVector(World, Parent, &FTransformComponent::Position,
			{ static_cast<float>(State[2]), 1, static_cast<float>(State[3]) })) { return false; }
		return FBridge::Capture(Dir, Objects, *Registry, Origin, std::array{ KB, KA },
			[&](auto Id, auto& Bytes)
			{
				if (Id == KA) { Bytes = State; }
				return true;
			});
	};
	std::vector<std::uint8_t> Expected, Observed;
	for (unsigned I = 0; I < 32; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Step(Source, Original, Live, Root, Expected)
			&& Step(Mirror, Reloaded, Rebound, NewRoot, Observed));
		const auto A = Source.BeginSave(Delta);
		const auto B = Mirror.BeginSave(Delta);
		MAHO_TEST_REQUIRE(Context, A && B && A->Bytes == B->Bytes && A->RecordCount == 2 && Log.Restore(A->Bytes));
		MAHO_TEST_REQUIRE(Context, Equal(Source, Log) && Equal(Source, Mirror) && Expected == Observed);
		MAHO_TEST_REQUIRE(Context, Source.Acknowledge(A) && Mirror.Acknowledge(B) && Source.Find(KC) == Offline);
	}
	MAHO_TEST_REQUIRE(Context, Expected.size() == 8 && Expected[0] == 7 && Expected[1] == 8);
	const auto Return = World.CreateEntity(FTransformComponent{});
	MAHO_TEST_REQUIRE(Context, Reloaded.Add(World, KC, "away", { Return })
		&& FBridge::RestoreResident(Mirror, Reloaded, *Rebound, Origin));
	MAHO_TEST_CHECK(Context, std::as_const(World).GetComponent<FTransformComponent>(Return)->Position.Z == -0.25f);
	MAHO_TEST_REQUIRE(Context, World.SetActiveRegistry(Live) && Service->DestroyRegistry(Rebound));
}

void Measure(FContext& Context, std::size_t Count)
{
	const auto Ns = [](FClock::time_point Start)
	{
		return std::chrono::duration_cast<std::chrono::nanoseconds>(FClock::now() - Start).count();
	};
	std::vector<FRow> All;
	All.reserve(Count);
	for (std::size_t I = 0; I < Count; ++I)
	{
		All.push_back(Make({ 2, I + 1 }, { -7, 1, static_cast<double>(I) }));
	}
	const auto Begin = FMemory::CaptureSnapshot();
	FDirectory Source(KWorld), Loaded(KWorld);
	const auto Empty = FMemory::CaptureSnapshot();
	const auto Start = FClock::now();
	MAHO_TEST_REQUIRE(Context, Source.Apply(All));
	const auto Build = Ns(Start);
	const auto B0 = FMemory::CaptureSnapshot();
	const auto EncodeStart = FClock::now();
	const auto Full = Source.BeginSave(Baseline);
	const auto Encode = Ns(EncodeStart);
	const auto B1 = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Full && Source.Acknowledge(Full));
	const auto B2 = FMemory::CaptureSnapshot();
	const auto RestoreStart = FClock::now();
	MAHO_TEST_REQUIRE(Context, Loaded.Restore(Full->Bytes));
	const auto Restore = Ns(RestoreStart);
	const auto B3 = FMemory::CaptureSnapshot();
	MAHO_TEST_REQUIRE(Context, Equal(Source, Loaded));
	auto Corrupt = Full->Bytes;
	Corrupt.back() ^= std::byte{ 1 };
	const auto BeforeReject = FMemory::CaptureSnapshot();
	const auto RejectStart = FClock::now();
	MAHO_TEST_REQUIRE(Context, !Loaded.Restore(Corrupt));
	const auto Reject = Ns(RejectStart);
	const auto B4 = FMemory::CaptureSnapshot();
	MAHO_TEST_CHECK(Context, Equal(Source, Loaded));
	Context.Report(std::format("saveFull n={} bytes={} rowsAndTicketBytes={} buildNs={} encodeNs={} restoreNs={} rejectNs={} "
		"buildAllocs={} encodeAllocs={} restoreAllocs={} rejectAllocs={} processPeak={}",
		Count, Full->Bytes.size(), B2.TotalCurrentBytes - Empty.TotalCurrentBytes - Full->Bytes.capacity(),
		Build, Encode, Restore, Reject, B0.TotalAllocCount - Begin.TotalAllocCount,
		B1.TotalAllocCount - B0.TotalAllocCount, B3.TotalAllocCount - B2.TotalAllocCount,
		B4.TotalAllocCount - BeforeReject.TotalAllocCount, B4.TotalPeakBytes));

	constexpr std::size_t KChanges = 16;
	std::array<FRow, KChanges> Sparse;
	for (std::size_t I = 0; I < KChanges; ++I) { Sparse[I] = All[I * Count / KChanges]; }
	std::array<std::int64_t, 128> Samples{};
	std::uint64_t Allocations{}, ReplayAllocations{}, FailedAllocations{}, Bytes{};
	std::int64_t CommitNs{}, EncodeNs{}, ReplayNs{}, RejectNs{};
	for (std::size_t I = 0; I < Samples.size(); ++I)
	{
		for (auto& Value : Sparse) { Value.Position.Y += 1; }
		const auto Before = FMemory::CaptureSnapshot();
		const auto UpdateStart = FClock::now();
		MAHO_TEST_REQUIRE(Context, Source.Apply(Sparse));
		const auto UpdateTime = Ns(UpdateStart);
		const auto WriteStart = FClock::now();
		const auto Change = Source.BeginSave(Delta);
		MAHO_TEST_REQUIRE(Context, Change && Change->RecordCount == KChanges && Source.Acknowledge(Change));
		const auto WriteTime = Ns(WriteStart);
		const auto After = FMemory::CaptureSnapshot();
		MAHO_TEST_REQUIRE(Context, Change->Bytes.size() == SpatialSaveDetail::KHeaderBytes + SpatialSaveDetail::KTrailerBytes
			+ KChanges * SpatialSaveDetail::KObjectBytes);
		const auto ReadStart = FClock::now();
		MAHO_TEST_REQUIRE(Context, Loaded.Restore(Change->Bytes));
		ReplayNs += Ns(ReadStart);
		const auto ReadEnd = FMemory::CaptureSnapshot();
		const auto BadStart = FClock::now();
		MAHO_TEST_REQUIRE(Context, !Loaded.Restore(Change->Bytes));
		RejectNs += Ns(BadStart);
		FailedAllocations += FMemory::CaptureSnapshot().TotalAllocCount - ReadEnd.TotalAllocCount;
		ReplayAllocations += ReadEnd.TotalAllocCount - After.TotalAllocCount;
		Allocations += After.TotalAllocCount - Before.TotalAllocCount;
		CommitNs += UpdateTime;
		EncodeNs += WriteTime;
		Samples[I] = UpdateTime + WriteTime;
		Bytes = Change->Bytes.size();
	}
	MAHO_TEST_REQUIRE(Context, Equal(Source, Loaded) && FailedAllocations == 0);
	std::ranges::sort(Samples);
	Context.Report(std::format("saveDelta n={} dirty={} samples={} bytes={} updateNs={} encodeAckNs={} p99Ns={} maxNs={} "
		"replayNs={} staleNs={} writeAllocs={} replayAllocs={} staleAllocs={} processPeak={}",
		Count, KChanges, Samples.size(), Bytes, CommitNs / 128, EncodeNs / 128, Samples[126], Samples.back(),
		ReplayNs / 128, RejectNs / 128, Allocations / 128, ReplayAllocations / 128, FailedAllocations,
		FMemory::CaptureSnapshot().TotalPeakBytes));
}

void CheckSpatialSave(FContext& Context)
{
	std::latch Ready(1);
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets", "GameWorld" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Pool = Runtime.GetWorkerPool();
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(Context, Pool && World);
	Pool->Enqueue({ [](void* State) { static_cast<std::latch*>(State)->count_down(); }, &Ready });
	Ready.wait();
	CheckBatch(Context);
	if (!Context.IsAborted()) { CheckGraphAndBounds(Context); }
	if (!Context.IsAborted()) { CheckStorage(Context); }
	if (!Context.IsAborted()) { CheckEcs(Context, *World); }
	for (const auto Count : { 1000u, 10000u, 100000u })
	{
		if (!Context.IsAborted()) { Measure(Context, Count); }
	}
}
} // namespace

MAHO_TEST_CASE("World.SpatialSave", CheckSpatialSave)
