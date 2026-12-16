/// @file
/// @brief `CoreMemoryContract` -- MahoCore's two process-wide foundations, each with its positive
///        contract AND the input it must REFUSE.
///
/// Covered mechanisms (both live in `MahoCore.dll`; the test links only `MahoRuntime`, which imports
/// it, so nothing here needs a plugin `.lib`):
///   1. `FMemory`      -- tag accounting, requested-size bookkeeping, alignment, and the allocator
///                        swap invariant "a block is released by the backend that PRODUCED it".
///   2. `FServiceRegistry` -- the RTTI-free cross-DLL service locator: duplicate registration and a
///                        mismatched unregister must both be refused instead of silently replacing or
///                        removing the live instance.
///
/// The negative half is the point: every one of these paths is a silent heap corruption or a silent
/// service hijack in production, so an assertion here is the only thing that can catch it early.
#include "TestFramework.h"

#include <Core/MahoCore.h>

#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#	include <malloc.h>
#else
#	include <cstdlib>
#endif

namespace
{

/// @brief Alignment every `FMemory` block must respect (`FMemory::KDefaultAlignment`).
constexpr std::size_t KContractAlignment = ::Maho::FMemory::KDefaultAlignment;

void* AllocateAligned(std::size_t Size, std::size_t Alignment) noexcept
{
#if defined(_WIN32)
	return ::_aligned_malloc(Size, Alignment);
#else
	void* Block = nullptr;
	if (::posix_memalign(&Block, Alignment, Size) != 0)
	{
		return nullptr;
	}
	return Block;
#endif
}

void ReleaseAligned(void* Block) noexcept
{
#if defined(_WIN32)
	::_aligned_free(Block);
#else
	::free(Block);
#endif
}

/// @brief A test-only `IMalloc` backend that counts traffic and never re-enters `FMemory`.
///
/// It must use the CRT aligned allocator directly -- an `IMalloc` that called `new` would recurse
/// through the process-wide `operator new` override straight back into `FMemory::Malloc`.
class FCountingMalloc final : public ::Maho::IMalloc
{
public:
	[[nodiscard]] void* Malloc(std::size_t Size, std::size_t Alignment) noexcept override
	{
		++MallocCount;
		LastRequestedSize = Size;
		LastAlignment     = Alignment;
		return AllocateAligned(Size, Alignment);
	}

	void Free(void* Block) noexcept override
	{
		if (Block != nullptr)
		{
			++FreeCount;
		}
		ReleaseAligned(Block);
	}

	[[nodiscard]] const char* GetName() const noexcept override { return "ContractTestCounting"; }

	std::size_t MallocCount       = 0;
	std::size_t FreeCount         = 0;
	std::size_t LastRequestedSize = 0;
	std::size_t LastAlignment     = 0;
};

/// @brief Restores the previous `IMalloc` backend on every exit path, including a fatal assertion.
class FScopedAllocatorSwap
{
public:
	explicit FScopedAllocatorSwap(::Maho::IMalloc* NewAllocator) noexcept
		: Previous(::Maho::FMemory::SetAllocator(NewAllocator))
	{
	}

	~FScopedAllocatorSwap() { (void)::Maho::FMemory::SetAllocator(Previous); }

	FScopedAllocatorSwap(const FScopedAllocatorSwap&)            = delete;
	FScopedAllocatorSwap& operator=(const FScopedAllocatorSwap&) = delete;

	[[nodiscard]] ::Maho::IMalloc* GetPrevious() const noexcept { return Previous; }

private:
	::Maho::IMalloc* Previous = nullptr;
};

/// @brief A one-method interface used to exercise the registry's identity contract.
class IContractPing
{
public:
	virtual ~IContractPing() = default;

	[[nodiscard]] virtual int Ping() const noexcept = 0;
};

class FContractPingService final : public IContractPing
{
public:
	explicit FContractPingService(int InValue) noexcept
		: Value(InValue)
	{
	}

