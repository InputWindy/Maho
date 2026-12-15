/// @file Single-writer world simulation and optional scene publication. See docs/ME04_SCENE_STEP.md.
#pragma once

#include <GameWorld/IGameWorld.h>
#include <GameWorld/SceneEntities3d.h>
#include <GameWorld/SceneProxy.h>
#include <GameWorld/SimulationClock.h>
#include <GameWorld/WorldStreaming3d.h>

namespace Maho::Simulation
{

/// Project-owned byte format. Neither argument may escape the call.
/// The driver fills Source from the verified ticket, even for a replacement.
class ISceneDecoder3d
{
public:
	virtual ~ISceneDecoder3d() = default;
	virtual bool Decode(const FStreamPayload3d& Payload, std::vector<FSceneSpawn3d>& Out) = 0;
};

/// Input storage must remain stable through structural changes until Advance returns.
struct FSceneInput3d
{
	std::span<const FSceneSpawn3d> Local{};
	std::span<const FSceneEdit3d> Edits{};
	std::optional<FVec3d> NewOrigin{};
	ISceneDecoder3d* Decoder{};
	bool bRequireStream{}; // Also reject idle if a caller has already pumped a failed request.
};

enum class ESceneStepType : std::uint8_t
{
	Committed, Busy, NoStep, WrongStep, WrongFrame, WrongRegistry, InvalidScene,
	StreamNotReady, DecodeFailed, CommandsRejected, CapacityExceeded, WriterFailed, Halted, JournalFailed, CatalogFailed
};

struct FSceneStepResult3d
{
	ESceneStepType Status;
	EStreamResultType Stream = EStreamResultType::Idle;
	bool bCollectionDeferred{};
};

class FDynamicScene3d
{
	friend class FSceneStep3d;

public:
	[[nodiscard]] FProxyLibrary& Library() noexcept { return Resources; }
	[[nodiscard]] const FSceneCatalog& Catalog() const noexcept { return Published; }
	[[nodiscard]] const FWorldOriginState& Origin() const noexcept { return PublishedOrigin; }
	/// Writer view. While repairing publication these rows already belong to the pending step.
	[[nodiscard]] const FSceneEntities3d& Entities() const noexcept { return Rows; }

private:
	FDynamicScene3d(IECSRegistry& Registry, FEntityGuid Id, FWorldStreaming3d* InStream, FWorldOriginState Origin)
		: Resources(Id), Published(Registry, Resources), PublishedOrigin(Origin),
		  Rows(Registry, Resources, Origin), Stream(InStream) {}

	FProxyLibrary Resources;
	FSceneCatalog Published;
	FWorldOriginState PublishedOrigin;
	FSceneEntities3d Rows;
	FWorldStreaming3d* const Stream;
	FWorldStreaming3d::FPublication Reservation;
	std::uint64_t StreamRevision{};
	bool bNeedsRequest{};
	std::vector<FSceneSpawn3d> Batch, Cell;

	[[nodiscard]] bool Decode(const FSceneInput3d& Input)
	{
		Batch.clear();
		if (!Reservation) { return true; }
		for (const auto& Change : Reservation.Changes())
		{
			if (!Change.After.Request) { continue; }
			const auto* Payload = Reservation.Preview(Change.Key);
			Cell.clear();
			if (!Payload || Payload->Ticket != Change.After || !Input.Decoder
				|| !Input.Decoder->Decode(*Payload, Cell))
			{
				return false;
			}
			if (Cell.empty()) { continue; }
			// Only materialize a combined batch for actual streamed additions.
			if (Batch.empty()) { Batch.assign(Input.Local.begin(), Input.Local.end()); }
			for (auto& Spawn : Cell) { Spawn.Source = Change.After; }
			Batch.insert(Batch.end(), Cell.begin(), Cell.end());
		}
		return true;
	}

	[[nodiscard]] bool Collect(IECSRegistry& Registry) try
	{
		return Resources.Collect(Registry);
	}
	catch (const std::bad_alloc&) { return false; }
	catch (const std::length_error&) { return false; }
};

/// One driver per registry. Borrow the host's already-open task frame and never
/// keep a task slot, decoder or game callback across retries. All entry points
/// run on the submit thread. World, registry and streamer must remain alive.
class FSceneStep3d
{
	using E = ESceneStepType;
	using S = EStreamResultType;
	enum class EPhase : std::uint8_t { Idle, Preparing, Running, Repair, Publishing, Halted };

public:
	FSceneStep3d(IGameWorld* InWorld, FTaskSystem& InTasks, double StepSeconds)
		: World(InWorld), Registry(World ? World->GetRegistry() : nullptr), Tasks(InTasks),
		  Delta(StepSeconds), Time(StepSeconds) {}

