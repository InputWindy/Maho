/// @file
/// @brief C++20 ZERO-MACRO fluent query (Unity DOTS / LINQ style) for `IECSRegistry`:
///
///     Registry->Query()
///             .WithAll<FTransformComponent, FVelocityComponent>()
///             .WithNone<FDisabledTag>()
///             .WithAny<FEnemyTag, FBossTag>()
///             .WithChanged<FTransformComponent>(LastSeenFrame)
///             .ScheduleParallel(Tasks, "Motion.Integrate",
///                               [Dt](FTransformComponent& T, const FVelocityComponent& V) { ... });
///
/// The lambda's PARAMETER LIST is the access declaration (compile-time reflection through
/// `TCallableTraits`), so there is not a single macro and not a single hand-written dependency:
///   - `FEntity` / `const FEntity&` -> the row's entity handle              (read only)
///   - `const T&`                   -> implicit `WithAll<T>` + a READ claim on `T`'s ledger token
///   - `T&`                         -> implicit `WithAll<T>` + a WRITE claim, and every matched chunk
///                                     gets `LastWriteFrame = GetWriteVersion()` (so `WithChanged<T>`
///                                     can filter it out again next frame).
///
/// Every terminal collects the matching 16 KB chunks FIRST (serial setup), then fans them out over the
/// host's single flat `FTaskSystem` with `GrainSize == 1` (one chunk per task), so the ledger derives
/// reader/writer ordering between concurrent queries automatically: different components run fully in
/// parallel, same-component RAW/WAW/WAR serialize. No locks, no nested graph, no private pool.
#pragma once

// Safe to include either first or through <ECS/IECS.h>: the ABI types below are declared there, and
// that header includes THIS one at its bottom, where `IECSRegistry` is complete (so the out-of-line
// definitions at the end of this file are always legal).
#include <ECS/IECS.h>

#include <Core/Task/TaskSystem.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{
namespace Detail
{

/// @brief Parameter list of any callable: lambda (const / mutable), function object, function pointer.
/// @note A generic (templated) lambda has no unique `operator()` address, so it is rejected by design:
///       a query access declaration must name concrete component types.
template <typename Fn>
struct TCallableTraits : TCallableTraits<decltype(&Fn::operator())>
{
};

template <typename R, typename... A>
struct TCallableTraits<R (*)(A...)>
{
	using FArgs = std::tuple<A...>;
};

template <typename R, typename... A>
struct TCallableTraits<R(A...)>
{
	using FArgs = std::tuple<A...>;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...)>
{
	using FArgs = std::tuple<A...>;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...) const>
{
	using FArgs = std::tuple<A...>;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...) noexcept>
{
	using FArgs = std::tuple<A...>;
};

template <typename C, typename R, typename... A>
struct TCallableTraits<R (C::*)(A...) const noexcept>
{
	using FArgs = std::tuple<A...>;
};

/// @brief Classifies ONE lambda parameter into "entity handle", "read column" or "write column".
template <typename TArg>
struct TArgResolver
{
	using FValue = std::remove_cvref_t<TArg>;

	static constexpr bool bIsEntity = std::is_same_v<FValue, FEntity>;

	/// @brief A non-const lvalue reference to a component == a WRITE.
	static constexpr bool bIsWrite = !bIsEntity && std::is_lvalue_reference_v<TArg>
		&& !std::is_const_v<std::remove_reference_t<TArg>>;

	static_assert(bIsEntity || std::is_lvalue_reference_v<TArg>,
		"A query lambda component parameter must be `const T&` (read) or `T&` (write); "
		"taking a component by value would silently copy it out of the chunk");
	static_assert(bIsEntity || CComponent<FValue>,
		"A query lambda component parameter must satisfy CComponent (trivially copyable POD)");
	static_assert(!(bIsEntity && bIsWrite),
		"`FEntity` is a read-only handle: take it by value or by `const FEntity&`, never by `FEntity&`");
	static_assert(bIsEntity || !std::is_empty_v<FValue>,
		"A zero-byte tag component has no column: filter with `.WithAll<TagT>()` / `.WithNone<TagT>()` "
		"instead of naming it as a lambda parameter");

