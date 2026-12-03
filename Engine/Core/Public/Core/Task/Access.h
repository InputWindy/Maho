/// @file
/// @brief Zero-macro memory access vocabulary:
///        - Single-instance handles: `TRead<T, Tag>` / `TWrite<T, Tag>`
///        - Contiguous range handles: `TReadSpan<T, Tag>` / `TWriteSpan<T, Tag>`
///        - Type-erased byte-range descriptor `FAccessClaim` consumed by `FMemoryAccessLedger`.
///
/// Key property (zero aliasing blind spots):
///   `TRead<T, Tag>` and `TReadSpan<T, Tag>` share the EXACT SAME `Region = TypeToken<TRegionId<T, Tag>>()`
///   and report their exact byte interval `[BeginAddr, EndAddr)`:
///     - Disjoint elements (`Bodies[0]` vs `Bodies[1]`) or disjoint slices (`Bodies[0..3]` vs `Bodies[4..7]`)
///       have non-overlapping intervals -> zero false dependencies, full parallelism.
///     - A single element (`Bodies[3]`) vs a whole span (`Bodies[0..8]`) have overlapping intervals
///       in the same Region -> exact RAW/WAW/WAR dependency automatically derived!
#pragma once

#include <Core/Base/Fatal.h>
#include <Core/Base/TypeToken.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <type_traits>

namespace Maho
{

enum class EAccessMode : std::uint8_t
{
	Read,
	Write,
};

/// @brief Ordering policy attached to a data type or tag via `TAccessOrdering<T, Tag>`.
enum class EAccessOrdering : std::uint8_t
{
	/// @brief Default: full RAW (Write->Read), WAW (Write->Write), WAR (Read->Write) barriers.
	Strict,

	/// @brief Immutable handoff channel (e.g. double-buffered snapshot): skips Write->Read
	///        while preserving WAW/WAR on the same memory.
	Snapshot,
};

template <typename T, typename TTag = void>
struct TAccessOrdering
{
	static constexpr EAccessOrdering Value = EAccessOrdering::Strict;
};

template <typename T, typename TTag = void>
struct TRegionId {};

/// @brief Type-erased byte-interval access claim consumed by `FMemoryAccessLedger`.
struct FAccessClaim
{
	const void*     Region    = nullptr;
	std::uintptr_t  BeginAddr = 0;
	std::uintptr_t  EndAddr   = 0;
	EAccessMode     Mode      = EAccessMode::Read;
	EAccessOrdering Ordering  = EAccessOrdering::Strict;
	bool            bIsRange  = false; // false = single element (O(1) exact slot), true = multi-element span

	[[nodiscard]] constexpr bool IsEmpty() const noexcept
	{
		return Region == nullptr || BeginAddr >= EndAddr;
	}
};

// ── Single-instance capability handles ───────────────────────────────────────────

template <typename T, typename TTag = void>
class TRead
{
public:
	using FValue = std::remove_cv_t<T>;
	using FTag   = TTag;
	static constexpr EAccessMode Mode = EAccessMode::Read;

	constexpr explicit TRead(const FValue& InRef) noexcept
		: Ptr(&InRef)
	{
	}

	constexpr explicit TRead(const FValue* InPtr) noexcept
		: Ptr(InPtr)
	{
		MAHO_CHECK(Ptr != nullptr);
	}

	TRead(const FValue&&) = delete;

	[[nodiscard]] constexpr const FValue& Get() const noexcept { return *Ptr; }
	[[nodiscard]] constexpr const FValue& operator*() const noexcept { return *Ptr; }
	[[nodiscard]] constexpr const FValue* operator->() const noexcept { return Ptr; }
	[[nodiscard]] constexpr const FValue* Raw() const noexcept { return Ptr; }

	[[nodiscard]] FAccessClaim ToClaim() const noexcept
	{
		const auto Begin = reinterpret_cast<std::uintptr_t>(Ptr);
		return FAccessClaim{
			TypeToken<TRegionId<FValue, FTag>>(),
			Begin,
			Begin + sizeof(FValue),
			EAccessMode::Read,
			TAccessOrdering<FValue, FTag>::Value,
			false
		};
	}

private:
	const FValue* Ptr = nullptr;
};

template <typename T, typename TTag = void>
class TWrite
{
public:
	using FValue = std::remove_cv_t<T>;
	using FTag   = TTag;
	static constexpr EAccessMode Mode = EAccessMode::Write;

	constexpr explicit TWrite(FValue& InRef) noexcept
		: Ptr(&InRef)
	{
	}

