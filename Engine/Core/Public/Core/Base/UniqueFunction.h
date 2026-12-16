/// @file
/// @brief Move-only callable wrapper with inline small-buffer optimization (`TUniqueFunction`).
///
/// Replaces `std::function<void()>` on the task hot path for two critical reasons:
///   1. Zero heap allocation for closures <= `InlineBytes` (default 64 bytes — covers ~5-7 TRead/TWrite
///      handles + scalar parameters inline inside `FTaskNode`).
///   2. Supports move-only captures (`std::unique_ptr`, file handles, staging buffers, etc.).
#pragma once

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace Maho
{

template <typename TSignature, std::size_t InlineBytes = 64>
class TUniqueFunction;

template <typename TReturn, typename... TArgs, std::size_t InlineBytes>
class TUniqueFunction<TReturn(TArgs...), InlineBytes>
{
	static_assert(InlineBytes >= sizeof(void*), "InlineBytes must be at least pointer-sized");

	struct FVTable
	{
		TReturn (*Invoke)(void* Storage, TArgs&&... Args);
		void    (*Move)(void* Dst, void* Src) noexcept;
		void    (*Destroy)(void* Storage) noexcept;
	};

	template <typename TCallable>
	static constexpr bool BIsInline =
		(sizeof(TCallable) <= InlineBytes)
		&& (alignof(TCallable) <= alignof(std::max_align_t))
		&& std::is_nothrow_move_constructible_v<TCallable>;

	template <typename TCallable>
	static const FVTable* GetInlineVTable() noexcept
	{
		static constexpr FVTable Table{
			[](void* Storage, TArgs&&... Args) -> TReturn
			{
				auto* Obj = std::launder(static_cast<TCallable*>(Storage));
				return (*Obj)(std::forward<TArgs>(Args)...);
			},
			[](void* Dst, void* Src) noexcept
			{
				auto* SrcObj = std::launder(static_cast<TCallable*>(Src));
				::new (Dst) TCallable(std::move(*SrcObj));
				SrcObj->~TCallable();
			},
			[](void* Storage) noexcept
			{
				std::launder(static_cast<TCallable*>(Storage))->~TCallable();
			}
		};
		return &Table;
	}

	template <typename TCallable>
	static const FVTable* GetHeapVTable() noexcept
	{
		static constexpr FVTable Table{
			[](void* Storage, TArgs&&... Args) -> TReturn
			{
				auto* Ptr = *std::launder(static_cast<TCallable**>(Storage));
				return (*Ptr)(std::forward<TArgs>(Args)...);
			},
			[](void* Dst, void* Src) noexcept
			{
				auto** SrcSlot = std::launder(static_cast<TCallable**>(Src));
				::new (Dst) TCallable*(*SrcSlot);
				*SrcSlot = nullptr;
			},
			[](void* Storage) noexcept
			{
				auto** Slot = std::launder(static_cast<TCallable**>(Storage));
				delete *Slot;
				*Slot = nullptr;
			}
		};
		return &Table;
	}

public:
	constexpr TUniqueFunction() noexcept = default;
	constexpr TUniqueFunction(std::nullptr_t) noexcept {}

	~TUniqueFunction()
	{
		Reset();
	}

	TUniqueFunction(const TUniqueFunction&) = delete;
	TUniqueFunction& operator=(const TUniqueFunction&) = delete;

	TUniqueFunction(TUniqueFunction&& Other) noexcept
		: VTable(Other.VTable)
	{
		if (VTable != nullptr)
		{
			VTable->Move(Storage, Other.Storage);
			Other.VTable = nullptr;
		}
	}

	TUniqueFunction& operator=(TUniqueFunction&& Other) noexcept
	{
		if (this != &Other)
		{
			Reset();
			VTable = Other.VTable;
			if (VTable != nullptr)
			{
				VTable->Move(Storage, Other.Storage);
				Other.VTable = nullptr;
			}
		}
		return *this;
	}

	TUniqueFunction& operator=(std::nullptr_t) noexcept
	{
		Reset();
		return *this;
	}

	template <typename TCallable>
		requires (!std::is_same_v<std::decay_t<TCallable>, TUniqueFunction>
			&& !std::is_same_v<std::decay_t<TCallable>, std::nullptr_t>
			&& std::is_invocable_r_v<TReturn, std::decay_t<TCallable>&, TArgs...>)
	TUniqueFunction(TCallable&& Callable)
	{
		using FDecayed = std::decay_t<TCallable>;
		if constexpr (std::is_pointer_v<FDecayed> || std::is_member_pointer_v<FDecayed>)
		{
			if (Callable == nullptr)
			{
				return;
			}
		}

		if constexpr (BIsInline<FDecayed>)
		{
			::new (Storage) FDecayed(std::forward<TCallable>(Callable));
			VTable = GetInlineVTable<FDecayed>();
		}
		else
		{
			FDecayed* HeapObj = new FDecayed(std::forward<TCallable>(Callable));
			::new (Storage) FDecayed*(HeapObj);
			VTable = GetHeapVTable<FDecayed>();
		}
	}

	void Reset() noexcept
	{
		if (VTable != nullptr)
		{
			VTable->Destroy(Storage);
			VTable = nullptr;
		}
	}

	[[nodiscard]] explicit operator bool() const noexcept { return VTable != nullptr; }

	TReturn operator()(TArgs... Args)
	{
		return VTable->Invoke(Storage, std::forward<TArgs>(Args)...);
	}

private:
	alignas(std::max_align_t) std::byte Storage[InlineBytes]{};
	const FVTable*                      VTable = nullptr;
};

/// @brief Default 64-byte inline SBO move-only task callable.
using FTaskCallable = TUniqueFunction<void(), 64>;

} // namespace Maho
