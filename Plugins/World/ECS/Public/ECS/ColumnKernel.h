/// @file Synchronous, element-wise updates of a borrowed column slice.
#pragma once

#include <Core/Task/Access.h>

#include <cstring>
#include <functional>
#include <type_traits>

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace Maho
{
namespace Detail
{
template <typename T, typename TTag, typename U, typename UTag>
[[nodiscard]] bool CompatibleColumns(TWriteSpan<T, TTag> Output, TReadSpan<U, UTag> Input) noexcept
{
	const auto Count = Output.size();
	if (Count != Input.size())
	{
		return false;
	}
	if (!Count)
	{
		return true;
	}

	const auto* Destination = Output.data();
	const auto* Source = Input.data();
	const bool InPlace = std::is_same_v<std::remove_cv_t<T>, std::remove_cv_t<U>>
		&& static_cast<const void*>(Destination) == static_cast<const void*>(Source);
	const std::less<const void*> Before;
	return InPlace || !Before(Destination, Source + Count) || !Before(Source, Destination + Count);
}

// Mere equality of sizes cannot prove that a component stores a float.
template <typename T, auto Member>
concept CFloatColumn = (std::is_same_v<T, float> && std::is_same_v<decltype(Member), std::nullptr_t>)
	|| (std::is_class_v<T> && std::is_standard_layout_v<T> && std::is_trivially_copyable_v<T>
		&& sizeof(T) == sizeof(float) && std::is_same_v<decltype(Member), float T::*> && Member != nullptr);

template <auto Member, typename T>
decltype(auto) ColumnValue(T& Element) noexcept
{
	if constexpr (std::is_same_v<std::remove_const_t<T>, float>)
	{
		return (Element);
	}
	else
	{
		return (Element.*Member);
	}
}
} // namespace Detail

/// Apply a pure binary operation to each old destination and input pair.
/// Empty equal spans and exact in-place reads of the same element type are valid.
/// On incompatible lengths or overlapping ranges return false before writing.
/// The operation must not depend on other rows. Exceptions leave prior writes intact.
template <typename T, typename TTag, typename U, typename UTag, typename Fn>
[[nodiscard]] bool TransformColumn(TWriteSpan<T, TTag> Output, TReadSpan<U, UTag> Input, Fn&& Operation)
{
	if (!Detail::CompatibleColumns(Output, Input))
	{
		return false;
	}
	auto* Destination = Output.data();
	const auto* Previous = Destination;
	const auto* Source = Input.data();
	for (std::size_t I = 0; I < Output.size(); ++I)
	{
		Destination[I] = Operation(Previous[I], Source[I]);
	}
	return true;
}

/// Add Input * Scale to Output with the same range rules as TransformColumn.
/// Use the defaults for float columns or specify each component's float member.
/// See docs/ue_distill/ME03_COLUMN_KERNELS.md for the packed prefix and scalar tail.
template <auto OutputMember = nullptr, auto InputMember = nullptr, typename T, typename TTag, typename U, typename UTag>
	requires Detail::CFloatColumn<T, OutputMember> && Detail::CFloatColumn<U, InputMember>
[[nodiscard]] bool AccumulateScaledColumn(TWriteSpan<T, TTag> Output, TReadSpan<U, UTag> Input, float Scale) noexcept
{
	if (!Detail::CompatibleColumns(Output, Input))
	{
		return false;
	}

	std::size_t Start = 0;
	std::size_t Tail = Output.size();
#if defined(_M_X64) || defined(__SSE2__)
	constexpr std::size_t Width = sizeof(__m128) / sizeof(float);
	Tail = Output.size() % Width;
	Start = Output.size() - Tail;
	const auto Factors = _mm_set1_ps(Scale);
	for (std::size_t I = 0; I < Start; I += Width)
	{
		// Copy four complete objects. Slices need no special alignment and
		// adjacent member subobjects are never treated as a float array.
		__m128 Values;
		__m128 Terms;
		std::memcpy(&Values, Output.data() + I, sizeof(Values));
		std::memcpy(&Terms, Input.data() + I, sizeof(Terms));
		Values = _mm_add_ps(Values, _mm_mul_ps(Terms, Factors));
		std::memcpy(Output.data() + I, &Values, sizeof(Values));
	}
#endif
	for (std::size_t I = 0; I < Tail; ++I)
	{
		Detail::ColumnValue<OutputMember>(Output[Start + I]) += Detail::ColumnValue<InputMember>(Input[Start + I]) * Scale;
	}
	return true;
}

} // namespace Maho
