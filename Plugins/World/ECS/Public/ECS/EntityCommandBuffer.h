/// @file
/// @brief Single-writer command streams replayed by slot at a structural barrier.
///        Use OrderedEntityCommands.h for results independent of task scheduling.
///
/// Why it exists: `CreateEntity` / `DestroyEntity` / `Add*` / `Remove*` MOVE entities between 16 KB
/// chunks, so they can never run inside a `ScheduleParallel` body. The DOTS answer is to record the
/// intent into an exclusive bucket and let `IECSRegistry::Playback` apply everything afterwards,
/// slot 0..N-1, in order. All writers must finish before inspection, playback, or clearing.
///
/// Layout of one bucket: a `std::vector<FEcbCommand>` of POD headers plus one linear
/// `std::vector<std::byte>` payload arena. `CreateEntity<Ts...>` writes the descriptor table
/// followed by the initial values, so playback performs a SINGLE `CreateEntityRaw` (zero migration).
#pragma once

#include <Core/Task/WorkerPool.h>
#include <ECS/IECS.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <thread>
#include <vector>

namespace Maho
{

/// @brief What one recorded command does when it is played back.
enum class EEcbCommandType : std::uint8_t
{
	DestroyEntity   = 0,
	AddComponent    = 1,
	RemoveComponent = 2,
	CreateEntity    = 3,
};

/// @brief One recorded command header (POD; the variable-size part lives in the bucket's payload arena).
struct FEcbCommand
{
	EEcbCommandType Type = EEcbCommandType::DestroyEntity;

	/// @brief Target entity (`DestroyEntity` / `AddComponent` / `RemoveComponent`).
	FEntity Entity{};

	/// @brief Number of component descriptors at `PayloadOffset` (`CreateEntity` only).
	std::uint32_t ComponentCount = 0;

	std::uint32_t PayloadOffset = 0;
	std::uint32_t PayloadSize   = 0;
};

/// @brief Rounds `Value` up to `Alignment` (a power of two); `Alignment <= 1` is a no-op.
[[nodiscard]] constexpr std::size_t EcbAlignUp(std::size_t Value, std::size_t Alignment) noexcept
{
	return (Alignment <= 1u) ? Value : ((Value + Alignment - 1u) / Alignment) * Alignment;
}

/// Per stream, including descriptor bytes and alignment padding. Smaller budgets
/// let callers reject oversized recordings before they reach the playback ABI.
struct FEcbLimits
{
	std::uint32_t MaxPayloadBytes = UINT32_MAX;
	std::size_t MaxCommands = SIZE_MAX;
};

class FOrderedEntityCommands;

class FEntityCommandBuffer
{
public:
	class FParallelWriter;

	/// @brief Creates a buffer with one bucket per parallel recording slot.
	/// @param ParallelSlots must cover every slot if binding a pool.
	explicit FEntityCommandBuffer(std::size_t ParallelSlots = 1, FEcbLimits InLimits = {})
		: Buckets(ParallelSlots == 0 ? 1u : ParallelSlots)
		, Limits(InLimits)
	{
	}

	/// @brief Sizes the buffer for `Pool` so every worker (and the submitting thread) owns a bucket.
	explicit FEntityCommandBuffer(const FWorkerPool& Pool, FEcbLimits InLimits = {})
		: FEntityCommandBuffer(Pool.GetParallelSlotCount(), InLimits)
	{
		BoundPool.store(&Pool, std::memory_order_relaxed);
	}

	FEntityCommandBuffer(const FEntityCommandBuffer&) = delete;
	FEntityCommandBuffer& operator=(const FEntityCommandBuffer&) = delete;

	/// @brief Writer bound to this thread's own bucket (`Pool.GetCurrentParallelSlot()`).
	/// The bound pool must outlive this buffer. Concurrent external producers must
	/// use distinct explicit slots instead of sharing the pool's external slot.
	[[nodiscard]] FParallelWriter AsParallelWriter(const FWorkerPool& Pool) noexcept;

	/// @brief Writer bound to an explicit bucket (single-threaded use passes 0).
	[[nodiscard]] FParallelWriter AsParallelWriter(std::size_t SlotIndex) noexcept;

