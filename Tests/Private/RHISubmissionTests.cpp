/// Actual GPU queue contracts. No mocked handle pools, fences or mapped allocations.
#include "TestFramework.h"

#include <RHI/IRHI.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <chrono>
#include <thread>

namespace
{
using namespace Maho;
using U64 = std::uint64_t;
using BU = ERHIBufferUsage;
using TU = ERHITextureUsage;
using TS = ERHITextureState;
using Memory = ERHIMemoryUsage;

struct FFixture
{
	FEngineRuntime Runtime;
	IRHI* Rhi{};

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 1;
		Config.StartupModules = { "Paths", "Config", "Log", "Platform", "RHI" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)) return false;
		Rhi = GetRHI();
		return Rhi && Rhi->InitializeForPlatform(3, 2) && Rhi->IsHeadless();
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context, Rhi->GetLiveResourceCount() == 0);
		Rhi->ShutdownDevice();
		MAHO_TEST_CHECK(Context, !Rhi->GetDeviceGeneration() && !Rhi->PollFrameEpochs());
		MAHO_TEST_CHECK(Context, Rhi->GetLastReclaimedLeakCount() == 0);
		MAHO_TEST_CHECK(Context, Rhi->GetValidationErrorCount() == 0 && Rhi->GetValidationWarningCount() == 0);
	}
};

bool PollUntil(IRHI& Device, U64 Epoch, bool bAsync = false)
{
	using Clock = std::chrono::steady_clock;
	const auto Deadline = Clock::now() + std::chrono::seconds(10);
	do
	{
		if (!Device.PollFrameEpochs()) return false;
		if (bAsync ? Device.IsAsyncComputeComplete(Epoch) : Device.IsFrameEpochComplete(Epoch))
			return true;
		std::this_thread::yield();
	} while (Clock::now() < Deadline);
	return false;
}