	constexpr explicit TWrite(FValue* InPtr) noexcept
		: Ptr(InPtr)
	{
		MAHO_CHECK(Ptr != nullptr);
	}

	[[nodiscard]] constexpr FValue& Get() const noexcept { return *Ptr; }
	[[nodiscard]] constexpr FValue& operator*() const noexcept { return *Ptr; }
	[[nodiscard]] constexpr FValue* operator->() const noexcept { return Ptr; }
	[[nodiscard]] constexpr FValue* Raw() const noexcept { return Ptr; }

	[[nodiscard]] constexpr TRead<FValue, FTag> AsRead() const noexcept { return TRead<FValue, FTag>(*Ptr); }
	constexpr operator TRead<FValue, FTag>() const noexcept { return AsRead(); }

	[[nodiscard]] FAccessClaim ToClaim() const noexcept
	{
		const auto Begin = reinterpret_cast<std::uintptr_t>(Ptr);
		return FAccessClaim{
			TypeToken<TRegionId<FValue, FTag>>(),
			Begin,
			Begin + sizeof(FValue),
			EAccessMode::Write,
			TAccessOrdering<FValue, FTag>::Value,
			false
		};
	}

private:
	FValue* Ptr = nullptr;
};

// ── Contiguous range / chunk capability handles ──────────────────────────────────

template <typename T, typename TTag = void>
class TReadSpan
{
public:
	using FValue = std::remove_cv_t<T>;
	using FTag   = TTag;
	static constexpr EAccessMode Mode = EAccessMode::Read;

	constexpr explicit TReadSpan(std::span<const FValue> InSpan) noexcept
		: DataSpan(InSpan)
	{
	}

	constexpr explicit TReadSpan(std::span<FValue> InSpan) noexcept
		: DataSpan(InSpan.data(), InSpan.size())
	{
	}

	[[nodiscard]] constexpr std::span<const FValue> View() const noexcept { return DataSpan; }
	[[nodiscard]] constexpr const FValue*           data() const noexcept { return DataSpan.data(); }
	[[nodiscard]] constexpr std::size_t             size() const noexcept { return DataSpan.size(); }
	[[nodiscard]] constexpr bool                    empty() const noexcept { return DataSpan.empty(); }
	[[nodiscard]] constexpr const FValue&           operator[](std::size_t I) const noexcept { return DataSpan[I]; }
	[[nodiscard]] constexpr auto                    begin() const noexcept { return DataSpan.begin(); }
	[[nodiscard]] constexpr auto                    end() const noexcept { return DataSpan.end(); }

	[[nodiscard]] constexpr TReadSpan Subspan(std::size_t Offset, std::size_t Count) const noexcept
	{
		return TReadSpan(DataSpan.subspan(Offset, Count));
	}

	[[nodiscard]] FAccessClaim ToClaim() const noexcept
	{
		const auto Begin = reinterpret_cast<std::uintptr_t>(DataSpan.data());
		const std::size_t Bytes = DataSpan.size() * sizeof(FValue);
		return FAccessClaim{
			TypeToken<TRegionId<FValue, FTag>>(),
			Begin,
			Begin + Bytes,
			EAccessMode::Read,
			TAccessOrdering<FValue, FTag>::Value,
			true
		};
	}

private:
	std::span<const FValue> DataSpan;
};

template <typename T, typename TTag = void>
class TWriteSpan
{
public:
	using FValue = std::remove_cv_t<T>;
	using FTag   = TTag;
	static constexpr EAccessMode Mode = EAccessMode::Write;

	constexpr explicit TWriteSpan(std::span<FValue> InSpan) noexcept
		: DataSpan(InSpan)
	{
	}

	[[nodiscard]] constexpr std::span<FValue> View() const noexcept { return DataSpan; }
	[[nodiscard]] constexpr FValue*           data() const noexcept { return DataSpan.data(); }
	[[nodiscard]] constexpr std::size_t       size() const noexcept { return DataSpan.size(); }
	[[nodiscard]] constexpr bool              empty() const noexcept { return DataSpan.empty(); }
	[[nodiscard]] constexpr FValue&           operator[](std::size_t I) const noexcept { return DataSpan[I]; }
	[[nodiscard]] constexpr auto              begin() const noexcept { return DataSpan.begin(); }
	[[nodiscard]] constexpr auto              end() const noexcept { return DataSpan.end(); }