	FSceneStep3d(const FSceneStep3d&) = delete;
	FSceneStep3d& operator=(const FSceneStep3d&) = delete;

	/// ConfigureChanges is a project budget choice. Never reset a live journal here.
	[[nodiscard]] bool EnableScene(FEntityGuid Id, FWorldStreaming3d* Stream = nullptr, FWorldOriginState Origin = {})
	{
		if (Phase != EPhase::Idle || Scene || Time.CompletedSteps() || !Registry || !Bound()
			|| !Id.IsValid() || !Origin.Origin.IsFinite() || !JournalEnabled()
			|| (Stream && (Stream->GetWorld() != Id || Stream->GetRevision())))
		{
			return false;
		}
		Scene.reset(new FDynamicScene3d(*Registry, Id, Stream, Origin));
		return true;
	}

	[[nodiscard]] FDynamicScene3d* GetScene() noexcept { return Scene.get(); }
	[[nodiscard]] bool IsRepairing() const noexcept { return Phase == EPhase::Repair; }
	[[nodiscard]] bool IsHalted() const noexcept { return Phase == EPhase::Halted; }
	[[nodiscard]] const FSimulationClock& Clock() const noexcept { return Time; }
	[[nodiscard]] bool RequestSteps(std::uint64_t Count = 1) noexcept { return Time.RequestSteps(Count); }
	[[nodiscard]] bool Accumulate(double Seconds) noexcept { return Time.Accumulate(Seconds); }
	[[nodiscard]] bool SetPaused(bool Value) noexcept
	{
		if (Phase != EPhase::Idle) { return false; }
		Time.SetPaused(Value);
		return true;
	}

	/// Write executes once, after structural acceptance and before dispatch.
	/// A failed game callback is terminal. Its side effects cannot be replayed.
	template<class FWrite>
	[[nodiscard]] FSceneStepResult3d Advance(const FFrameAdvance& Host, std::uint64_t Step,
		FWrite&& Write, const FSceneInput3d& Input = {})
	{
		if (Phase == EPhase::Halted) { return { E::Halted }; }
		if (Phase != EPhase::Idle) { return { E::Busy }; }
		if (!Time.CanStep()) { return { E::NoStep }; }
		if (Time.CompletedSteps() + 1 != Step) { return { E::WrongStep }; }
		if (!Host.Frame || Host.Frame != Tasks.Frame() || Host.Slot != Tasks.Slot()) { return { E::WrongFrame }; }
		if (!Bound()) { return { E::WrongRegistry }; }
		if (Registry && Registry->GetCurrentFrame() > Step) { return { E::WrongStep }; }
		// Preflight can be repeated. After accepting commands, any early exit
		// must instead stop the driver. Publication owns the reservation once
		// the writers have joined, including across catalog repair.
		Phase = EPhase::Preparing;
		struct FAttempt
		{
			EPhase& Phase;
			FDynamicScene3d* Scene;
			~FAttempt()
			{
				if (Phase == EPhase::Preparing || Phase == EPhase::Running)
				{
					if (Scene) { Scene->Reservation.Reset(); }
					Phase = Phase == EPhase::Preparing ? EPhase::Idle : EPhase::Halted;
				}
			}
		} Attempt{ Phase, Scene.get() };

		FFrameAdvance WorldAdvance = Host;
		try
		{
			if (Scene)
			{
				if (const auto Failure = Prepare(Step, Input)) { return *Failure; }
			}
			else if (Input.Decoder || Input.bRequireStream || Input.NewOrigin || !Input.Local.empty() || !Input.Edits.empty())
			{
				return { E::InvalidScene };
			}

			if (World) { WorldAdvance = World->BeginSimulationStep(Host, Step); }
			if (Scene)
			{
				const auto Additions = Scene->Batch.empty() ? Input.Local : std::span<const FSceneSpawn3d>(Scene->Batch);
				if (!Scene->Rows.Apply(Additions, Input.Edits, Scene->Reservation.Changes(), Input.NewOrigin))
				{
					return { E::CommandsRejected };
				}
			}
		}
		catch (const std::bad_alloc&) { return { E::CapacityExceeded }; }
		catch (const std::length_error&) { return { E::CapacityExceeded }; }

		Phase = EPhase::Running;
		try
		{
			if (!Write()) { return { E::WriterFailed }; }
			if (!Bound()) { return { E::WrongRegistry }; }
			if (Registry && Registry->GetCurrentFrame() != Step) { return { E::WrongStep }; }
			MAHO_TRACE_SCOPE("Simulation.World", ETraceSpanCategoryType::FrameScope);
			if (World)
			{
				World->BuildFrame(Tasks, WorldAdvance, Delta);
				Tasks.Wait();
			}
		}
		catch (...)
		{
			Tasks.Wait(); // A system could have submitted work before failing.
			return { E::WriterFailed };
		}
		return Publish(Step);
	}

