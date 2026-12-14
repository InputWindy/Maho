/// @file
/// @brief Anonymous `ECS.dll` module: the multi-instance factory (`IECSService`) that OWNS every
///        independent archetype data container (`IECSRegistry`).
///
/// Architecture red lines (M4 Step 4.3):
///   - ZERO business knowledge: no `Math`, no `SceneMirror`, no `Components`, no `Platform`, no `RHI`,
///     no `Render`, and no notion of a world / a scheduled extension point / a system phase / a frame
///     build. A component is any `CComponent` POD identified by `Maho::TypeToken<T>()`.
///     `CMakeLists.txt` therefore keeps exactly one dependency: `PRIVATE_DEPS Log.Interfaces`.
///   - The module owns NO task graph, NO worker pool and NO delegate. It only creates / destroys data
///     containers: who drives a container, in which order, and how many exist is entirely the caller's
///     business (an editor may hold edit-state + PIE + preview + test containers side by side).
///   - Every container is fully independent: its own component records, archetypes, chunks, entity
///     slots, free list, write clock and query cache. Nothing but the factory pointer is shared.
///   - Storage is Archetype + 16 KB 64 B-aligned SoA chunks (see `ArchetypeStorage.h`).

#include <Core/Module/Module.h>
#include <ECS/EntityCommandBuffer.h>
#include <ECS/IECS.h>

#include "ArchetypeStorage.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

/// @brief ONE archetype data container: a thin, owning adapter over the private storage engine.
class FECSRegistry final : public Maho::IECSRegistry
{
public:
	explicit FECSRegistry(std::string InName)
		: Name(std::move(InName))
	{
	}

	// ── Identity ──────────────────────────────────────────────────────────────────────────

	[[nodiscard]] std::string_view GetName() const noexcept override { return Name; }

	// ── Component registry ────────────────────────────────────────────────────────────────

	bool RegisterComponentRaw(const Maho::FComponentTypeDesc& Desc) override
	{
		return Storage.RegisterComponent(Desc);
	}

	[[nodiscard]] std::uint8_t* GetOrCreateComponentLedgerTokenRaw(const void* TypeId) override
	{
		return Storage.GetOrCreateLedgerToken(TypeId);
	}

	[[nodiscard]] std::size_t GetRegisteredComponentCount() const noexcept override
	{
		return Storage.GetRegisteredComponentCount();
	}

	[[nodiscard]] std::size_t GetArchetypeCount() const noexcept override
	{
		return Storage.GetArchetypeCount();
	}

	[[nodiscard]] std::size_t GetChunkCount() const noexcept override
	{
		return Storage.GetChunkCount();
	}

	// ── Entities ──────────────────────────────────────────────────────────────────────────

	Maho::FEntity CreateEntityRaw(std::span<const Maho::FComponentTypeDesc> Types,
		std::span<const void* const> InitialData) override
	{
		return Storage.CreateEntity(Types, InitialData);
	}

	bool DestroyEntity(Maho::FEntity Entity) override
	{
		return Storage.DestroyEntity(Entity);
	}

	[[nodiscard]] bool IsAlive(Maho::FEntity Entity) const noexcept override
	{
		return Storage.IsAlive(Entity);
	}

	[[nodiscard]] std::size_t GetEntityCount() const noexcept override
	{
		return Storage.GetEntityCount();
	}

	void Clear() override
	{
		Storage.Clear();
	}

	bool AddComponentRaw(Maho::FEntity Entity, const Maho::FComponentTypeDesc& Desc,
		const void* Data) override
	{
		return Storage.AddComponent(Entity, Desc, Data);
	}

	bool RemoveComponentRaw(Maho::FEntity Entity, const void* TypeId) override
	{
		return Storage.RemoveComponent(Entity, TypeId);
	}

	[[nodiscard]] bool HasComponentRaw(Maho::FEntity Entity, const void* TypeId) const noexcept override
	{
		return Storage.HasComponent(Entity, TypeId);
	}

	[[nodiscard]] void* GetComponentRaw(Maho::FEntity Entity, const void* TypeId,
		bool bMarkWritten) noexcept override
	{
		return Storage.GetComponent(Entity, TypeId, bMarkWritten);
	}

	[[nodiscard]] const void* GetComponentConstRaw(Maho::FEntity Entity,
		const void* TypeId) const noexcept override
	{
		return Storage.GetComponentConst(Entity, TypeId);
	}

	// ── Queries + data clock ──────────────────────────────────────────────────────────────

