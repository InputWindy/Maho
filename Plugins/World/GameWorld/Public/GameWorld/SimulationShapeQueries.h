/// @file
/// @brief Explicit, load-time backend selection for a published spatial scene.
#pragma once

#include <GameWorld/SimulationSpatial.h>

namespace Maho::Simulation
{

enum class ESpatialOperationType : std::uint8_t
{
	Nearest = 1,
	Any = 2,
	All = 4,
	Rectangle = 8
};

enum class ESpatialPrecisionType : std::uint8_t
{
	Bounds,
	Exact
};

struct FSpatialRequest
{
	ESpatialOperationType OperationType = ESpatialOperationType::Nearest;
	FSpatialQuery Query{};
	FVec3 Center{}, HalfAxisU{}, HalfAxisV{};
};

/// Operation bits cover all supported queries on the specified target geometry.
/// Ray, sphere and upright capsule are mandatory for any declared cast operation.
/// Access is immutable. Bit zero means reading this index. Higher bits are
/// caller-defined read dependencies which must be scheduled before the call.
struct FSpatialBackend
{
	using FRun = FSpatialHit (*)(const FSpatialIndex&, const FSpatialRequest&, std::vector<FSpatialHit>*);
	std::uint32_t Id = 0;
	std::uint8_t Operations = 0;
	std::uint8_t Geometry = 0;
	ESpatialPrecisionType PrecisionType = ESpatialPrecisionType::Exact;
	std::uint64_t Reads = 1;
	FRun Run = nullptr;

	[[nodiscard]] static FSpatialBackend Cpu(std::uint32_t Id) noexcept
	{
		return { Id, 15, 7, ESpatialPrecisionType::Exact, 1,
			[](const FSpatialIndex& Index, const FSpatialRequest& R, std::vector<FSpatialHit>* Out)
			{
				switch (R.OperationType)
				{
				case ESpatialOperationType::Nearest: return Index.Sweep(R.Query);
				case ESpatialOperationType::Any: return Index.Any(R.Query);
				case ESpatialOperationType::All: return Index.Collect(R.Query, *Out);
				case ESpatialOperationType::Rectangle:
					return Index.Rectangle(R.Center, R.HalfAxisU, R.HalfAxisV, R.Query);
				}
				return FSpatialHit{};
			} };
	}
};

/// The backend's code must remain loaded for the lifetime of the plan. Rebind
/// after publishing a new revision. Plans never retain addresses of ECS rows.
class FSpatialPlan
{
public:
	[[nodiscard]] FSpatialHit Execute(const FSpatialIndex& Index, const FSpatialRequest& Request,
		std::vector<FSpatialHit>* Out = nullptr) const
	{
		if (Out)
		{
			Out->clear();
		}
		FSpatialHit Failure;
		Failure.Revision = Index.Revision();
		if (!Run || OperationType != Request.OperationType)
		{
			Failure.StatusType = ESpatialStatusType::Unsupported;
			return Failure;
		}
		if (World != Index.World() || Revision != Index.Revision()
			|| (Request.Query.RequiredRevision != 0 && Request.Query.RequiredRevision != Revision))
		{
			Failure.StatusType = ESpatialStatusType::Expired;
			return Failure;
		}
		if ((OperationType == ESpatialOperationType::All) != (Out != nullptr))
		{
			Failure.StatusType = ESpatialStatusType::InvalidRequest;
			return Failure;
		}
		return Run(Index, Request, Out);
	}

private:
	friend class FSpatialBackends;
	FSpatialBackend::FRun Run = nullptr;
	FEntityGuid World{};
	std::uint64_t Revision = 0;
	ESpatialOperationType OperationType = ESpatialOperationType::Nearest;
};

class FSpatialBackends
{
public:
	[[nodiscard]] bool Register(const FSpatialBackend& B)
	{
		if (!B.Id || !B.Run || B.Operations == 0 || B.Operations > 15 || !B.Geometry || B.Geometry > 7
			|| (B.Reads & 1) == 0 || B.PrecisionType > ESpatialPrecisionType::Exact || Find(B.Id))
		{
			return false;
		}
		Backends.push_back(B);
		return true;
	}

	/// On failure the old plan is invalidated. This prevents dispatch to a
	/// previously selected backend when a capability check fails.
	[[nodiscard]] bool Resolve(std::uint32_t Id, const FSpatialIndex& Index, ESpatialOperationType Operation,
		ESpatialPrecisionType Precision, std::uint64_t AvailableReads, FSpatialPlan& Plan) const noexcept
	{
		Plan = {};
		const auto* B = Find(Id);
		const auto Bit = static_cast<std::uint8_t>(Operation);
		if (!B || !Index.World().IsValid() || !Index.Revision() || Bit == 0 || (Bit & (Bit - 1)) != 0
			|| (B->Operations & Bit) == 0 || (Index.GeometryMask() & ~B->Geometry) != 0
			|| B->PrecisionType < Precision || (B->Reads & ~AvailableReads) != 0)
		{
			return false;
		}
		Plan.Run = B->Run;
		Plan.World = Index.World();
		Plan.Revision = Index.Revision();
		Plan.OperationType = Operation;
		return true;
	}

private:
	[[nodiscard]] const FSpatialBackend* Find(std::uint32_t Id) const noexcept
	{
		for (const auto& B : Backends)
		{
			if (B.Id == Id)
			{
				return &B;
			}
		}
		return nullptr;
	}

	std::vector<FSpatialBackend> Backends;
};

} // namespace Maho::Simulation