void Receipt(Test::FCaseContext& Context)
{
	FFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Start(Context));
	auto& Device = *Fixture.Rhi;
	const auto Generation = Device.GetDeviceGeneration();
	const auto Waits = Device.GetWaitIdleCount();
	MAHO_TEST_REQUIRE(Context, Generation && !Device.GetCurrentFrameEpoch() && !Device.GetCompletedFrameEpoch());
	MAHO_TEST_CHECK(Context, !Device.AcquireCommandList(0,0) && !Device.BeginFrameSlot(3));
	const FRHIBufferDesc Desc{16, BU::TransferSrc, Memory::CpuToGpu, "Lifetime"};
	const auto Previous = Device.CreateBuffer(Desc);
	MAHO_TEST_REQUIRE(Context, Previous.IsValid());
	Device.DestroyBuffer(Previous);
	auto Forged = Previous;
	++Forged.Generation;
	std::array<std::byte, 4> Bytes{};
	MAHO_TEST_CHECK(Context, !Device.UploadBuffer(Forged, Bytes));
	FRHICommandListHandle Old;
	for (std::size_t Slot = 0; Slot < 3; ++Slot)
	{
		MAHO_TEST_REQUIRE(Context, Device.BeginFrameSlot(Slot));
		auto* List = Device.AcquireCommandList(Slot, 0);
		MAHO_TEST_REQUIRE(Context, List && !List->IsRecordingValid());
		List->Begin();
		List->Dispatch(0);
		List->End();
		MAHO_TEST_REQUIRE(Context, List->IsRecordingValid());
		const auto Handle = List->GetHandle();
		if (Slot == 0) Old = Handle;
		FRHIFrameReceipt Result;
		MAHO_TEST_REQUIRE(Context, Device.SubmitFrameAndPresent(Slot, std::span(&Handle, 1), {}, &Result));
		MAHO_TEST_CHECK(Context, Result.DeviceGeneration == Generation && Result.Slot == Slot
			&& Result.Epoch == Slot + 1 && Result.PresentStatus == ERHIPresentStatus::NotRequested);
		MAHO_TEST_CHECK(Context, !Device.SubmitFrameAndPresent(Slot, {}, {}, &Result));
		MAHO_TEST_CHECK(Context, !Result.Epoch && !Result.DeviceGeneration && !Device.AcquireCommandList(Slot, 0));
	}
	MAHO_TEST_REQUIRE(Context, PollUntil(Device, 3));
	MAHO_TEST_CHECK(Context, Device.GetWaitIdleCount() == Waits && Device.GetCompletedFrameEpoch() == 3);
	MAHO_TEST_REQUIRE(Context, Device.BeginFrameSlot(1));
	FRHIFrameReceipt Empty;
	MAHO_TEST_REQUIRE(Context, Device.SubmitFrameAndPresent(1, {}, {}, &Empty));
	MAHO_TEST_CHECK(Context, Empty.Epoch == 4 && Empty.Slot == 1 && Device.BeginFrameSlot(1)
		&& Device.IsSlotComplete(1) && Device.IsFrameEpochComplete(4));

	// More submissions than the async fence ring. A one-time list is consumed
	// exactly once, even when the fence is already signalled.
	for (U64 I = 1; I <= 24; ++I)
	{
		auto* Async = Device.AcquireAsyncComputeCommandList(0);
		MAHO_TEST_REQUIRE(Context, Async);
		Async->Begin();
		Async->End();
		U64 Epoch = 0;
		MAHO_TEST_REQUIRE(Context, Device.SubmitAsyncCompute(Async->GetHandle(), Epoch) && Epoch == I);
		MAHO_TEST_CHECK(Context, !Device.SubmitAsyncCompute(Async->GetHandle(), Epoch) && !Epoch);
	}
	MAHO_TEST_REQUIRE(Context, PollUntil(Device, 24, true));
	MAHO_TEST_CHECK(Context, !Device.IsAsyncComputeComplete(25) && Device.GetCurrentFrameEpoch() == 4);
	Fixture.Stop(Context);

	MAHO_TEST_REQUIRE(Context, Device.InitializeForPlatform(3, 2));
	const auto Fresh = Device.CreateBuffer(Desc);
	MAHO_TEST_REQUIRE(Context, Fresh.IsValid() && Fresh.Index == Previous.Index && Fresh != Previous);
	MAHO_TEST_CHECK(Context, !Device.UploadBuffer(Previous, Bytes) && Device.UploadBuffer(Fresh, Bytes));
	Device.DestroyBuffer(Fresh);
	MAHO_TEST_CHECK(Context, Device.GetDeviceGeneration() && Device.GetDeviceGeneration() != Generation
		&& !Device.IsFrameEpochComplete(1) && !Device.GetCurrentFrameEpoch());
	MAHO_TEST_REQUIRE(Context, Device.BeginFrameSlot(0));
	auto* New = Device.AcquireCommandList(0, 0);
	MAHO_TEST_REQUIRE(Context, New);
	New->Begin();
	New->End();
	MAHO_TEST_CHECK(Context, New->GetHandle().Index == Old.Index && New->GetHandle() != Old);
	MAHO_TEST_CHECK(Context, !Device.SubmitFrameAndPresent(0, std::span(&Old, 1), {}, &Empty) && !Empty.Epoch);
	Device.WaitIdle();
	MAHO_TEST_CHECK(Context, Device.GetWaitIdleCount() > Waits);
	Fixture.Stop(Context);
}

void Atomic(Test::FCaseContext& Context)
{
	FFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Start(Context));
	auto& Device = *Fixture.Rhi;
	FRHIFrameReceipt Result;
	MAHO_TEST_CHECK(Context, !Device.SubmitFrameAndPresent(0, {}, {}, &Result));
	FRHICommandListHandle Prior{};
	for (unsigned Scenario = 0; Scenario < 11; ++Scenario)
	{
		MAHO_TEST_REQUIRE(Context, Device.BeginFrameSlot(0));
		auto* A = Device.AcquireCommandList(0, 0);
		auto* B = Device.AcquireCommandList(0, 1);
		MAHO_TEST_REQUIRE(Context, A && B);
		A->Begin();
		A->End();
		std::array Lists{ A->GetHandle(), B->GetHandle() };
		std::size_t Count = Lists.size();
		if (Scenario != 0) B->Begin();
		if (Scenario == 2) B->FailRecording();
		if (Scenario == 3) B->Begin();
		if (Scenario == 4) B->CopyBuffer({}, {}, 4);
		if (Scenario == 5) B->Dispatch(1);
		if (Scenario > 1) B->End();
		if (Scenario == 6) B->End();
		if (Scenario == 7) Lists[1] = Lists[0];
		if (Scenario == 8) Lists[0] = Prior;
		if (Scenario == 9) --Count;
		if (Scenario == 10) MAHO_TEST_CHECK(Context, !Device.AcquireCommandList(0, 2));
		Prior = A->GetHandle();
		Result.Epoch = 77;
		MAHO_TEST_CHECK(Context, !Device.SubmitFrameAndPresent(0, std::span(Lists).first(Count), {}, &Result));
		MAHO_TEST_CHECK(Context, !Result.Epoch && !Device.GetCurrentFrameEpoch());
		if (Scenario >= 2 && Scenario <= 6) MAHO_TEST_CHECK(Context, !B->IsRecordingValid());
	}
	MAHO_TEST_REQUIRE(Context, Device.BeginFrameSlot(0));
	auto* Reused = Device.AcquireCommandList(0, 0);
	MAHO_TEST_REQUIRE(Context, Reused);
	Reused->Begin();
	Reused->End();
	const auto Handle = Reused->GetHandle();
	MAHO_TEST_REQUIRE(Context, Device.SubmitFrameAndPresent(0, std::span(&Handle, 1), {}, &Result));
	MAHO_TEST_CHECK(Context, Result.Epoch == 1 && PollUntil(Device, Result.Epoch));
	Fixture.Stop(Context);
}