	/// @brief The per-chunk column base pointer cached once outside the row loop.
	using FColumn = std::conditional_t<bIsEntity,
		const FEntity*,
		std::conditional_t<bIsWrite, FValue*, const FValue*>>;

	/// @brief Resolves the column base address of `Chunk` (`nullptr` when the chunk does not own it).
	[[nodiscard]] static FColumn ResolveColumn(const FEntityChunkView& Chunk) noexcept
	{
		if constexpr (bIsEntity)
		{
			return Chunk.Entities;
		}
		else
		{
			void* Address = (Chunk.GetColumnDataFn != nullptr)
				? Chunk.GetColumnDataFn(Chunk.ChunkHandle, TypeToken<FValue>())
				: nullptr;
			return static_cast<FColumn>(Address);
		}
	}

	/// @brief One element, with the exact value category the lambda parameter expects.
	[[nodiscard]] static decltype(auto) At(FColumn Column, std::size_t Row) noexcept
	{
		return (Column[Row]);
	}
};

/// @brief Invokes `F` for every row of ONE chunk, with the columns resolved exactly once per chunk.
template <typename Fn, typename... TArgs, std::size_t... I>
void InvokeChunkRowsTyped(Fn& Callable, const FEntityChunkView& Chunk, std::tuple<TArgs...>*,
	std::index_sequence<I...>)
{
	const std::tuple<typename TArgResolver<TArgs>::FColumn...> Columns{
		TArgResolver<TArgs>::ResolveColumn(Chunk)...
	};

	const std::size_t Count = Chunk.EntityCount;
	for (std::size_t Row = 0; Row < Count; ++Row)
	{
		Callable(TArgResolver<TArgs>::At(std::get<I>(Columns), Row)...);
	}
}

/// @brief Reflection entry point: `Fn`'s parameter list drives the whole per-row dispatch.
template <typename Fn>
void InvokeChunkRows(Fn& Callable, const FEntityChunkView& Chunk)
{
	using FArgs = typename TCallableTraits<std::remove_cvref_t<Fn>>::FArgs;
	InvokeChunkRowsTyped(Callable, Chunk, static_cast<FArgs*>(nullptr),
		std::make_index_sequence<std::tuple_size_v<FArgs>>{});
}

/// @brief Appends `TypeId` only when it is not already present (keeps the query descriptors canonical).
inline void PushUnique(std::vector<const void*>& Types, const void* TypeId)
{
	if (std::find(Types.begin(), Types.end(), TypeId) == Types.end())
	{
		Types.push_back(TypeId);
	}
}

/// @brief Adds one reflected parameter to the implicit `WithAll` / `WriteTypes` lists.
template <typename TArg>
void AppendReflectedAccess(std::vector<const void*>& InOutAll, std::vector<const void*>& InOutWrite)
{
	using FValue = std::remove_cvref_t<TArg>;
	if constexpr (!std::is_same_v<FValue, FEntity>)
	{
		// Touching the resolver instantiates its static_asserts (clear compile-time diagnostics).
		(void)sizeof(TArgResolver<TArg>);
		PushUnique(InOutAll, TypeToken<FValue>());
		if constexpr (TArgResolver<TArg>::bIsWrite)
		{
			PushUnique(InOutWrite, TypeToken<FValue>());
		}
	}
}

template <typename... TArgs>
void AppendReflectedSignature(std::tuple<TArgs...>*, std::vector<const void*>& InOutAll,
	std::vector<const void*>& InOutWrite)
{
	(AppendReflectedAccess<TArgs>(InOutAll, InOutWrite), ...);
}

/// @brief One `ScheduleChunk` access: how a `TRead<T>` / `TWrite<T>` becomes a span and a claim.
template <typename TAccess>
struct TAccessResolver;

template <typename T>
struct TAccessResolver<TRead<T>>
{
	static constexpr bool bIsWrite = false;