	[[nodiscard]] int Ping() const noexcept override { return Value; }

private:
	int Value = 0;
};

/// @brief `FMemory`: tagging, exact requested-size accounting and the allocator-swap invariant.
void CheckMemoryContract(::Maho::Test::FCaseContext& Context)
{
	using namespace ::Maho;

	const std::size_t    AssetTag   = static_cast<std::size_t>(EMemoryTag::Asset);
	const FMemorySnapshot Baseline  = FMemory::CaptureSnapshot();
	const std::size_t     BaseBytes = Baseline.Tags[AssetTag].CurrentBytes;

	// ── positive: the calling thread's tag is recorded and the bytes are accounted exactly ──────
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Asset);
		MAHO_TEST_CHECK(Context, FMemory::GetCurrentTag() == EMemoryTag::Asset);

		void* Block = FMemory::Malloc(64);
		MAHO_TEST_REQUIRE(Context, Block != nullptr);

		MAHO_TEST_CHECK(Context, FMemory::GetAllocSize(Block) == std::size_t{ 64 });
		MAHO_TEST_CHECK(Context,
			(reinterpret_cast<std::uintptr_t>(Block) % KContractAlignment) == 0);
		MAHO_TEST_CHECK(Context, FMemory::GetTotalAllocSize(Block) >= std::size_t{ 64 });

		const FMemorySnapshot Live = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK_MSG(Context, Live.Tags[AssetTag].CurrentBytes == BaseBytes + 64,
			"per-tag live bytes must mirror the REQUESTED size, not the padded block size");
		MAHO_TEST_CHECK(Context, Live.Tags[AssetTag].AllocCount == Baseline.Tags[AssetTag].AllocCount + 1);

		// A nested scope must restore the outer tag, never leak its own outward.
		{
			FScopedMemoryTag Inner(EMemoryTag::Render);
			MAHO_TEST_CHECK(Context, FMemory::GetCurrentTag() == EMemoryTag::Render);
		}
		MAHO_TEST_CHECK(Context, FMemory::GetCurrentTag() == EMemoryTag::Asset);

		// A zero-byte request is normalised to one usable byte instead of returning `nullptr`.
		void* Empty = FMemory::Malloc(0);
		MAHO_TEST_REQUIRE(Context, Empty != nullptr);
		MAHO_TEST_CHECK(Context, FMemory::GetAllocSize(Empty) == std::size_t{ 1 });
		FMemory::Free(Empty);

		// `Realloc(..., 0)` is the documented release spelling: `nullptr` back, bytes back to zero.
		MAHO_TEST_CHECK(Context, FMemory::Realloc(Block, 0) == nullptr);
		const FMemorySnapshot Released = FMemory::CaptureSnapshot();
		MAHO_TEST_CHECK(Context, Released.Tags[AssetTag].CurrentBytes == BaseBytes);
	}

	MAHO_TEST_CHECK(Context, FMemory::GetCurrentTag() == EMemoryTag::Untagged);

	// ── negative: a pointer `FMemory` did not produce is never released or measured ─────────────
	MAHO_TEST_CHECK(Context, FMemory::GetAllocSize(nullptr) == 0);
	MAHO_TEST_CHECK(Context, FMemory::GetTotalAllocSize(nullptr) == 0);
	FMemory::Free(nullptr); // documented no-op: must neither crash nor report

	// A 512-byte scratch array with a pointer in the MIDDLE of it: the 64 bytes in front are inside
	// the array, so the header probe is in bounds and cannot match the allocation magic.
	alignas(64) std::uint64_t Foreign[64] = {};
	MAHO_TEST_CHECK(Context, FMemory::GetAllocSize(&Foreign[32]) == 0);
	MAHO_TEST_CHECK(Context, FMemory::GetTotalAllocSize(&Foreign[32]) == 0);

	// ── positive + negative: an allocator swap only affects NEW allocations ─────────────────────
	//
	// The swap is RAII-scoped so an early `MAHO_TEST_REQUIRE` return can never leave the process on a
	// test-only backend -- the next assertion in this file would then be measuring the wrong heap.
	FCountingMalloc Counter;
	IMalloc*        Previous = nullptr;
	void*           Routed   = nullptr;
	{
		FScopedAllocatorSwap Swap(&Counter);
		Previous = Swap.GetPrevious();
		MAHO_TEST_CHECK(Context, Previous != nullptr);
		MAHO_TEST_CHECK(Context, FMemory::GetAllocator() == &Counter);

		Routed = FMemory::Malloc(128);
		MAHO_TEST_REQUIRE(Context, Routed != nullptr);
		MAHO_TEST_CHECK(Context, Counter.MallocCount == 1);
		MAHO_TEST_CHECK(Context, Counter.LastRequestedSize >= 128);
		MAHO_TEST_CHECK(Context, Counter.LastAlignment >= KContractAlignment);
	}

	// Restoring the previous backend must NOT steal the block: its header remembers the producer.
	MAHO_TEST_CHECK(Context, FMemory::GetAllocator() == Previous);

	FMemory::Free(Routed);
	MAHO_TEST_CHECK_MSG(Context, Counter.FreeCount == 1,
		"a block must be released by the backend that produced it, even after a swap");

	// Negative: releasing nothing must never reach a backend.
	FMemory::Free(nullptr);
	MAHO_TEST_CHECK(Context, Counter.FreeCount == 1);
}