	[[nodiscard]] bool Empty() const noexcept
	{
		for (const FCommandStream& Stream : Buckets)
		{
			if (!Stream.Commands.empty())
			{
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] std::size_t CommandCount() const noexcept
	{
		std::size_t Total = 0;
		for (const FCommandStream& Stream : Buckets)
		{
			Total += Stream.Commands.size();
		}
		return Total;
	}

	[[nodiscard]] std::size_t SlotCount() const noexcept { return Buckets.size(); }

	/// The driver checks this after the producer barrier, before raw Playback.
	[[nodiscard]] bool CanPlayback() const noexcept
	{
		if (Rejected.load(std::memory_order_relaxed))
		{
			return false;
		}
		for (const auto& Stream : Buckets)
		{
			if (Stream.Claimed.test(std::memory_order_acquire))
			{
				return false;
			}
		}
		return true;
	}

	void Clear() noexcept
	{
		Rejected.store(false, std::memory_order_relaxed);
		for (FCommandStream& Stream : Buckets)
		{
			Stream.Commands.clear();
			Stream.Payload.clear();
			Stream.Sealed = false;
		}
	}

	// ── Read-only playback view (consumed by `IECSRegistry::Playback`) ────────────────────────

	[[nodiscard]] std::span<const FEcbCommand> Commands(std::size_t Slot) const noexcept
	{
		const FCommandStream& Stream = Buckets[Slot];
		return std::span<const FEcbCommand>(Stream.Commands.data(), Stream.Commands.size());
	}

	[[nodiscard]] const std::byte* PayloadAt(std::size_t Slot) const noexcept
	{
		return Buckets[Slot].Payload.data();
	}

	/// @brief One per-worker recording bucket: POD headers + a linear payload arena.
	struct FCommandStream
	{
		std::vector<FEcbCommand> Commands;
		std::vector<std::byte>   Payload;
		std::atomic_flag Claimed{};
		bool Sealed = false;
	};

private:
	friend class FOrderedEntityCommands;

	/// @brief Appends `Bytes` to the bucket's arena and returns the offset it landed at.
	std::uint32_t AppendPayload(std::size_t Slot, const void* Source, std::size_t Bytes)
	{
		std::vector<std::byte>& Arena = Buckets[Slot].Payload;
		const std::uint32_t Offset = static_cast<std::uint32_t>(Arena.size());
		const std::size_t OldSize = Arena.size();
		Arena.resize(OldSize + Bytes);
		if (Bytes != 0)
		{
			std::memcpy(Arena.data() + OldSize, Source, Bytes);
		}
		return Offset;
	}

	std::vector<FCommandStream> Buckets;
	FEcbLimits Limits;
	std::atomic<const FWorkerPool*> BoundPool{};
	std::atomic_bool Rejected{};
};

/// @brief Scoped, thread-bound lease on one bucket. Claims are per writer,
/// not per command. Rejection remains visible to the driver until Clear().
class FEntityCommandBuffer::FParallelWriter
{
public:
	FParallelWriter(FEntityCommandBuffer& InBuffer, std::size_t InSlot) noexcept
		: FParallelWriter(InBuffer, InSlot, false)
	{
	}

	FParallelWriter(const FParallelWriter&) = delete;
	FParallelWriter& operator=(const FParallelWriter&) = delete;

	~FParallelWriter()
	{
		if (Buffer)
		{
			auto& Stream = Buffer->Buckets[Slot];
			Stream.Sealed = bSeal;
			Stream.Claimed.clear(std::memory_order_release);
		}
	}

	[[nodiscard]] bool IsValid() const noexcept
	{
		return Buffer && Owner == std::this_thread::get_id();
	}

	/// @brief Records "destroy this entity" (a later command on a dead entity is silently ignored).
	bool DestroyEntity(FEntity Entity)
	{
		if (!CanAppend(0))
		{
			return false;
		}
		FEcbCommand Command{};
		Command.Type   = EEcbCommandType::DestroyEntity;
		Command.Entity = Entity;
		Buffer->Buckets[Slot].Commands.push_back(Command);
		return true;
	}

	/// @brief Records "add (or overwrite) component T with this value".
	template <CComponent T>
	bool AddComponent(FEntity Entity, const T& Value)
	{
		static_assert(!std::is_empty_v<T>, "Use AddTag<T>() for zero-byte tag components");
		if (!CanAppend(sizeof(FComponentTypeDesc) + sizeof(T)))
		{
			return false;
		}
		FEcbCommand Command{};
		Command.Type          = EEcbCommandType::AddComponent;
		Command.Entity        = Entity;
		Command.ComponentCount = 1;
		Command.PayloadSize   = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc) + sizeof(T));
		const std::array<FComponentTypeDesc, 1> Descs{ MakeComponentDesc<T>() };
		const std::uint32_t Offset = Buffer->AppendPayload(Slot, Descs.data(), sizeof(FComponentTypeDesc));
		(void)Buffer->AppendPayload(Slot, &Value, sizeof(T));
		Command.PayloadOffset = Offset;
		Buffer->Buckets[Slot].Commands.push_back(Command);
		return true;
	}

	/// @brief Records "add zero-byte tag component T".
	template <CComponent T>
	bool AddTag(FEntity Entity)
	{
		static_assert(std::is_empty_v<T>, "AddTag<T> requires an empty (tag) component struct");
		if (!CanAppend(sizeof(FComponentTypeDesc)))
		{
			return false;
		}
		FEcbCommand Command{};
		Command.Type           = EEcbCommandType::AddComponent;
		Command.Entity         = Entity;
		Command.ComponentCount = 1;
		Command.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
		const std::array<FComponentTypeDesc, 1> Descs{ MakeComponentDesc<T>() };
		Command.PayloadOffset = Buffer->AppendPayload(Slot, Descs.data(), sizeof(FComponentTypeDesc));
		Buffer->Buckets[Slot].Commands.push_back(Command);
		return true;
	}

