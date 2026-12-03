/// @file
/// @brief Per-worker, lock-free entity command buffer (ECB): record structural changes from inside a
///        parallel query, then replay them deterministically at the frame boundary.
///
/// Why it exists: `CreateEntity` / `DestroyEntity` / `Add*` / `Remove*` MOVE entities between 16 KB
/// chunks, so they can never run inside a `ScheduleParallel` body. The DOTS answer is to record the
/// intent into a per-worker bucket (no locks, no allocation in the hot path beyond the bucket's own
/// byte arena) and let `IECSRegistry::Playback` apply everything afterwards, slot 0..N-1, in order.
///
/// Layout of one bucket: a `std::vector<FEcbCommand>` of POD headers plus one linear
/// `std::vector<std::byte>` payload arena. `CreateEntity<Ts...>` writes the descriptor table
/// followed by the initial values, so playback performs a SINGLE `CreateEntityRaw` (zero migration).
#pragma once

#include <Core/Task/WorkerPool.h>
#include <ECS/IECS.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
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
[[nodiscard]] inline std::size_t EcbAlignUp(std::size_t Value, std::size_t Alignment) noexcept
{
	return (Alignment <= 1u) ? Value : ((Value + Alignment - 1u) / Alignment) * Alignment;
}

class FEntityCommandBuffer
{
public:
	class FParallelWriter;

	/// @brief Creates a buffer with one bucket per parallel recording slot.
	/// @param ParallelSlots must be at least the pool's parallel slot count for true lock freedom.
	explicit FEntityCommandBuffer(std::size_t ParallelSlots = 1)
	{
		Buckets.resize((ParallelSlots == 0) ? 1u : ParallelSlots);
	}

	/// @brief Sizes the buffer for `Pool` so every worker (and the submitting thread) owns a bucket.
	explicit FEntityCommandBuffer(const FWorkerPool& Pool)
		: FEntityCommandBuffer(Pool.GetParallelSlotCount())
	{
	}

	FEntityCommandBuffer(const FEntityCommandBuffer&) = delete;
	FEntityCommandBuffer& operator=(const FEntityCommandBuffer&) = delete;

	/// @brief Writer bound to this thread's own bucket (`Pool.GetCurrentParallelSlot()`).
	/// @warning The caller must have sized the buffer for that pool, otherwise two threads share a
	///          bucket (the slot is taken modulo the bucket count to keep the index in range).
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

	void Clear() noexcept
	{
		for (FCommandStream& Stream : Buckets)
		{
			Stream.Commands.clear();
			Stream.Payload.clear();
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
	};

private:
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
};

/// @brief Recording handle for ONE bucket: no locks, no atomics, no cross-thread sharing.
class FEntityCommandBuffer::FParallelWriter
{
public:
	FParallelWriter(FEntityCommandBuffer& InBuffer, std::size_t InSlot) noexcept
		: Buffer(&InBuffer)
		, Slot(InSlot)
	{
	}

	/// @brief Records "destroy this entity" (a later command on a dead entity is silently ignored).
	void DestroyEntity(FEntity Entity)
	{
		FEcbCommand Command{};
		Command.Type   = EEcbCommandType::DestroyEntity;
		Command.Entity = Entity;
		Buffer->Buckets[Slot].Commands.push_back(Command);
	}

	/// @brief Records "add (or overwrite) component T with this value".
	template <CComponent T>
	void AddComponent(FEntity Entity, const T& Value)
	{
		static_assert(!std::is_empty_v<T>, "Use AddTag<T>() for zero-byte tag components");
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
	}

	/// @brief Records "add zero-byte tag component T".
	template <CComponent T>
	void AddTag(FEntity Entity)
	{
		static_assert(std::is_empty_v<T>, "AddTag<T> requires an empty (tag) component struct");
		FEcbCommand Command{};
		Command.Type           = EEcbCommandType::AddComponent;
		Command.Entity         = Entity;
		Command.ComponentCount = 1;
		Command.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
		const std::array<FComponentTypeDesc, 1> Descs{ MakeComponentDesc<T>() };
		Command.PayloadOffset = Buffer->AppendPayload(Slot, Descs.data(), sizeof(FComponentTypeDesc));
		Buffer->Buckets[Slot].Commands.push_back(Command);
	}

	/// @brief Records "remove component T".
	template <CComponent T>
	void RemoveComponent(FEntity Entity)
	{
		FEcbCommand Command{};
		Command.Type           = EEcbCommandType::RemoveComponent;
		Command.Entity         = Entity;
		Command.ComponentCount = 1;
		Command.PayloadSize    = static_cast<std::uint32_t>(sizeof(FComponentTypeDesc));
		const std::array<FComponentTypeDesc, 1> Descs{ MakeComponentDesc<T>() };
		Command.PayloadOffset = Buffer->AppendPayload(Slot, Descs.data(), sizeof(FComponentTypeDesc));
		Buffer->Buckets[Slot].Commands.push_back(Command);
	}

	/// @brief Records "create an entity holding exactly these components" (tags are allowed inline).
	template <CComponent... Ts>
	void CreateEntity(const Ts&... Values)
	{
		constexpr std::size_t Count = sizeof...(Ts);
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
	}

private:
	template <CComponent T>
	[[nodiscard]] static const void* PayloadOf(const T& Value) noexcept
	{
		return std::is_empty_v<T> ? nullptr : static_cast<const void*>(&Value);
	}

	FEntityCommandBuffer* Buffer = nullptr;
	std::size_t           Slot   = 0;
};

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
	const FWorkerPool& Pool) noexcept
{
	return AsParallelWriter(Pool.GetCurrentParallelSlot());
}

inline FEntityCommandBuffer::FParallelWriter FEntityCommandBuffer::AsParallelWriter(
	std::size_t SlotIndex) noexcept
{
	return FParallelWriter(*this, SlotIndex % Buckets.size());
}

} // namespace Maho