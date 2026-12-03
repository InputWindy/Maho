/// @file
/// @brief Zero-macro MiniEngine rewritten on Maho's v2 Core:
///   - Work-stealing `FWorkerPool` + decentralized atomic `FTaskGraph` (no central scheduler thread)
///   - Mode 1 (Static Signature Tasks): `TRead` / `TWrite` parameters + linear-arena `FTaskSupplies`
///   - Mode 2 (Dynamic Two-Phase Closures): `FTaskBuilder` interoperating with Mode 1 in one ledger
///   - Data-driven `TEventChannel<T>` replacing synchronous multicast delegates
#pragma once

#include <Core/MahoCore.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Maho::Sandbox
{

struct FBody
{
	float Position = 0.0f;
	float Velocity = 0.0f;
};

struct FFrameData
{
	float TotalPosition = 0.0f;
};

struct FThresholdCrossedEvent
{
	std::uint64_t Frame = 0;
	float         Value = 0.0f;
};

struct FLastReportTag {};
struct FAuditLogTag {};
struct FAudioAlertsTag {};
struct FHudAlertsTag {};

struct FMiniWorld
{
	static constexpr std::size_t KBodyCount = 8;
	static constexpr std::size_t KSlotCount = 2;

	std::array<FBody, KBodyCount>                   Bodies{};
	std::array<FFrameData, KSlotCount>              Slots{};
	float                                           LastReport = 0.0f;
	float                                           AuditSum   = 0.0f;
	TEventChannel<FThresholdCrossedEvent>           ThresholdEvents;
	int                                             AudioAlertCount = 0;
	int                                             HudAlertCount   = 0;
};

// ── Mode 1: Static Signature Tasks (ZERO macros!) ────────────────────────────────

inline void SimulateBody(TWrite<FBody> Body, float Dt)
{
	Body->Position += Body->Velocity * Dt;
}

inline void Tally(TRead<FBody> FirstBody, TWrite<FFrameData> Slot)
{
	Slot->TotalPosition = FirstBody->Position;
}

inline void Report(TRead<FFrameData> Slot, TWrite<float, FLastReportTag> OutReport,
	TWrite<TEventChannel<FThresholdCrossedEvent>> OutEvents, std::uint64_t Frame)
{
	*OutReport = Slot->TotalPosition;
	if (*OutReport >= 2.0f)
	{
		OutEvents->Emplace(Frame, *OutReport);
	}
}

// Two independent subscriber modules reading the SAME event channel -> auto-scheduled IN PARALLEL!
inline void AudioAlertSystem(TRead<TEventChannel<FThresholdCrossedEvent>> Events,
	TWrite<int, FAudioAlertsTag> AudioCount)
{
	*AudioCount += static_cast<int>(Events->Size());
}

inline void HudAlertSystem(TRead<TEventChannel<FThresholdCrossedEvent>> Events,
	TWrite<int, FHudAlertsTag> HudCount)
{
	*HudCount += static_cast<int>(Events->Size());
}

inline void ClearEvents(TWrite<TEventChannel<FThresholdCrossedEvent>> Events)
{
	Events->Clear();
}

// ── MiniHost: records once, submits every frame ──────────────────────────────────

class FMiniHost
{
public:
	static constexpr std::size_t KFramesInFlight = 2;

	FMiniHost()
		: Pool(4)
		, System(Pool, KFramesInFlight)
	{
	}

	bool Initialize()
	{
		// Record the static topology ONCE.
		FrameBuffer.Begin();
		FrameBuffer.Record<&SimulateBody>(FMiniWorld::KBodyCount);
		FrameBuffer.Record<&Tally>();
		FrameBuffer.Record<&Report>();
		FrameBuffer.Record<&AudioAlertSystem>();
		FrameBuffer.Record<&HudAlertSystem>();
		FrameBuffer.Record<&ClearEvents>();
		(void)FrameBuffer.End();
		return true;
	}

	void RunFrame(std::uint64_t FrameNumber, float Dt, bool bRunDynamicAudit = false)
	{
		const FFrameAdvance Adv = System.Advance(FrameNumber);

		Supplies.Clear();
		Supplies.Add<&SimulateBody>(std::span{ World.Bodies }, Dt);
		Supplies.Add<&Tally>(Read(World.Bodies[0]), Write(World.Slots[Adv.Slot]));
		Supplies.Add<&Report>(Read(World.Slots[Adv.Slot]), Write<FLastReportTag>(World.LastReport),
			Write(World.ThresholdEvents), FrameNumber);
		Supplies.Add<&AudioAlertSystem>(Read(World.ThresholdEvents), Write<FAudioAlertsTag>(World.AudioAlertCount));
		Supplies.Add<&HudAlertSystem>(Read(World.ThresholdEvents), Write<FHudAlertsTag>(World.HudAlertCount));
		Supplies.Add<&ClearEvents>(Write(World.ThresholdEvents));

		(void)System.Submit(FrameBuffer, Supplies);

		// Mode 2 interop: dynamically reads `LastReport` written by Mode 1's `Report`.
		if (bRunDynamicAudit)
		{
			System.AddTask("DynamicAudit", [&](FTaskBuilder& B)
			{
				auto Latest   = B.Read<FLastReportTag>(World.LastReport);
				auto AuditOut = B.Write<FAuditLogTag>(World.AuditSum);
				return [Latest, AuditOut]()
				{
					*AuditOut += *Latest;
				};
			});
		}

		++SubmittedFrames;
	}

	void Shutdown()
	{
		System.Wait();
		System.Shutdown();
	}

	[[nodiscard]] FMiniWorld&       State() noexcept { return World; }
	[[nodiscard]] const FMiniWorld& State() const noexcept { return World; }
	[[nodiscard]] std::size_t       Submitted() const noexcept { return SubmittedFrames; }
	[[nodiscard]] std::size_t       BufferSubmits() const noexcept { return FrameBuffer.SubmitCount(); }

private:
	FWorkerPool   Pool;
	FTaskSystem   System;
	FMiniWorld    World{};
	FTaskBuffer   FrameBuffer;
	FTaskSupplies Supplies;
	std::size_t   SubmittedFrames = 0;
};

} // namespace Maho::Sandbox