/// @brief `FServiceRegistry`: identity-preserving registration and refusal of the two hijack paths.
void CheckServiceRegistryContract(::Maho::Test::FCaseContext& Context)
{
	using namespace ::Maho;

	FServiceRegistry& Registry     = GetServiceRegistry();
	const std::size_t InitialCount = Registry.Count();

	FContractPingService First(7);
	MAHO_TEST_CHECK(Context, Registry.Register<IContractPing>(&First));
	MAHO_TEST_CHECK(Context, Registry.Count() == InitialCount + 1);
	MAHO_TEST_REQUIRE(Context, GetService<IContractPing>() == &First);
	MAHO_TEST_CHECK(Context, Registry.Find<IContractPing>() == &First);
	MAHO_TEST_CHECK(Context, GetService<IContractPing>()->Ping() == 7);

	// Negative: a second registration must be refused AND must not replace the live instance.
	FContractPingService Second(11);
	MAHO_TEST_CHECK(Context, !Registry.Register<IContractPing>(&Second));
	MAHO_TEST_CHECK(Context, GetService<IContractPing>() == &First);
	MAHO_TEST_CHECK(Context, GetService<IContractPing>()->Ping() == 7);
	MAHO_TEST_CHECK(Context, Registry.Count() == InitialCount + 1);

	// Negative: an unregister naming a DIFFERENT instance must not remove the live one either.
	MAHO_TEST_CHECK(Context, !Registry.Unregister<IContractPing>(&Second));
	MAHO_TEST_CHECK(Context, GetService<IContractPing>() == &First);

	// Positive: the owning instance unregisters itself and the slot really empties.
	MAHO_TEST_CHECK(Context, Registry.Unregister<IContractPing>(&First));
	MAHO_TEST_CHECK(Context, GetService<IContractPing>() == nullptr);
	MAHO_TEST_CHECK(Context, Registry.Count() == InitialCount);

	// Negative: a second unregister finds nothing to remove.
	MAHO_TEST_CHECK(Context, !Registry.Unregister<IContractPing>());
	MAHO_TEST_CHECK(Context, Registry.Count() == InitialCount);
}

void RunCoreMemoryContract(::Maho::Test::FCaseContext& Context)
{
	CheckMemoryContract(Context);
	if (Context.IsAborted())
	{
		return;
	}
	CheckServiceRegistryContract(Context);
}

} // namespace

MAHO_TEST_CASE("Core.MemoryAndServices", RunCoreMemoryContract)