	/// Repair the current ECS rows under exclusive access before retrying.
	/// Never submit a second frame or replay commands, scripts or systems.
	[[nodiscard]] FSceneStepResult3d RetryPublication(std::uint64_t Step)
	{
		if (Phase != EPhase::Repair) { return { E::Busy }; }
		if (Step != Time.CompletedSteps() + 1) { return { E::WrongStep }; }
		return Publish(Step);
	}

private:
	[[nodiscard]] bool Bound() const noexcept { return !World || (Registry && World->GetRegistry() == Registry); }

	[[nodiscard]] bool JournalEnabled() const noexcept
	{
		const auto Status = Registry->ReadChanges({}).Status;
		return Status != EChangeStatusType::Disabled && Status != EChangeStatusType::Exhausted;
	}

	[[nodiscard]] std::optional<FSceneStepResult3d> Prepare(std::uint64_t Step, const FSceneInput3d& Input)
	{
		if (!JournalEnabled()) { return FSceneStepResult3d{ E::JournalFailed }; }
		for (const auto& Local : Input.Local)
		{
			if (Local.Source != FStreamTicket3d{}) { return FSceneStepResult3d{ E::CommandsRejected }; }
		}
		auto* Stream = Scene->Stream;
		if (Stream && Stream->GetRevision() != Scene->StreamRevision) { return FSceneStepResult3d{ E::InvalidScene }; }
		if (Stream && Stream->HasRequest())
		{
			const auto State = Stream->PrepareCommit(Step, Scene->Reservation);
			if (State != S::Ready)
			{
				if (State == S::SourceFailed) { Scene->bNeedsRequest = true; }
				return FSceneStepResult3d{ E::StreamNotReady, State };
			}
		}
		else if (Scene->bNeedsRequest || Input.bRequireStream) { return FSceneStepResult3d{ E::StreamNotReady, S::Idle }; }

		try
		{
			if (!Scene->Decode(Input)) { return FSceneStepResult3d{ E::DecodeFailed }; }
		}
		catch (...) { return FSceneStepResult3d{ E::DecodeFailed }; }
		if (!Bound()) { return FSceneStepResult3d{ E::WrongRegistry }; }
		return {};
	}

	[[nodiscard]] FSceneStepResult3d Publish(std::uint64_t Step)
	{
		Phase = EPhase::Publishing;
		if (!Bound()) { Phase = EPhase::Repair; return { E::WrongRegistry }; }
		if (Registry && Registry->GetCurrentFrame() != Step) { Phase = EPhase::Repair; return { E::WrongStep }; }
		if (Registry && !Registry->PublishChanges()) { Phase = EPhase::Repair; return { E::JournalFailed }; }
		if (Scene && !Scene->Published.Publish()) { Phase = EPhase::Repair; return { E::CatalogFailed }; }

		// From here through CommitStep the transition is non-failing. The
		// private clock cannot be paused or committed by a callback.
		FSceneStepResult3d Result{ E::Committed };
		if (Scene)
		{
			if (Scene->Reservation)
			{
				Scene->Reservation.Commit();
				Scene->StreamRevision = Scene->Stream->GetRevision();
				Scene->bNeedsRequest = false;
				Result.Stream = S::Committed;
			}
			Scene->PublishedOrigin = Scene->Rows.Origin();
		}
		MAHO_VERIFY(Time.CommitStep());
		if (Scene) { Result.bCollectionDeferred = !Scene->Collect(*Registry); }
		Phase = EPhase::Idle;
		return Result;
	}

	IGameWorld* const World;
	IECSRegistry* const Registry;
	FTaskSystem& Tasks;
	const double Delta;
	FSimulationClock Time;
	std::unique_ptr<FDynamicScene3d> Scene;
	EPhase Phase = EPhase::Idle;
};

} // namespace Maho::Simulation