	/// @brief Records "remove component T".
	template <CComponent T>
	bool RemoveComponent(FEntity Entity)
	{
		if (!CanAppend(sizeof(FComponentTypeDesc)))
		{
			return false;
		}
		FEcbCommand Command{};
		Command.Type           = EEcbCommandType::RemoveComponent;
		Command.Entity         = Entity;
		Command.ComponentCount = 1;
		Command.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
		const std::array<FComponentTypeDesc, 1> Descs{ MakeComponentDesc<T>() };
		Command.PayloadOffset = Buffer->AppendPayload(Slot, Descs.data(), sizeof(FComponentTypeDesc));
		Buffer->Buckets[Slot].Commands.push_back(Command);
		return true;
	}

	/// @brief Records "create an entity holding exactly these components" (tags are allowed inline).
	template <CComponent... Ts>
	bool CreateEntity(const Ts&... Values)
	{
		constexpr std::size_t Count = sizeof...(Ts);
		constexpr auto Required = []()
		{
			std::size_t Bytes = Count * sizeof(FComponentTypeDesc);
			((Bytes = std::is_empty_v<Ts> ? Bytes : EcbAlignUp(Bytes, alignof(Ts)) + sizeof(Ts)), ...);
			return Bytes;
		}();
		if (!CanAppend(Required))
		{
			return false;
		}
		const std::array<FComponentTypeDesc, Count> Descs{ MakeComponentDesc<Ts>()... };
		const std::array<const void*, Count>        Data{ PayloadOf(Values)... };

		FEcbCommand Command{};
		Command.Type           = EEcbCommandType::CreateEntity;
		Command.ComponentCount = static_cast<std::uint32_t>(Count);

		const std::size_t DescBytes = sizeof(FComponentTypeDesc) * Count;
		const std::uint32_t Offset =
			Buffer->AppendPayload(Slot, Descs.data(), DescBytes);

		// Values are appended with the SAME alignment walk that playback uses, so the reader never
		// has to guess: descriptor table first, then each non-tag value at its naturally aligned
		// offset (relative to the payload start).
		std::size_t Cursor = DescBytes;
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			if (Descs[Index].Size == 0)
			{
				continue;
			}
			const std::size_t Aligned = EcbAlignUp(Cursor, Descs[Index].Alignment);
			if (Aligned > Cursor)
			{
				// Zero-fill the alignment gap: `resize` value-initializes the new bytes.
				std::vector<std::byte>& Arena = Buffer->Buckets[Slot].Payload;
				Arena.resize(Arena.size() + (Aligned - Cursor));
				Cursor = Aligned;
			}
			(void)Buffer->AppendPayload(Slot, Data[Index], Descs[Index].Size);
			Cursor += Descs[Index].Size;
		}

		Command.PayloadOffset = Offset;
		Command.PayloadSize   = static_cast<std::uint32_t>(Cursor);
		Buffer->Buckets[Slot].Commands.push_back(Command);
		return true;
	}

private:
	friend class FOrderedEntityCommands;

	FParallelWriter(FEntityCommandBuffer& InBuffer, std::size_t InSlot, bool bInSeal) noexcept
		: Slot(InSlot)
		, bSeal(bInSeal)
	{
		if (Slot < InBuffer.Buckets.size())
		{
			auto& Stream = InBuffer.Buckets[Slot];
			if (!Stream.Claimed.test_and_set(std::memory_order_acquire))
			{
				if (!Stream.Sealed)
				{
					Buffer = &InBuffer;
					return;
				}
				Stream.Claimed.clear(std::memory_order_release);
			}
		}
		InBuffer.Rejected.store(true, std::memory_order_relaxed);
	}

	bool CanAppend(std::size_t Bytes) const noexcept
	{
		if (!Buffer)
		{
			return false;
		}
		const auto& Stream = Buffer->Buckets[Slot];
		if (!IsValid() || Stream.Commands.size() >= Buffer->Limits.MaxCommands
			|| Bytes > Buffer->Limits.MaxPayloadBytes - Stream.Payload.size())
		{
			Buffer->Rejected.store(true, std::memory_order_relaxed);
			return false;
		}
		return true;
	}

	template <CComponent T>
	[[nodiscard]] static const void* PayloadOf(const T& Value) noexcept
	{
		return std::is_empty_v<T> ? nullptr : static_cast<const void*>(&Value);
	}

	FEntityCommandBuffer* Buffer = nullptr;
	std::size_t           Slot   = 0;
	std::thread::id       Owner  = std::this_thread::get_id();
	bool                  bSeal  = false;
};

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
	const FWorkerPool& Pool) noexcept
{
	if (Pool.GetParallelSlotCount() <= Buckets.size())
	{
		const auto* Expected = BoundPool.load(std::memory_order_relaxed);
		if (Expected == nullptr)
		{
			BoundPool.compare_exchange_strong(Expected, &Pool, std::memory_order_relaxed);
		}
		if (!Expected || Expected == &Pool)
		{
			return AsParallelWriter(Pool.GetCurrentParallelSlot());
		}
	}
	return AsParallelWriter(Buckets.size());
}

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
	std::size_t SlotIndex) noexcept
{
	return FParallelWriter(*this, SlotIndex);
}

} // namespace Maho
