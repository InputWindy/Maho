/// Shared validation of authored vertex slot declarations during import and load.
#pragma once

#include <StandardAssets/StandardAssets.h>
#include <string_view>

namespace Maho::ProjectImport
{
/// @brief Case-insensitive ASCII equality (the schema's enum names are a short, closed vocabulary).
[[nodiscard]] inline bool EqualsNoCase(std::string_view Left, std::string_view Right) noexcept
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	const auto Lower = [](char Character) noexcept
	{
		if (Character >= 'A' && Character <= 'Z')
		{
			return static_cast<char>(Character - 'A' + 'a');
		}
		return Character;
	};
	for (std::size_t Index = 0; Index < Left.size(); ++Index)
	{
		if (Lower(Left[Index]) != Lower(Right[Index]))
		{
			return false;
		}
	}
	return true;
}

/// @brief Applies a DECLARED interpolation name over the intrinsic one (`false` when unknown / unusable).
///
/// A declaration that the DATA cannot satisfy is refused rather than accepted: `TangentVec4` needs exactly
/// four components (there is no three-component tangent frame) and `NormalizedDirection` needs at least
/// three. Accepting them anyway would produce an asset whose metadata lies about its own stream, which the
/// asset layer's `IsValid()` refuses -- so the refusal happens HERE, where the reason is still known.
[[nodiscard]] inline bool TryApplyDeclaredInterpolation(std::string_view Name, std::uint8_t ComponentCount,
	Maho::EStaticMeshAuxSlotInterpolationType& Out) noexcept
{
	using EInterpolation = Maho::EStaticMeshAuxSlotInterpolationType;
	EInterpolation Candidate = Out;
	if (EqualsNoCase(Name, "Linear"))
	{
		Candidate = EInterpolation::Linear;
	}
	else if (EqualsNoCase(Name, "NormalizedDirection"))
	{
		if (ComponentCount < 3u)
		{
			return false;
		}
		Candidate = EInterpolation::NormalizedDirection;
	}
	else if (EqualsNoCase(Name, "TangentVec4"))
	{
		if (ComponentCount != 4u)
		{
			return false;
		}
		Candidate = EInterpolation::TangentVec4;
	}
	else if (EqualsNoCase(Name, "Discrete"))
	{
		Candidate = EInterpolation::Discrete;
	}
	else
	{
		return false;
	}
	Out = Candidate;
	return true;
}

/// @brief Applies a DECLARED object-transform rule over the intrinsic one (`false` when unknown).
[[nodiscard]] inline bool TryApplyDeclaredTransform(std::string_view Name,
	Maho::EStaticMeshAuxSlotTransformType& Out) noexcept
{
	using ETransform = Maho::EStaticMeshAuxSlotTransformType;
	if (EqualsNoCase(Name, "None"))
	{
		Out = ETransform::None;
		return true;
	}
	if (EqualsNoCase(Name, "Direction"))
	{
		Out = ETransform::Direction;
		return true;
	}
	if (EqualsNoCase(Name, "Tangent4"))
	{
		Out = ETransform::Tangent4;
		return true;
	}
	return false;
}

} // namespace Maho::ProjectImport