	void QueryChunksRaw(const Maho::FEntityQueryDesc& Desc,
		std::vector<Maho::FEntityChunkView>& OutChunks) override
	{
		Storage.QueryChunks(Desc, OutChunks);
	}

	[[nodiscard]] std::uint64_t GetCurrentFrame() const noexcept override
	{
		return CurrentFrame;
	}

	[[nodiscard]] std::uint64_t GetWriteVersion() const noexcept override
	{
		return Storage.GetWriteVersion();
	}

	void BeginFrame(std::uint64_t FrameNumber) override
	{
		CurrentFrame = FrameNumber;
		Storage.SetWriteVersion(FrameNumber);
	}

	// Optional change tracking

	bool ConfigureChanges(std::size_t Capacity) override
	{
		return Storage.ConfigureChanges(Capacity);
	}

	bool PublishChanges() noexcept override
	{
		return Storage.PublishChanges();
	}

	bool PrepareChanges(std::size_t Writes, std::size_t Destructions) override
	{
		return Storage.PrepareChanges(Writes, Destructions);
	}

	Maho::FChangeWindow ReadChanges(Maho::FChangeCursor After) const noexcept override
	{
		return Storage.ReadChanges(After);
	}

	std::span<const Maho::FEntity> ResolveChangedChunk(Maho::FChangeCursor Upper,
		Maho::FChangeLocation Location) const noexcept override
	{
		return Storage.ResolveChangedChunk(Upper, Location);
	}

	bool LocateEntity(Maho::FEntity Entity, Maho::FChangeLocation& OutLocation) const noexcept override
	{
		return Storage.LocateEntity(Entity, OutLocation);
	}

	bool QuerySelectedChunkRaw(const Maho::FEntityQueryDesc& Desc, std::span<const Maho::FChangeLocation> Rows,
		Maho::FEntityChunkView& OutChunk) noexcept override
	{
		return Storage.QuerySelectedChunk(Desc, Rows, OutChunk);
	}

	// ── Entity command buffer playback ────────────────────────────────────────────────────

	void Playback(Maho::FEntityCommandBuffer& Buffer) override
	{
		// Leave an unfinished recording for a later barrier. A rejected pass
		// must be discarded explicitly, never replay its accepted prefix.
		if (!Buffer.CanPlayback())
		{
			return;
		}
		const std::size_t SlotCount = Buffer.SlotCount();
		for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
		{
			const std::span<const Maho::FEcbCommand> Commands = Buffer.Commands(Slot);
			const std::byte* const                   Payload  = Buffer.PayloadAt(Slot);

			for (const Maho::FEcbCommand& Command : Commands)
			{
				switch (Command.Type)
				{
				case Maho::EEcbCommandType::DestroyEntity:
					(void)Storage.DestroyEntity(Command.Entity);
					break;

				case Maho::EEcbCommandType::AddComponent:
					PlaybackAddComponent(Command, Payload);
					break;

				case Maho::EEcbCommandType::RemoveComponent:
					PlaybackRemoveComponent(Command, Payload);
					break;

				case Maho::EEcbCommandType::CreateEntity:
					PlaybackCreateEntity(Command, Payload);
					break;
				}
			}
		}

		Buffer.Clear();
	}

private:
	/// @brief Reads a descriptor out of the byte arena (memcpy: the arena is unaligned by design).
	[[nodiscard]] static Maho::FComponentTypeDesc DescriptorAt(const std::byte* Base,
		std::size_t Index) noexcept
	{
		Maho::FComponentTypeDesc Desc{};
		std::memcpy(&Desc, Base + Index * sizeof(Maho::FComponentTypeDesc), sizeof(Desc));
		return Desc;
	}

	void PlaybackAddComponent(const Maho::FEcbCommand& Command, const std::byte* Payload)
	{
		if (Command.ComponentCount == 0)
		{
			return;
		}
		const Maho::FComponentTypeDesc Desc = DescriptorAt(Payload + Command.PayloadOffset, 0);
		const void* Data = (Desc.Size == 0)
			? nullptr
			: static_cast<const void*>(Payload + Command.PayloadOffset
				+ sizeof(Maho::FComponentTypeDesc));
		(void)Storage.AddComponent(Command.Entity, Desc, Data);
	}

	void PlaybackRemoveComponent(const Maho::FEcbCommand& Command, const std::byte* Payload)
	{
		if (Command.ComponentCount == 0)
		{
			return;
		}
		const Maho::FComponentTypeDesc Desc = DescriptorAt(Payload + Command.PayloadOffset, 0);
		(void)Storage.RemoveComponent(Command.Entity, Desc.TypeId);
	}