	[[nodiscard]] constexpr TWriteSpan Subspan(std::size_t Offset, std::size_t Count) const noexcept
	{
		return TWriteSpan(DataSpan.subspan(Offset, Count));
	}

	[[nodiscard]] constexpr TReadSpan<FValue, FTag> AsRead() const noexcept
	{
		return TReadSpan<FValue, FTag>(DataSpan);
	}
	constexpr operator TReadSpan<FValue, FTag>() const noexcept { return AsRead(); }

	[[nodiscard]] FAccessClaim ToClaim() const noexcept
	{
		const auto Begin = reinterpret_cast<std::uintptr_t>(DataSpan.data());
		const std::size_t Bytes = DataSpan.size() * sizeof(FValue);
		return FAccessClaim{
			TypeToken<TRegionId<FValue, FTag>>(),
			Begin,
			Begin + Bytes,
			EAccessMode::Write,
			TAccessOrdering<FValue, FTag>::Value,
			true
		};
	}

private:
	std::span<FValue> DataSpan;
};

// ── Type traits & ergonomic constructors ─────────────────────────────────────────

template <typename T>
struct TIsAccessHandle : std::false_type {};

template <typename T, typename TTag>
struct TIsAccessHandle<TRead<T, TTag>> : std::true_type {};

template <typename T, typename TTag>
struct TIsAccessHandle<TWrite<T, TTag>> : std::true_type {};

template <typename T, typename TTag>
struct TIsAccessHandle<TReadSpan<T, TTag>> : std::true_type {};

template <typename T, typename TTag>
struct TIsAccessHandle<TWriteSpan<T, TTag>> : std::true_type {};

template <typename T>
inline constexpr bool TIsAccessHandle_v = TIsAccessHandle<std::remove_cvref_t<T>>::value;

template <typename TTag = void, typename T>
[[nodiscard]] constexpr TRead<std::remove_cvref_t<T>, TTag> Read(const T& Value) noexcept
{
	return TRead<std::remove_cvref_t<T>, TTag>(Value);
}

template <typename TTag = void, typename T>
void Read(const T&&) = delete;

template <typename TTag = void, typename T>
[[nodiscard]] constexpr TWrite<std::remove_cvref_t<T>, TTag> Write(T& Value) noexcept
{
	return TWrite<std::remove_cvref_t<T>, TTag>(Value);
}

template <typename TTag = void, typename T, std::size_t Extent = std::dynamic_extent>
[[nodiscard]] constexpr TReadSpan<std::remove_cv_t<T>, TTag> ReadSpan(std::span<T, Extent> Span) noexcept
{
	return TReadSpan<std::remove_cv_t<T>, TTag>(std::span<const std::remove_cv_t<T>>(Span.data(), Span.size()));
}

template <typename TTag = void, typename TContainer>
	requires requires(const TContainer& C) { std::data(C); std::size(C); }
[[nodiscard]] constexpr auto ReadSpan(const TContainer& Container) noexcept
{
	using FElem = std::remove_cvref_t<decltype(*std::data(Container))>;
	return TReadSpan<FElem, TTag>(std::span<const FElem>(std::data(Container), std::size(Container)));
}

template <typename TTag = void, typename T, std::size_t Extent = std::dynamic_extent>
[[nodiscard]] constexpr TWriteSpan<T, TTag> WriteSpan(std::span<T, Extent> Span) noexcept
{
	static_assert(!std::is_const_v<T>, "WriteSpan requires a mutable span");
	return TWriteSpan<T, TTag>(std::span<T>(Span.data(), Span.size()));
}

template <typename TTag = void, typename TContainer>
	requires requires(TContainer& C) { std::data(C); std::size(C); }
[[nodiscard]] constexpr auto WriteSpan(TContainer& Container) noexcept
{
	using FElem = std::remove_reference_t<decltype(*std::data(Container))>;
	static_assert(!std::is_const_v<FElem>, "WriteSpan requires a mutable container");
	return TWriteSpan<std::remove_cv_t<FElem>, TTag>(std::span<std::remove_cv_t<FElem>>(std::data(Container), std::size(Container)));
}

template <typename TCollector, typename... TArgs>
void CollectClaimsFromArgs(TCollector&& Emit, const TArgs&... Args)
{
	const auto Inspect = [&](const auto& Arg)
	{
		using FArg = std::remove_cvref_t<decltype(Arg)>;
		if constexpr (TIsAccessHandle_v<FArg>)
		{
			Emit(Arg.ToClaim());
		}
	};
	(Inspect(Args), ...);
}

} // namespace Maho