	[[nodiscard]] static TReadSpan<T> MakeSpan(const FEntityChunkView& Chunk) noexcept
	{
		return Chunk.template ReadColumn<T>();
	}

	static void Append(std::vector<const void*>& InOutAll, std::vector<const void*>& InOutWrite)
	{
		PushUnique(InOutAll, TypeToken<T>());
		(void)InOutWrite;
	}
};

template <typename T>
struct TAccessResolver<TWrite<T>>
{
	static constexpr bool bIsWrite = true;

	[[nodiscard]] static TWriteSpan<T> MakeSpan(const FEntityChunkView& Chunk) noexcept
	{
		return Chunk.template WriteColumn<T>();
	}

	static void Append(std::vector<const void*>& InOutAll, std::vector<const void*>& InOutWrite)
	{
		PushUnique(InOutAll, TypeToken<T>());
		PushUnique(InOutWrite, TypeToken<T>());
	}
};

/// @brief Invokes a `ScheduleChunk` body with `(FEntityChunkView, spans...)`, in access order.
template <typename Fn, typename... TAccesses>
void InvokeChunkWithSpans(Fn& Callable, const FEntityChunkView& Chunk)
{
	Callable(Chunk, TAccessResolver<TAccesses>::MakeSpan(Chunk)...);
}

/// @brief Registers every reflected component's ledger claim, so the host orders tasks by memory access.
/// @note A type in BOTH lists is claimed as a WRITE only (the stronger claim subsumes the read).
inline void DeclareComponentClaims(FTaskBuilder& Builder, IECSRegistry& Registry,
	const std::vector<const void*>& AllTypes, const std::vector<const void*>& WriteTypes)
{
	for (const void* TypeId : AllTypes)
	{
		std::uint8_t* Token = Registry.GetOrCreateComponentLedgerTokenRaw(TypeId);
		if (Token == nullptr)
		{
			continue;
		}

		const bool bWritten = std::find(WriteTypes.begin(), WriteTypes.end(), TypeId)
			!= WriteTypes.end();
		if (bWritten)
		{
			(void)Builder.Write(*Token);
		}
		else
		{
			(void)Builder.Read(*Token);
		}
	}
}

} // namespace Detail

/// @brief Fluent query builder: immutable filters + three terminals (`ForEach` / `ScheduleParallel` /
///        `ScheduleChunk`) plus the two read-only statistics (`Count` / `ChunkCount`).
///
/// @note The builder is a small value: chaining returns `*this`, so it works directly on the temporary
///       returned by `IECSRegistry::Query()`.
class FEntityQueryBuilder
{
public:
	explicit FEntityQueryBuilder(IECSRegistry& InRegistry) noexcept
		: Registry(&InRegistry)
	{
	}

	// ── Filters (chainable, any order, repeatable-safe: duplicates are ignored) ────────────────

	template <CComponent... Ts>
	FEntityQueryBuilder& WithAll()
	{
		(Detail::PushUnique(WithAllTypes, TypeToken<Ts>()), ...);
		return *this;
	}

	template <CComponent... Ts>
	FEntityQueryBuilder& WithNone()
	{
		(Detail::PushUnique(WithNoneTypes, TypeToken<Ts>()), ...);
		return *this;
	}

	template <CComponent... Ts>
	FEntityQueryBuilder& WithAny()
	{
		(Detail::PushUnique(WithAnyTypes, TypeToken<Ts>()), ...);
		return *this;
	}

	/// @brief Keeps only chunks whose `T` column was written AFTER `SinceFrame`.
	/// @param SinceFrame the `GetWriteVersion()` captured the last time you consumed `T` (0 = all).
	template <CComponent T>
	FEntityQueryBuilder& WithChanged(std::uint64_t SinceFrame)
	{
		ChangedTypes.push_back(TypeToken<T>());
		ChangedSince.push_back(SinceFrame);
		return *this;
	}

	// ── Read-only statistics ───────────────────────────────────────────────────────────────────