void Transfer(Test::FCaseContext& Context)
{
	FFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Start(Context));
	auto& Device = *Fixture.Rhi;
	const auto Src = Device.CreateBuffer({128, BU::TransferSrc, Memory::CpuToGpu, "Upload"});
	const auto Dst = Device.CreateBuffer({128, BU::TransferDst, Memory::GpuToCpu, "Readback"});
	const auto Image = Device.CreateTexture({8, 8, 2, ERHIFormat::R8G8B8A8_UNorm,
		TU::TransferSrc | TU::TransferDst | TU::Sampled, "Region"});
	MAHO_TEST_REQUIRE(Context, Src.IsValid() && Dst.IsValid() && Image.IsValid());
	const auto Uploads = Device.GetBlockingUploadCount();
	const auto Reads = Device.GetReadbackCount();
	const auto Waits = Device.GetWaitIdleCount();
	const std::array<std::uint32_t, 4> Values{42, 0, 0x80000000u, UINT32_MAX};
	std::array<std::uint32_t, 4> Copy{};
	const auto In = std::as_bytes(std::span(Values));
	auto Out = std::as_writable_bytes(std::span(Copy));
	constexpr U64 Wrap = UINT64_MAX - 3;
	MAHO_TEST_CHECK(Context, !Device.UploadBuffer(Src, In, Wrap) && !Device.ReadbackBuffer(Dst, Out, Wrap));
	MAHO_TEST_REQUIRE(Context, Device.UploadBuffer(Src, In, 112));
	FRHITextureCopyRegion Region;
	Region.MipLevel = 1;
	Region.DstOffset = {2, 2, 0};
	Region.Extent = {2, 2, 1};
	auto BadExtent = Region;
	BadExtent.Extent.Width = UINT32_MAX;
	auto BadLayers = Region;
	BadLayers.BaseArrayLayer = UINT32_MAX;
	MAHO_TEST_CHECK(Context, !Device.UploadTexture(Image, In, BadExtent)
		&& !Device.UploadTexture(Image, In, BadLayers));
	for (unsigned I = 0; I < 6; ++I)
	{
		MAHO_TEST_REQUIRE(Context, Device.BeginFrameSlot(0));
		auto* L = Device.AcquireCommandList(0, 0);
		MAHO_TEST_REQUIRE(Context, L);
		L->Begin();
		switch (I)
		{
		case 0: L->CopyBuffer(Src, Dst, 16, 0, Wrap); break;
		case 1: L->FillBuffer(Dst, Wrap, 16, 1); break;
		case 2: L->CopyBufferToTexture(Src, Image, Region, Wrap); break;
		case 3: L->CopyTextureToBuffer(Image, Dst, Region, Wrap); break;
		case 4: L->CopyBufferToTexture(Src, Image, BadExtent); break;
		case 5: L->CopyTextureToBuffer(Image, Dst, BadLayers); break;
		}
		L->End();
		const auto Handle = L->GetHandle();
		MAHO_TEST_CHECK(Context, !L->IsRecordingValid()
			&& !Device.SubmitFrameAndPresent(0, std::span(&Handle, 1), {}));
	}
	MAHO_TEST_REQUIRE(Context, Device.BeginFrameSlot(1));
	auto* L = Device.AcquireCommandList(1, 0);
	MAHO_TEST_REQUIRE(Context, L);
	L->Begin();
	L->TransitionTexture(Image, TS::Undefined, TS::TransferDst);
	L->CopyBufferToTexture(Src, Image, Region, 112);
	L->TransitionTexture(Image, TS::TransferDst, TS::TransferSrc);
	L->CopyTextureToBuffer(Image, Dst, Region, 16);
	L->End();
	const auto Handle = L->GetHandle();
	FRHIFrameReceipt Result;
	MAHO_TEST_REQUIRE(Context, Device.SubmitFrameAndPresent(1, std::span(&Handle, 1), {}, &Result));
	MAHO_TEST_REQUIRE(Context, Result.Epoch == 1 && PollUntil(Device, Result.Epoch));
	MAHO_TEST_CHECK(Context, Device.ReadbackBuffer(Dst, Out, 16) && Copy == Values);
	MAHO_TEST_CHECK(Context, Waits == Device.GetWaitIdleCount() && Uploads == Device.GetBlockingUploadCount()
		&& Reads == Device.GetReadbackCount());
	MAHO_TEST_CHECK(Context, Device.UploadTexture(Image, In, Region)
		&& Device.GetBlockingUploadCount() == Uploads + 1);
	Device.DestroyTexture(Image);
	Device.DestroyBuffer(Src);
	Device.DestroyBuffer(Dst);
	Fixture.Stop(Context);
}

