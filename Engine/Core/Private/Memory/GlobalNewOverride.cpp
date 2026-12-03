/// @file
/// @brief Process-wide C++ allocation entry points, forwarded to `Maho::FMemory`.
///
/// This ONE translation unit is compiled into every self-built DLL and EXE (see
/// `maho_attach_global_new` in `cmake/MahoPlugin.cmake`). That is the whole heap-safety argument on
/// Windows: a module that is compiled with this file allocates and frees through `MahoCore.dll`'s
/// `FMemory`, so returning memory across a module boundary can never pair one CRT heap with another.
/// The dangerous shape is a module WITHOUT this file mixed with one that has it -- hence attaching it
/// is automatic for every `maho_add_plugin` target and explicit for every sample executable, with
/// `NO_GLOBAL_NEW` as the deliberate, documented escape hatch.
///
/// Deliberate non-goals:
///   - **C `malloc` / `free` are NOT hooked.** Third-party code that allocates with `malloc` and frees
///     with `free` keeps working against the CRT heap; only C++ `new` / `delete` (and every library
///     that uses them, statically linked ones included) is rerouted.
///   - **No `operator new` recursion.** `FMemory`'s backend is `_aligned_malloc`, never `new`, so the
///     forwarding chain terminates immediately.
///
/// Contract details the standard requires and this file implements:
///   - `new(0)` returns a usable, non-null pointer (one byte is allocated).
///   - `delete(nullptr)` is a no-op, in every overload.
///   - The throwing overloads throw `std::bad_alloc`; the `nothrow` overloads return `nullptr`.
///   - Sized and aligned `delete` forms are provided so an over-aligned object is released through the
///     header that recorded its alignment, not through a guessed one.
#include <Core/Memory/Memory.h>

#include <cstddef>
#include <new>

#if !defined(MAHO_NO_GLOBAL_NEW)

namespace
{

/// @brief Allocates or throws. Never returns `nullptr`.
[[nodiscard]] void* MahoNewOrThrow(std::size_t Size, std::size_t Alignment)
{
	void* Block = ::Maho::FMemory::Malloc(Size, Alignment);
	if (Block == nullptr)
	{
		throw std::bad_alloc();
	}
	return Block;
}

/// @brief Allocates or returns `nullptr` (the `nothrow` contract). Never throws.
[[nodiscard]] void* MahoNewNoThrow(std::size_t Size, std::size_t Alignment) noexcept
{
	return ::Maho::FMemory::Malloc(Size, Alignment);
}

[[nodiscard]] constexpr std::size_t ToAlignment(std::align_val_t Alignment) noexcept
{
	return static_cast<std::size_t>(Alignment);
}

} // namespace

// ── Throwing, default alignment ─────────────────────────────────────────────────────────────────

void* operator new(std::size_t Size)
{
	return MahoNewOrThrow(Size, ::Maho::FMemory::KDefaultAlignment);
}

void* operator new[](std::size_t Size)
{
	return MahoNewOrThrow(Size, ::Maho::FMemory::KDefaultAlignment);
}

void operator delete(void* Ptr) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

void operator delete[](void* Ptr) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

// ── Sized delete (the compiler's preferred form; the size is redundant because the header knows) ──

void operator delete(void* Ptr, std::size_t) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

void operator delete[](void* Ptr, std::size_t) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

// ── Nothrow ─────────────────────────────────────────────────────────────────────────────────────

void* operator new(std::size_t Size, const std::nothrow_t&) noexcept
{
	return MahoNewNoThrow(Size, ::Maho::FMemory::KDefaultAlignment);
}

void* operator new[](std::size_t Size, const std::nothrow_t&) noexcept
{
	return MahoNewNoThrow(Size, ::Maho::FMemory::KDefaultAlignment);
}

void operator delete(void* Ptr, const std::nothrow_t&) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

void operator delete[](void* Ptr, const std::nothrow_t&) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

// ── Over-aligned (C++17 `std::align_val_t` family, required for `alignas(>16)` types) ───────────

void* operator new(std::size_t Size, std::align_val_t Alignment)
{
	return MahoNewOrThrow(Size, ToAlignment(Alignment));
}

void* operator new[](std::size_t Size, std::align_val_t Alignment)
{
	return MahoNewOrThrow(Size, ToAlignment(Alignment));
}

void operator delete(void* Ptr, std::align_val_t) noexcept
{
	// The alignment needs no handling at release time: `FMemory::Free` reads it from the header.
	::Maho::FMemory::Free(Ptr);
}

void operator delete[](void* Ptr, std::align_val_t) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

void operator delete(void* Ptr, std::size_t, std::align_val_t) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

void operator delete[](void* Ptr, std::size_t, std::align_val_t) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

void* operator new(std::size_t Size, std::align_val_t Alignment, const std::nothrow_t&) noexcept
{
	return MahoNewNoThrow(Size, ToAlignment(Alignment));
}

void* operator new[](std::size_t Size, std::align_val_t Alignment, const std::nothrow_t&) noexcept
{
	return MahoNewNoThrow(Size, ToAlignment(Alignment));
}

void operator delete(void* Ptr, std::align_val_t, const std::nothrow_t&) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

void operator delete[](void* Ptr, std::align_val_t, const std::nothrow_t&) noexcept
{
	::Maho::FMemory::Free(Ptr);
}

#endif // !defined(MAHO_NO_GLOBAL_NEW)