/// @file Versioned value records for a single logical world's spatial state.
#pragma once

#include <Asset/AssetContainer.h>
#include <Components/StandardComponents.h>
#include <WorldPartition/WorldSpace.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Maho
{

struct FSpatialPartPose
{
	FVec3d Position{};
	FVec3 RotationEuler{};
	FVec3 Scale{ 1, 1, 1 };

	[[nodiscard]] static bool Equal(FVec3 A, FVec3 B) noexcept
	{
		return A.X == B.X && A.Y == B.Y && A.Z == B.Z;
	}

	[[nodiscard]] bool operator==(const FSpatialPartPose& Other) const noexcept
	{
		return Position == Other.Position && Equal(RotationEuler, Other.RotationEuler) && Equal(Scale, Other.Scale);
	}
};

struct FSpatialObjectState
{
	FEntityGuid Id{};
	FWorldCell3d Cell{};
	FVec3d Position{};
	FVec3 RotationEuler{};
	FVec3 Scale{ 1, 1, 1 };
	FEntityGuid Parent{};
	FTransformComponent Local{};
	std::vector<FEntityGuid> References;
	std::vector<FEntityGuid> WeakReferences;
	std::vector<std::uint8_t> State;
	// Empty broadcasts the primary pose. Otherwise one pose per additional
	// part in authored part order, independent of the registry's slot numbers.
	std::vector<FSpatialPartPose> ExtraParts;

	[[nodiscard]] FSpatialPartPose Pose() const noexcept { return { Position, RotationEuler, Scale }; }

	[[nodiscard]] bool operator==(const FSpatialObjectState& Other) const noexcept
	{
		return Id == Other.Id && Cell == Other.Cell && Pose() == Other.Pose() && Parent == Other.Parent
			&& FSpatialPartPose::Equal(Local.Position, Other.Local.Position)
			&& FSpatialPartPose::Equal(Local.RotationEuler, Other.Local.RotationEuler)
			&& FSpatialPartPose::Equal(Local.Scale, Other.Local.Scale)
			&& References == Other.References && WeakReferences == Other.WeakReferences
			&& State == Other.State && ExtraParts == Other.ExtraParts;
	}
};

enum class ESpatialSaveType : std::uint32_t { Baseline = 1, Delta = 2 };

struct FSpatialSave
{
	std::vector<std::byte> Bytes;
	std::uint64_t Revision{};
	std::uint64_t RecordCount{};
	std::uint64_t Checksum{};
};

namespace SpatialSaveDetail
{
using namespace AssetContainerDetail;
inline constexpr std::uint32_t KMagic = 0x5653534du; // MSSV
inline constexpr std::uint32_t KVersion = 1;
inline constexpr std::size_t KHeaderBytes = 92;
inline constexpr std::size_t KTrailerBytes = 8;
inline constexpr std::size_t KDeleteBytes = 20;
inline constexpr std::size_t KPoseBytes = 48;
inline constexpr std::size_t KObjectBytes = KDeleteBytes + 24 + KPoseBytes + 16 + 36 + 16;

inline bool Valid(const FSpatialObjectState& Row, const FWorldGrid3d& Grid)
{
	const auto Finite = [](FVec3 V) { return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z); };
	const auto ValidPose = [&](const FSpatialPartPose& P)
	{
		return P.Position.IsFinite() && Finite(P.RotationEuler) && Finite(P.Scale);
	};
	const auto Ordered = [](const auto& List)
	{
		FEntityGuid Previous{};
		for (const auto Id : List)
		{
			if (!(Previous < Id))
			{
				return false;
			}
			Previous = Id;
		}
		return true;
	};
	constexpr auto KMax = (std::numeric_limits<std::uint32_t>::max)();
	FWorldCell3d Cell;
	if (!Row.Id.IsValid() || Row.Id == Row.Parent || !TryWorldCell(Grid, Row.Position, Cell) || Cell != Row.Cell
		|| !ValidPose(Row.Pose()) || !Finite(Row.Local.Position) || !Finite(Row.Local.RotationEuler)
		|| !Finite(Row.Local.Scale) || Row.State.size() > KMax || Row.References.size() > KMax
		|| Row.WeakReferences.size() > KMax || Row.ExtraParts.size() > KMax
		|| !std::ranges::all_of(Row.ExtraParts, ValidPose)
		|| !Ordered(Row.References) || !Ordered(Row.WeakReferences))
	{
		return false;
	}
	auto Weak = Row.WeakReferences.begin();
	for (const auto Id : Row.References)
	{
		while (Weak != Row.WeakReferences.end() && *Weak < Id)
		{
			++Weak;
		}
		if (Weak != Row.WeakReferences.end() && *Weak == Id)
		{
			return false;
		}
	}
	return true;
}

inline std::uint64_t Hash(std::span<const std::byte> Bytes) noexcept
{
	return Fnv1a64({ reinterpret_cast<const char*>(Bytes.data()), Bytes.size() });
}

using FBytes = std::vector<std::byte>;
inline void Write(FBytes& Out, FEntityGuid Id)
{
	AppendU64(Out, Id.High);
	AppendU64(Out, Id.Low);
}

inline void Write(FBytes& Out, FVec3 V)
{
	for (const float X : { V.X, V.Y, V.Z })
	{
		AppendF32(Out, X == 0 ? 0.0f : X);
	}
}

inline void Write(FBytes& Out, FVec3d V)
{
	for (const double X : { V.X, V.Y, V.Z })
	{
		AppendU64(Out, std::bit_cast<std::uint64_t>(X == 0 ? 0.0 : X));
	}
}

inline void Write(FBytes& Out, const FSpatialPartPose& P)
{
	Write(Out, P.Position);
	Write(Out, P.RotationEuler);
	Write(Out, P.Scale);
}

inline void WriteRecord(FBytes& Out, FEntityGuid Id, const FSpatialObjectState* Row)
{
	Write(Out, Id);
	AppendU32(Out, Row ? 1u : 0u);
	if (!Row)
	{
		return;
	}
	for (const auto Axis : { Row->Cell.X, Row->Cell.Y, Row->Cell.Z })
	{
		AppendU64(Out, std::bit_cast<std::uint64_t>(Axis));
	}
	Write(Out, Row->Pose());
	Write(Out, Row->Parent);
	Write(Out, Row->Local.Position);
	Write(Out, Row->Local.RotationEuler);
	Write(Out, Row->Local.Scale);
	AppendU32(Out, static_cast<std::uint32_t>(Row->References.size()));
	AppendU32(Out, static_cast<std::uint32_t>(Row->WeakReferences.size()));
	AppendU32(Out, static_cast<std::uint32_t>(Row->ExtraParts.size()));
	AppendU32(Out, static_cast<std::uint32_t>(Row->State.size()));
	for (const auto Ref : Row->References) { Write(Out, Ref); }
	for (const auto Ref : Row->WeakReferences) { Write(Out, Ref); }
	for (const auto& Pose : Row->ExtraParts) { Write(Out, Pose); }
	const auto Bytes = std::as_bytes(std::span(Row->State));
	Out.insert(Out.end(), Bytes.begin(), Bytes.end());
}

inline bool Read(FByteReader& In, FEntityGuid& Id)
{
	return In.ReadU64(Id.High) && In.ReadU64(Id.Low);
}

inline bool Read(FByteReader& In, FVec3& V)
{
	return In.ReadF32(V.X) && In.ReadF32(V.Y) && In.ReadF32(V.Z);
}

template<class T>
inline bool ReadBits(FByteReader& In, T& Out)
{
	std::uint64_t Bits;
	if (!In.ReadU64(Bits))
	{
		return false;
	}
	Out = std::bit_cast<T>(Bits);
	return true;
}

inline bool Read(FByteReader& In, FVec3d& V)
{
	return ReadBits(In, V.X) && ReadBits(In, V.Y) && ReadBits(In, V.Z);
}

inline bool Read(FByteReader& In, FSpatialPartPose& P)
{
	return Read(In, P.Position) && Read(In, P.RotationEuler) && Read(In, P.Scale);
}

inline bool ReadObject(FByteReader& In, FSpatialObjectState& Row)
{
	std::uint32_t Strong, Weak, Extra, Size;
	if (!ReadBits(In, Row.Cell.X) || !ReadBits(In, Row.Cell.Y) || !ReadBits(In, Row.Cell.Z)
		|| !Read(In, Row.Position) || !Read(In, Row.RotationEuler) || !Read(In, Row.Scale)
		|| !Read(In, Row.Parent) || !Read(In, Row.Local.Position) || !Read(In, Row.Local.RotationEuler)
		|| !Read(In, Row.Local.Scale) || !In.ReadU32(Strong) || !In.ReadU32(Weak)
		|| !In.ReadU32(Extra) || !In.ReadU32(Size))
	{
		return false;
	}
	// Widen each count before computing the bound. Allocate only for bytes actually supplied.
	const std::uint64_t Needed = (std::uint64_t{ Strong } + Weak) * 16 + std::uint64_t{ Extra } * KPoseBytes + Size;
	if (Needed > In.Rest().size())
	{
		return false;
	}
	Row.References.resize(Strong);
	Row.WeakReferences.resize(Weak);
	Row.ExtraParts.resize(Extra);
	for (auto& Ref : Row.References) { if (!Read(In, Ref)) { return false; } }
	for (auto& Ref : Row.WeakReferences) { if (!Read(In, Ref)) { return false; } }
	for (auto& Pose : Row.ExtraParts) { if (!Read(In, Pose)) { return false; } }
	Row.State.resize(Size);
	if (Size != 0)
	{
		std::memcpy(Row.State.data(), In.Rest().data(), Size);
	}
	return In.Skip(Size);
}
} // namespace SpatialSaveDetail
} // namespace Maho
