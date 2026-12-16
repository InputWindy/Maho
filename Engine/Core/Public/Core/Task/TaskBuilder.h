/// @file
/// @brief Mode 2 (Dynamic Two-Phase Closure Tasks): Setup declares dynamic point or span
///        reads/writes via `FTaskBuilder` and receives typed `TRead`/`TWrite`/`TReadSpan`/`TWriteSpan`
///        handles to capture by value in the Execute lambda (which may also capture move-only types!).
#pragma once

#include <Core/Task/Access.h>
#include <Core/Task/TaskHandle.h>

#include <span>
#include <vector>

namespace Maho
{

class FTaskBuilder
{
public:
	template <typename TTag = void, typename T>
	[[nodiscard]] TRead<std::remove_cvref_t<T>, TTag> Read(const T& Object)
	{
		TRead<std::remove_cvref_t<T>, TTag> Handle(Object);
		Claims.push_back(Handle.ToClaim());
		return Handle;
	}

	template <typename TTag = void, typename T>
	void Read(const T&&) = delete;

	template <typename TTag = void, typename T>
	[[nodiscard]] TWrite<std::remove_cvref_t<T>, TTag> Write(T& Object)
	{
		TWrite<std::remove_cvref_t<T>, TTag> Handle(Object);
		Claims.push_back(Handle.ToClaim());
		return Handle;
	}

	template <typename TTag = void, typename T, std::size_t Extent = std::dynamic_extent>
	[[nodiscard]] TReadSpan<std::remove_cv_t<T>, TTag> ReadSpan(std::span<T, Extent> Span)
	{
		auto Handle = ::Maho::ReadSpan<TTag>(Span);
		Claims.push_back(Handle.ToClaim());
		return Handle;
	}

	template <typename TTag = void, typename TContainer>
		requires requires(const TContainer& C) { std::data(C); std::size(C); }
	[[nodiscard]] auto ReadSpan(const TContainer& Container)
	{
		auto Handle = ::Maho::ReadSpan<TTag>(Container);
		Claims.push_back(Handle.ToClaim());
		return Handle;
	}

	template <typename TTag = void, typename T, std::size_t Extent = std::dynamic_extent>
	[[nodiscard]] TWriteSpan<T, TTag> WriteSpan(std::span<T, Extent> Span)
	{
		auto Handle = ::Maho::WriteSpan<TTag>(Span);
		Claims.push_back(Handle.ToClaim());
		return Handle;
	}

	template <typename TTag = void, typename TContainer>
		requires requires(TContainer& C) { std::data(C); std::size(C); }
	[[nodiscard]] auto WriteSpan(TContainer& Container)
	{
		auto Handle = ::Maho::WriteSpan<TTag>(Container);
		Claims.push_back(Handle.ToClaim());
		return Handle;
	}

	/// @brief Adds an explicit predecessor handle (e.g. a non-memory barrier).
	void DependsOn(FTaskHandle ExplicitPredecessor)
	{
		if (ExplicitPredecessor.IsValid())
		{
			ExtraPredecessors.push_back(ExplicitPredecessor);
		}
	}

	void Reset() noexcept
	{
		Claims.clear();
		ExtraPredecessors.clear();
	}

	[[nodiscard]] std::span<const FAccessClaim> DeclaredClaims() const noexcept { return Claims; }
	[[nodiscard]] std::span<const FTaskHandle>  ExplicitPredecessors() const noexcept { return ExtraPredecessors; }

private:
	std::vector<FAccessClaim> Claims;
	std::vector<FTaskHandle>  ExtraPredecessors;
};

} // namespace Maho