void BufferLimits(Test::FCaseContext& Context)
{
	const auto Empty = [](const FRHIBufferLimits& L)
	{
		return !L.MaxStorageBufferRange && !L.MaxBufferSize && !L.MaxMemoryAllocationSize;
	};
	MAHO_TEST_CHECK(Context, !GetService<IRHIBufferLimitsV1>() && Empty(GetRHIBufferLimits()));
	FFixture Fixture;
	MAHO_TEST_REQUIRE(Context, Fixture.Start(Context));
	auto& Device = *Fixture.Rhi;
	U64 PreviousGeneration{};
	for (unsigned Attempt = 0; Attempt < 2; ++Attempt)
	{
		if (Attempt) MAHO_TEST_REQUIRE(Context, Device.InitializeForPlatform(3, 2));
		const U64 Generation = Device.GetDeviceGeneration();
		MAHO_TEST_REQUIRE(Context, Generation && Generation != PreviousGeneration);
		PreviousGeneration = Generation;
		const auto L = GetRHIBufferLimits(&Device);
		const auto Default = GetRHIBufferLimits();
		MAHO_TEST_CHECK(Context, Empty(GetRHIBufferLimits(nullptr)) &&
			Default.MaxStorageBufferRange == L.MaxStorageBufferRange &&
			Default.MaxBufferSize == L.MaxBufferSize &&
			Default.MaxMemoryAllocationSize == L.MaxMemoryAllocationSize);
		MAHO_TEST_REQUIRE(Context, L.MaxStorageBufferRange >= (128ull << 20) &&
			L.MaxStorageBufferRange <= UINT32_MAX && L.MaxBufferSize && L.MaxMemoryAllocationSize);

		// Check rejection before allocation without requesting device-sized memory.
		const U64 Limit = L.MaxBufferSize < L.MaxMemoryAllocationSize ? L.MaxBufferSize : L.MaxMemoryAllocationSize;
		if (Limit < UINT64_MAX)
		{
			const auto Invalid = Device.CreateBuffer({Limit + 1, BU::TransferDst, Memory::GpuOnly, "Oversized"});
			MAHO_TEST_CHECK(Context, !Invalid.IsValid());
			if (Invalid.IsValid()) Device.DestroyBuffer(Invalid);
		}
		const auto Valid = Device.CreateBuffer({256, BU::Storage, Memory::GpuOnly, "Storage"});
		MAHO_TEST_REQUIRE(Context, Valid.IsValid());
		Device.DestroyBuffer(Valid);
		Fixture.Stop(Context);
		MAHO_TEST_CHECK(Context, Empty(GetRHIBufferLimits(&Device)) && Empty(GetRHIBufferLimits()));
	}
}
} // namespace

MAHO_TEST_CASE("RHISubmission.Receipt", Receipt)
MAHO_TEST_CASE("RHISubmission.Atomic", Atomic)
MAHO_TEST_CASE("RHISubmission.Transfer", Transfer)
MAHO_TEST_CASE("RHISubmission.BufferLimits", BufferLimits)