	void PlaybackCreateEntity(const Maho::FEcbCommand& Command, const std::byte* Payload)
	{
		const std::size_t Count = Command.ComponentCount;
		if (Count == 0)
		{
			(void)Storage.CreateEntity(std::span<const Maho::FComponentTypeDesc>{},
				std::span<const void* const>{});
			return;
		}

		const std::byte* const Base = Payload + Command.PayloadOffset;
		std::vector<Maho::FComponentTypeDesc> Descs;
		Descs.reserve(Count);

		// The value blobs were appended with the exact same alignment walk, so replay is a pure walk.
		std::size_t Cursor = Count * sizeof(Maho::FComponentTypeDesc);
		std::vector<const void*> Data;
		Data.reserve(Count);

		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const Maho::FComponentTypeDesc Desc = DescriptorAt(Base, Index);
			Descs.push_back(Desc);
			if (Desc.Size == 0)
			{
				Data.push_back(nullptr);
				continue;
			}
			const std::size_t Aligned = Maho::EcbAlignUp(Cursor, Desc.Alignment);
			Data.push_back(Base + Aligned);
			Cursor = Aligned + Desc.Size;
		}

		(void)Storage.CreateEntity(std::span<const Maho::FComponentTypeDesc>(Descs.data(), Descs.size()),
			std::span<const void* const>(Data.data(), Data.size()));
	}

	/// @brief The container's diagnostics name (`IECSService::CreateRegistry(Name)`).
	std::string Name;

	/// @brief The private archetype / chunk engine this container OWNS.
	Maho::Detail::FArchetypeStorage Storage;

	/// @brief The frame the owner last declared (`BeginFrame`); the write clock lives in `Storage`.
	std::uint64_t CurrentFrame = 0;
};

/// @brief The anonymous `ECS` module: `IModule` + the multi-instance `IECSService` factory.
class FECSModule final : public Maho::IModule, public Maho::IECSService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IECSService>(static_cast<Maho::IECSService*>(this)))
		{
			Maho::ReportError("ECS: failed to register the IECSService factory");
			return false;
		}
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::IECSService>(static_cast<Maho::IECSService*>(this));

		// Destroying a container frees every chunk it owns, so nothing outlives the module.
		Registries.clear();
		NextAnonymousId = 0;
	}

	// ── IECSService ────────────────────────────────────────────────────────────────────────

	[[nodiscard]] Maho::IECSRegistry* CreateRegistry(std::string_view Name) override
	{
		std::string ContainerName(Name);
		if (ContainerName.empty())
		{
			ContainerName = "ECSRegistry#" + std::to_string(NextAnonymousId++);
		}

		auto Registry = std::make_unique<FECSRegistry>(std::move(ContainerName));
		Maho::IECSRegistry* const Handle = Registry.get();
		Registries.push_back(std::move(Registry));
		return Handle;
	}

	bool DestroyRegistry(Maho::IECSRegistry* Registry) override
	{
		if (Registry == nullptr)
		{
			return false;
		}

		// Ownership check by POINTER IDENTITY: a container this factory did not create is never freed
		// here (a foreign / already-destroyed pointer answers `false` instead of corrupting memory).
		for (auto It = Registries.begin(); It != Registries.end(); ++It)
		{
			if (It->get() != Registry)
			{
				continue;
			}
			Registries.erase(It);
			return true;
		}
		return false;
	}

	[[nodiscard]] std::size_t GetRegistryCount() const noexcept override
	{
		return Registries.size();
	}

	[[nodiscard]] bool IsEntityAlive(Maho::FEntity Entity) const noexcept override
	{
		if (!Entity.IsValid())
		{
			return false;
		}
		// The service owns every container, so it is the ONE object that can answer a question asked
		// about a bare handle. The early `IsValid` keeps the null handle (Generation == 0) from scanning.
		for (const std::unique_ptr<FECSRegistry>& Registry : Registries)
		{
			if (Registry->IsAlive(Entity))
			{
				return true;
			}
		}
		return false;
	}

private:
	/// @brief Every live container, in creation order (`unique_ptr`: handles stay address-stable).
	std::vector<std::unique_ptr<FECSRegistry>> Registries;

	/// @brief Suffix of an anonymous container (`CreateRegistry({})`), stable per process run.
	std::size_t NextAnonymousId = 0;
};

} // namespace

static constexpr const char* KECSDependencies[] = { "Log", nullptr };

MAHO_IMPLEMENT_MODULE(FECSModule, "ECS", KECSDependencies)