	/// @brief Collects the matching chunks WITHOUT executing anything or declaring a claim.
	/// @note For custom task submission (e.g. a single publish task that declares its own ledger
	///       reads and needs the whole chunk list at once, not one task per chunk).
	void CollectChunks(std::vector<FEntityChunkView>& OutChunks) const
	{
		std::vector<const void*> AllTypes     = WithAllTypes;
		std::vector<const void*> WrittenTypes = WriteTypes;
		CollectChunks(AllTypes, WrittenTypes, OutChunks);
	}

	/// @brief Total number of matching entities (summed over every matching chunk).
	[[nodiscard]] std::size_t Count() const
	{
		std::vector<const void*>        InferredAll   = WithAllTypes;
		std::vector<const void*>        InferredWrite = WriteTypes;
		std::vector<FEntityChunkView>   Chunks;
		CollectChunks(InferredAll, InferredWrite, Chunks);

		std::size_t Total = 0;
		for (const FEntityChunkView& Chunk : Chunks)
		{
			Total += Chunk.EntityCount;
		}
		return Total;
	}

	/// @brief Number of matching 16 KB chunks (the scheduling granularity of `ScheduleParallel`).
	[[nodiscard]] std::size_t ChunkCount() const
	{
		std::vector<const void*>      InferredAll   = WithAllTypes;
		std::vector<const void*>      InferredWrite = WriteTypes;
		std::vector<FEntityChunkView> Chunks;
		CollectChunks(InferredAll, InferredWrite, Chunks);
		return Chunks.size();
	}

	// ── Terminals ─────────────────────────────────────────────────────────────────────────────

	/// @brief Synchronous sweep on the CALLING thread (no task submitted, no ledger claim).
	template <typename Fn>
	void ForEach(Fn&& Body) const
	{
		using FArgs = typename Detail::TCallableTraits<std::remove_cvref_t<Fn>>::FArgs;

		std::vector<const void*> AllTypes     = WithAllTypes;
		std::vector<const void*> WrittenTypes = WriteTypes;
		Detail::AppendReflectedSignature(static_cast<FArgs*>(nullptr), AllTypes, WrittenTypes);

		std::vector<FEntityChunkView> Chunks;
		CollectChunks(AllTypes, WrittenTypes, Chunks);

		auto Callable = std::forward<Fn>(Body);
		for (const FEntityChunkView& Chunk : Chunks)
		{
			Detail::InvokeChunkRows(Callable, Chunk);
		}
	}

	/// @brief Fans the matching chunks out over the host's single flat `FTaskSystem` (one task/chunk).
	/// @return the join handle, or `KInvalidTaskHandle` when nothing matched.
	template <typename Fn>
	FTaskHandle ScheduleParallel(FTaskSystem& Tasks, std::string_view Name, Fn&& Body) const
	{
		using FArgs = typename Detail::TCallableTraits<std::remove_cvref_t<Fn>>::FArgs;

		std::vector<const void*> AllTypes    = WithAllTypes;
		std::vector<const void*> WrittenTypes = WriteTypes;
		Detail::AppendReflectedSignature(static_cast<FArgs*>(nullptr), AllTypes, WrittenTypes);

		auto Chunks = std::make_shared<std::vector<FEntityChunkView>>();
		CollectChunks(AllTypes, WrittenTypes, *Chunks);
		if (Chunks->empty())
		{
			return KInvalidTaskHandle;
		}

		// The body is heap-owned so a `mutable` lambda stays callable from a const functor copy (the
		// task graph copies the chunk callable, and `FTaskSystem::ParallelFor` invokes it as const).
		auto SharedBody = std::make_shared<std::remove_cvref_t<Fn>>(std::forward<Fn>(Body));
		IECSRegistry* const RegistryPtr = Registry;

		return Tasks.ParallelFor(Name, Chunks->size(), 1,
			[Chunks, SharedBody, RegistryPtr, AllTypes, WrittenTypes](FTaskBuilder& Builder)
			{
				Detail::DeclareComponentClaims(Builder, *RegistryPtr, AllTypes, WrittenTypes);

				return [Chunks, SharedBody](std::size_t Begin, std::size_t End)
				{
					for (std::size_t Index = Begin; Index < End; ++Index)
					{
						Detail::InvokeChunkRows(*SharedBody, (*Chunks)[Index]);
					}
				};
			});
	}

