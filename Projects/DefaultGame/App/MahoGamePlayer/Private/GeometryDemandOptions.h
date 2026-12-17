/// Command-line group seeds shared by the geometry and vertex inspections.
#pragma once

#include <GeometryGpu/GeometryResidencyTypes.h>
#include <GeometryGpu/GeometryPoolCapacity.h>
#include <Runtime/CommandLine.h>
#include <algorithm>
#include <charconv>
#include <format>

namespace Maho::Inspection::GeometryOptions
{
using U32 = std::uint32_t;

struct FGeometryDemandOptions
{
	U32 Pool{}, Batch = 32, IoPages = 32, Workers = 2;
	U32 FeedbackLimit = UINT32_MAX;
	U32 HeldResource = UINT32_MAX, HeldPage = UINT32_MAX;
	bool All{};
	std::vector<GeometryGpu::FDemand> Demands;

	/// Called once after the device is live. Keep the requested slot count
	/// separate from the effective budget and the actual stream counters.
	bool PlanPool(std::uint64_t Pages,std::uint64_t Roots,const IRHI& Rhi,std::string& Error)
	{
		const auto Device = GetRHIBufferLimits(&Rhi);
		const GeometryGpu::FGeometryPoolLimits Limits(Device);
		const auto Slots = Limits.ChooseSlots(Pages,Roots,Pool);
		if (!Slots)
		{
			Error = std::format("GeometryRootBudgetExceeded required {} roots, {} pages, requested {} slots, device permits {}",
				Roots,Pages,Pool,Limits.MaxSlots);
			return false;
		}
		const auto Changes = (std::max)(static_cast<U32>(Roots),(std::min)(Batch,Slots));
		const auto Lanes = Rhi.GetFramesInFlight();
		const auto Bytes = GeometryGpu::GeometryUploadLaneBytes(Changes);
		if (!Limits.FitsUpload(Changes,Lanes))
		{
			Error = std::format("Geometry upload requires {} bytes per lane, device permits {}",Bytes,Limits.BufferBytes);
			return false;
		}
		PoolReport = std::format(
			R"("geometryPool":{{"maxStorageBufferRange":{},"maxBufferSize":{},"maxMemoryAllocationSize":{},)"
			R"("maxSlots":{},"requestedSlots":{},"slots":{},"roots":{},"pages":{},"slotBytes":{},"reservedBytes":{},)"
			R"("changeLimit":{},"uploadLanes":{},"uploadLaneBytes":{},"uploadRingBytes":{}}},)",
			Device.MaxStorageBufferRange,Device.MaxBufferSize,Device.MaxMemoryAllocationSize,
			Limits.MaxSlots,Pool,Slots,Roots,Pages,GeometryGpu::KPageBytes,std::uint64_t(Slots)*GeometryGpu::KPageBytes,
			Changes,Lanes,Bytes,Bytes*Lanes);
		Pool = Slots;
		return true;
	}

	[[nodiscard]] const std::string& PoolDetails() const { return PoolReport; }

private:
	std::string PoolReport;
};

inline bool Number(std::string_view Text, U32& Out)
{
	if (Text.empty()) return false;
	const auto* End = Text.data()+Text.size();
	const auto [Ptr,Ec] = std::from_chars(Text.data(),End,Out);
	return Ec == std::errc{} && Ptr == End;
}

inline bool Take(std::string_view& Text, U32& Out)
{
	const auto At = Text.find(':');
	if (At == Text.npos || !Number(Text.substr(0,At),Out)) return false;
	Text.remove_prefix(At+1);
	return true;
}

inline bool ParseGeometryOptions(std::string_view Command, int Extras, int Argc, char** Argv,
	const FCommandLine& Line, FGeometryDemandOptions& Out, FContentHash256& Revision)
{
	int Count = 3+Extras;
	const auto Limit = [&](const char* Key, U32 Max, U32& Value)
	{
		if (!Line.Has(Key)) return true;
		++Count;
		return Number(Line.Get(Key),Value) && Value && Value <= Max;
	};
	if (Line.Has("hold-page"))
	{
		++Count;
		const auto Argument = Line.Get("hold-page");
		std::string_view Text = Argument;
		if (!Take(Text,Out.HeldResource) || !Number(Text,Out.HeldPage) || Out.HeldResource == UINT32_MAX)
			return false;
	}
	Out.All = !Line.Has("demands");
	if (!Out.All)
	{
		++Count;
		const auto Argument = Line.Get("demands");
		if (Argument != "roots")
		{
			std::string_view Text = Argument;
			for (;;)
			{
				const auto End = Text.find(',');
				auto Fields = Text.substr(0,End);
				auto& D = Out.Demands.emplace_back();
				if (!Take(Fields,D.Resource) || !Take(Fields,D.Group) || !Number(Fields,D.Priority) || !D.Priority)
					return false;
				if (End == Text.npos) break;
				Text.remove_prefix(End+1);
			}
		}
	}
	return Limit("pool-pages",GeometryGpu::KPoolSlotLimit,Out.Pool) && Limit("batch-pages",256,Out.Batch) &&
		(!Line.Has("feedback-pages") || ((Command=="--inspect-geometry-residency" ||
			(Command=="--inspect-view-culling" && Line.Has("stream-views"))) &&
			Limit("feedback-pages",UINT32_MAX,Out.FeedbackLimit))) &&
		Limit("io-pages",GeometryGpu::KPortableSlots,Out.IoPages) && Limit("io-workers",32,Out.Workers) &&
		Out.Workers <= Out.IoPages &&
		Argc == Count+1 && Line.OptionCount() == static_cast<std::size_t>(Count) &&
		Line.GetPositionals().empty() && Line.Get("scene-dir").find_first_not_of(" \t\r\n") != std::string::npos &&
		FContentHash256::FromHexString(Line.Get("scene-revision"),Revision) && Revision.IsValid() &&
		std::any_of(Argv+1,Argv+Argc,[Command](const char* Arg)
			{ return Arg && std::string_view(Arg) == Command; });
}

} // namespace Maho::Inspection::GeometryOptions