	/// @brief One task per chunk, calling `Body(FEntityChunkView, spans...)` on the RAW SoA columns.
	/// @tparam TAccesses `TRead<T>` / `TWrite<T>`, in the same order as the body's span parameters.
	template <typename... TAccesses, typename Fn>
	FTaskHandle ScheduleChunk(FTaskSystem& Tasks, std::string_view Name, Fn&& Body) const
	{
		static_assert(sizeof...(TAccesses) > 0,
			"ScheduleChunk<TAccesses...> needs at least one TRead<T> / TWrite<T> access");

		std::vector<const void*> AllTypes     = WithAllTypes;
		std::vector<const void*> WrittenTypes = WriteTypes;
		(Detail::TAccessResolver<TAccesses>::Append(AllTypes, WrittenTypes), ...);

		auto Chunks = std::make_shared<std::vector<FEntityChunkView>>();
		CollectChunks(AllTypes, WrittenTypes, *Chunks);
		if (Chunks->empty())
		{
			return KInvalidTaskHandle;
		}

		auto SharedBody = std::make_shared<std::remove_cvref_t<Fn>>(std::forward<Fn>(Body));
		IECSRegistry* const RegistryPtr = Registry;

		return Tasks.ParallelFor(Name, Chunks->size(), 1,
			[Chunks, SharedBody, RegistryPtr, AllTypes, WrittenTypes](FTaskBuilder& Builder)
			{
				Detail::DeclareComponentClaims(Builder, *RegistryPtr, AllTypes, WrittenTypes);

				return [Chunks, SharedBody](std::size_t Begin, std::size_t End)
				{
					for (std::size_t Index = Begin; Index < End; ++Index)
					{
						Detail::InvokeChunkWithSpans<std::remove_cvref_t<Fn>, TAccesses...>(
							*SharedBody, (*Chunks)[Index]);
					}
				};
			});
	}

private:
	/// @brief Resolves the filters into `IECSRegistry::QueryChunksRaw` (which also stamps `WrittenTypes`).
	void CollectChunks(std::vector<const void*>& AllTypes, std::vector<const void*>& WrittenTypes,
		std::vector<FEntityChunkView>& OutChunks) const
	{
		std::vector<FChangeFilterDesc> Changed;
		Changed.reserve(ChangedTypes.size());
		for (std::size_t Index = 0; Index < ChangedTypes.size(); ++Index)
		{
			Changed.push_back(FChangeFilterDesc{ ChangedTypes[Index], ChangedSince[Index] });
		}

		FEntityQueryDesc Desc{};
		Desc.WithAll        = std::span<const void* const>(AllTypes.data(), AllTypes.size());
		Desc.WithNone       = std::span<const void* const>(WithNoneTypes.data(), WithNoneTypes.size());
		Desc.WithAny        = std::span<const void* const>(WithAnyTypes.data(), WithAnyTypes.size());
		Desc.ChangedFilters = std::span<const FChangeFilterDesc>(Changed.data(), Changed.size());
		Desc.WriteTypes     = std::span<const void* const>(WrittenTypes.data(), WrittenTypes.size());

		Registry->QueryChunksRaw(Desc, OutChunks);
	}

	IECSRegistry*              Registry = nullptr;
	std::vector<const void*>   WithAllTypes;
	std::vector<const void*>   WithNoneTypes;
	std::vector<const void*>   WithAnyTypes;
	std::vector<const void*>   WriteTypes;
	std::vector<const void*>   ChangedTypes;
	std::vector<std::uint64_t> ChangedSince;
};

/// @brief Definition of `IECSRegistry::Query()` (declared there, builder complete only here).
inline FEntityQueryBuilder IECSRegistry::Query()
{
	return FEntityQueryBuilder(*this);
}

} // namespace Maho