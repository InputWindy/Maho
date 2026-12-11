/// @file
/// @brief Anonymous `VFX.dll`: the deterministic emitter-stack particle / ribbon simulator behind
///        `IVfxService`.
///
/// Structure, and the reasons it is shaped this way:
///   - **SoA pools, never AoS.** Each emitter owns parallel arrays (position, velocity, age, lifetime,
///     size, colour, per-particle seed). The integrate pass touches position+velocity only, so a pool
///     walk is a linear scan of contiguous floats instead of a 68-byte stride.
///   - **Free slots are a stack seeded in descending order.** The first spawn of a fresh pool lands in
///     slot 0, the second in slot 1, and so on, so "which slot did the third particle get" is a
///     property of the pool, not of allocator state. That is what makes the render batch order
///     reproducible frame to frame.
///   - **Per-particle random state.** A spawn draws a 32-bit seed from the instance stream and the
///     particle then carries it. Curl-noise phase and any later per-particle jitter read from that
///     seed, so a particle's trajectory does not depend on how many other particles exist -- which is
///     the difference between "deterministic" and "deterministic if the counts match".
///   - **One callback for collision.** The SDF probe is a plain C function pointer. The simulator
///     never links physics, voxels or terrain; a caller can answer with a plane, a sphere or a baked
///     field.
///   - **No thread, no device.** `Tick` advances state, `BuildRenderBatch` exports arrays. An indirect
///     draw consumes those arrays; nothing here knows a command buffer exists.
#include <VFX/IVFX.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using Maho::EVfxRenderType;
using Maho::EVfxSortModeType;
using Maho::FVec3;
using Maho::FVec4;
using Maho::FVfxEmitterDesc;
using Maho::FVfxInstanceHandle;
using Maho::FVfxMeshInstance;
using Maho::FVfxRenderBatch;
using Maho::FVfxRibbonVertex;
using Maho::FVfxSdfSampleFn;
using Maho::FVfxSpriteInstance;
using Maho::FVfxStats;
using Maho::FVfxSystemDesc;

/// @brief Hard cap on exported ribbon vertices (a runaway trail must not size an allocation).
inline constexpr std::uint32_t KVfxMaxRibbonVertices = 65536u;
/// @brief 'no free slot' sentinel returned by the spawn helper.
inline constexpr std::uint32_t KInvalidParticleSlot = 0xFFFFFFFFu;
/// @brief Upper bound on spawns one emitter may perform in a single tick (hostile `Dt` guard).
inline constexpr std::uint32_t KVfxMaxSpawnsPerTick = 4096u;
/// @brief Clock rate of the curl-noise phase drift, in radians per second.
inline constexpr float KVfxNoiseTimeScale = 0.7f;
/// @brief Hard cap on exported mesh-particle instances (a runaway emitter must not size an allocation).
inline constexpr std::uint32_t KVfxMaxMeshInstances = 65536u;

/// @brief One precomputed sort key of an exported range, plus that element's ORIGINAL range position.
///
/// The original position is the tie-break, and it is the whole reason this record exists: `std::sort` is
/// NOT stable, so two particles at the same depth would otherwise be free to swap between two identical
/// frames -- which would break the "same seed + same camera => same exported bytes" contract that every
/// other part of this plugin keeps.
struct FVfxSortEntry
{
	float         Key   = 0.0f;
	std::uint32_t Order = 0;
};

/// @brief Sorts one exported range FAR-FIRST (the alpha-blending order), deterministically.
///
/// Sorts in place through a reused permutation scratch, so a steady-state frame allocates nothing. Both
/// exported element types carry a leading `Position`, which is the only field the key reads.
/// @param Elements     The WHOLE exported array; only `[Begin, End)` is touched.
/// @param SortMode     `ViewDepth` uses `dot(P - Cam, Dir)`, `ViewDistance` uses `length(P - Cam)`.
template <typename TElement>
void SortRangeFarFirst(std::span<TElement> Elements, std::uint32_t Begin, std::uint32_t End,
	const FVec3& CameraPosition, const FVec3& CameraDirection, EVfxSortModeType SortMode,
	std::vector<FVfxSortEntry>& Entries, std::vector<TElement>& Scratch)
{
	const std::uint32_t Count = End - Begin;
	if (Count < 2u)
	{
		return;
	}

	Entries.resize(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const FVec3 Offset = Elements[Begin + Index].Position - CameraPosition;
		Entries[Index].Key = (SortMode == EVfxSortModeType::ViewDistance)
			? Offset.Length()
			: Offset.Dot(CameraDirection);
		Entries[Index].Order = Index;
	}

	std::sort(Entries.begin(), Entries.end(), [](const FVfxSortEntry& Left, const FVfxSortEntry& Right)
	{
		if (Left.Key != Right.Key)
		{
			return Left.Key > Right.Key; // FAR first: the far particle is blended first
		}
		return Left.Order < Right.Order; // deterministic tie-break (pool order)
	});

	Scratch.resize(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		Scratch[Index] = Elements[Begin + Entries[Index].Order];
	}
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		Elements[Begin + Index] = Scratch[Index];
	}
}

/// @brief One emitter's SoA pool.
struct FEmitterRuntime
{
	FVfxEmitterDesc Desc{};

	std::vector<FVec3>    Positions;
	std::vector<FVec3>    Velocities;
	std::vector<float>    Ages;
	std::vector<float>    Lifetimes;
	std::vector<float>    Sizes;
	std::vector<FVec4>    Colors;
	std::vector<std::uint32_t> Seeds;
	std::vector<std::uint8_t>  Alive;

	std::vector<std::uint32_t> FreeSlots;
	std::uint32_t              LiveCount  = 0;
	float                      SpawnAccumulator = 0.0f;
	bool                       bBurstDone  = false;

	/// @brief Sizes every array to `MaxParticles` and refills the free-slot stack in descending order.
	void Reset()
	{
		std::uint32_t Count = std::min(Desc.MaxParticles, Maho::KVfxMaxParticlesPerEmitter);
		Positions.assign(Count, FVec3{});
		Velocities.assign(Count, FVec3{});
		Ages.assign(Count, 0.0f);
		Lifetimes.assign(Count, 0.0f);
		Sizes.assign(Count, 0.0f);
		Colors.assign(Count, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
		Seeds.assign(Count, 0u);
		Alive.assign(Count, 0u);

		FreeSlots.clear();
		FreeSlots.reserve(Count);
		for (std::uint32_t Index = Count; Index > 0u; --Index)
		{
			FreeSlots.push_back(Index - 1u);
		}
		LiveCount        = 0;
		SpawnAccumulator = 0.0f;
		bBurstDone       = false;
	}

	[[nodiscard]] std::uint32_t Capacity() const noexcept
	{
		return static_cast<std::uint32_t>(Alive.size());
	}
};

/// @brief One live instance of a system.
struct FInstanceRuntime
{
	std::vector<FEmitterRuntime> Emitters;
	std::uint32_t SystemId   = 0;
	std::uint32_t Seed       = 0;
	std::uint32_t RngState   = 0;
	std::uint32_t Generation = 1;
	FVec3         Position{ 0.0f, 0.0f, 0.0f };
	float         Age = 0.0f;
	float         DurationSeconds = 0.0f;
	bool          bLooping = false;
	bool          bUsed    = false;
};

/// @brief A registered system: owned emitter array plus a description that views it.
struct FStoredSystem
{
	std::vector<FVfxEmitterDesc> Emitters;
	FVfxSystemDesc               Desc{};

	void RebuildView() noexcept { Desc.Emitters = Emitters; }
};

/// @brief Divergence-free curl field: `curl(sin(K*y+phi), sin(K*z+phi), sin(K*x+phi))`.
///
/// The analytic curl of that sinusoid is `-K * (cos(K*z+phi), cos(K*x+phi), cos(K*y+phi))`, which is
/// exactly divergence-free by construction -- so the turbulence pushes particles around without
/// pumping them into a corner, and it costs three cosines instead of a noise lattice.
[[nodiscard]] inline FVec3 CurlNoiseField(const FVec3& Position, float Phase) noexcept
{
	const float K = Maho::KVfxCurlFrequency;
	return FVec3{
		-K * std::cos(K * Position.Z + Phase),
		-K * std::cos(K * Position.X + Phase),
		-K * std::cos(K * Position.Y + Phase) };
}

/// @brief Per-particle noise phase derived from its seed, so it never depends on pool order.
[[nodiscard]] inline float NoisePhaseOf(std::uint32_t Seed, float ClockSeconds) noexcept
{
	const float Unit = static_cast<float>(Seed >> 8u) * (1.0f / 16777216.0f);
	return Unit * Maho::KTwoPi + ClockSeconds * KVfxNoiseTimeScale;
}

/// @brief Uniform direction inside a cone of half-angle `HalfAngleRad` around `+Y`.
[[nodiscard]] inline FVec3 SampleConeDirection(std::uint32_t& RngState, float HalfAngleRad) noexcept
{
	const float ClampedHalf = std::clamp(HalfAngleRad, 0.0f, Maho::KPi);
	const float CosMax      = std::cos(ClampedHalf);
	// Uniform on the spherical cap: `cos(theta)` uniform in [CosMax, 1].
	const float CosTheta = CosMax + (1.0f - CosMax) * Maho::VfxRandomUnit(RngState);
	const float SinTheta = std::sqrt(std::max(0.0f, 1.0f - CosTheta * CosTheta));
	const float Phi      = Maho::KTwoPi * Maho::VfxRandomUnit(RngState);
	return FVec3{ SinTheta * std::cos(Phi), CosTheta, SinTheta * std::sin(Phi) };
}

} // namespace

/// @brief The anonymous `VFX` module: `IModule` + `IVfxService`.
class FVfxModule final
	: public Maho::IModule
	, public Maho::IVfxService
{
public:
	// -- IModule ---------------------------------------------------------------------------------
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// -- lifecycle -------------------------------------------------------------------------------
	bool Startup() override;
	void Shutdown() override;
	[[nodiscard]] bool IsStarted() const noexcept override { return bStarted; }

	// -- systems ---------------------------------------------------------------------------------
	bool RegisterSystem(const FVfxSystemDesc& Desc) override;
	bool UnregisterSystem(std::uint32_t SystemId) override;
	[[nodiscard]] bool HasSystem(std::uint32_t SystemId) const override;
	[[nodiscard]] std::uint32_t GetSystemCount() const override;

	// -- instances -------------------------------------------------------------------------------
	bool SpawnSystem(std::uint32_t SystemId, const FVec3& WorldPos, std::uint32_t Seed,
		FVfxInstanceHandle& OutHandle) override;
	bool DespawnInstance(FVfxInstanceHandle Instance) override;
	bool SetInstancePosition(FVfxInstanceHandle Instance, const FVec3& WorldPos) override;
	[[nodiscard]] bool IsInstanceAlive(FVfxInstanceHandle Instance) const override;

	// -- simulation ------------------------------------------------------------------------------
	void Tick(float Dt, FVfxSdfSampleFn SdfFn, void* UserData) override;

	// -- rendering -------------------------------------------------------------------------------
	void BuildRenderBatch(FVfxRenderBatch& OutBatch) override;

	// -- diagnostics -----------------------------------------------------------------------------
	[[nodiscard]] std::uint32_t GetLiveParticleCount() const override;
	[[nodiscard]] std::uint32_t GetLiveInstanceCount() const override;
	[[nodiscard]] FVfxStats GetStats() const override;
	void Clear() override;

	// -- sorting view (Wave 2B / W2B.3, appended) ------------------------------------------------
	void SetSortView(const FVec3& CameraPosition, const FVec3& CameraDirection) override;

private:
	// -- helpers (all assume the lock is held) ---------------------------------------------------
	[[nodiscard]] FInstanceRuntime* InstanceAtUnlocked(FVfxInstanceHandle Instance);
	[[nodiscard]] const FInstanceRuntime* InstanceAtUnlocked(FVfxInstanceHandle Instance) const;
	[[nodiscard]] const FStoredSystem* SystemAtUnlocked(std::uint32_t SystemId) const;

	/// @brief Spawns one particle into an emitter pool; returns the slot index or `KInvalid`.
	std::uint32_t SpawnParticleUnlocked(FEmitterRuntime& Emitter, const FVec3& Origin,
		std::uint32_t& RngState, FVfxStats& Stats);
	/// @brief One integration step for every live particle of one emitter.
	void IntegrateEmitterUnlocked(FEmitterRuntime& Emitter, float Dt,
		float NoiseClock, FVfxSdfSampleFn SdfFn, void* UserData, FVfxStats& Stats);
	void ReleaseInstanceUnlocked(FInstanceRuntime& Instance, std::uint32_t SlotIndex);

	mutable std::shared_mutex Mutex;

	std::unordered_map<std::uint32_t, std::shared_ptr<const FStoredSystem>> Systems;
	std::vector<FInstanceRuntime>  Instances;
	std::vector<std::uint32_t>     FreeInstanceSlots;

	// Render export scratch (reused, so a steady-state frame allocates nothing).
	std::vector<FVfxSpriteInstance> SpriteScratch;
	std::vector<FVfxRibbonVertex>   RibbonScratch;
	std::vector<FVfxMeshInstance>   MeshScratch;
	/// @brief Live-slot order of one ribbon emitter, ascending (spawn order == trail order).
	std::vector<std::uint32_t>      RibbonSlotScratch;
	/// @brief Cumulative arc length of that trail, in metres, indexed like `RibbonSlotScratch`.
	std::vector<float>              RibbonArcScratch;
	/// @brief `[Begin, End)` of every exported range that asked for ViewDepth / ViewDistance sorting.
	std::vector<FVfxSortEntry>      SortEntryScratch;
	std::vector<FVfxSpriteInstance> SpriteSortScratch;
	std::vector<FVfxMeshInstance>   MeshSortScratch;

	/// @brief The camera `SetSortView` last installed (a zero direction means "do not sort").
	FVec3 SortViewPosition{ 0.0f, 0.0f, 0.0f };
	FVec3 SortViewDirection{ 0.0f, 0.0f, 0.0f };

	FVfxStats Stats{};
	bool      bStarted = false;
};

// ---------------------------------------------------------------------------------------------
// IModule
// ---------------------------------------------------------------------------------------------

bool FVfxModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetVfxService() != nullptr)
	{
		MAHO_LOG_ERROR("VFX", "an IVfxService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IVfxService>(this))
	{
		MAHO_LOG_ERROR("VFX", "the IVfxService slot was rejected by the service registry");
		return false;
	}
	Startup();
	MAHO_LOG_INFO("VFX", "particle service installed (SoA pools, curl noise, SDF collision, ribbons)");
	return true;
}

void FVfxModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IVfxService>(this);
	Shutdown();
	MAHO_LOG_INFO("VFX", "particle service shut down (every system, instance and pool released)");
}

// ---------------------------------------------------------------------------------------------
// lifecycle
// ---------------------------------------------------------------------------------------------

bool FVfxModule::Startup()
{
	const std::unique_lock Lock(Mutex);
	if (bStarted)
	{
		return true;
	}
	Systems.clear();
	Instances.clear();
	FreeInstanceSlots.clear();
	SpriteScratch.clear();
	RibbonScratch.clear();
	MeshScratch.clear();
	RibbonSlotScratch.clear();
	RibbonArcScratch.clear();
	SortEntryScratch.clear();
	SpriteSortScratch.clear();
	MeshSortScratch.clear();
	Stats    = FVfxStats{};
	bStarted = true;
	return true;
}

void FVfxModule::Shutdown()
{
	const std::unique_lock Lock(Mutex);
	Systems.clear();
	Instances.clear();
	FreeInstanceSlots.clear();
	SpriteScratch.clear();
	RibbonScratch.clear();
	MeshScratch.clear();
	RibbonSlotScratch.clear();
	RibbonArcScratch.clear();
	SortEntryScratch.clear();
	SpriteSortScratch.clear();
	MeshSortScratch.clear();
	SortViewPosition  = FVec3{};
	SortViewDirection = FVec3{};
	Stats    = FVfxStats{};
	bStarted = false;
}

void FVfxModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	Systems.clear();
	Instances.clear();
	FreeInstanceSlots.clear();
	SpriteScratch.clear();
	RibbonScratch.clear();
	MeshScratch.clear();
	RibbonSlotScratch.clear();
	RibbonArcScratch.clear();
	SortEntryScratch.clear();
	SpriteSortScratch.clear();
	MeshSortScratch.clear();
	Stats = FVfxStats{};
}

// ---------------------------------------------------------------------------------------------
// systems
// ---------------------------------------------------------------------------------------------

bool FVfxModule::RegisterSystem(const FVfxSystemDesc& Desc)
{
	if (!Desc.IsValid())
	{
		return false;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return false;
	}

	auto Stored        = std::make_shared<FStoredSystem>();
	Stored->Emitters.assign(Desc.Emitters.begin(), Desc.Emitters.end());
	Stored->Desc              = Desc;
	Stored->Desc.SystemId     = Desc.SystemId;
	Stored->Desc.DurationSeconds = Desc.DurationSeconds;
	Stored->Desc.bLooping     = Desc.bLooping;
	Stored->RebuildView();

	Systems[Desc.SystemId] = std::move(Stored);
	return true;
}

bool FVfxModule::UnregisterSystem(std::uint32_t SystemId)
{
	const std::unique_lock Lock(Mutex);
	// Live instances keep their own copy of the emitter descriptors, so a system can be replaced while
	// its already-emitted effects finish naturally instead of popping out of existence.
	return Systems.erase(SystemId) > 0u;
}

bool FVfxModule::HasSystem(std::uint32_t SystemId) const
{
	const std::shared_lock Lock(Mutex);
	return Systems.find(SystemId) != Systems.end();
}

std::uint32_t FVfxModule::GetSystemCount() const
{
	const std::shared_lock Lock(Mutex);
	return static_cast<std::uint32_t>(Systems.size());
}

const FStoredSystem* FVfxModule::SystemAtUnlocked(std::uint32_t SystemId) const
{
	const auto Found = Systems.find(SystemId);
	return Found == Systems.end() ? nullptr : Found->second.get();
}

// ---------------------------------------------------------------------------------------------
// instances
// ---------------------------------------------------------------------------------------------

FInstanceRuntime* FVfxModule::InstanceAtUnlocked(FVfxInstanceHandle Instance)
{
	if (!Instance.IsValid() || Instance.Index > Instances.size())
	{
		return nullptr;
	}
	FInstanceRuntime& Runtime = Instances[Instance.Index - 1u];
	if (!Runtime.bUsed || Runtime.Generation != Instance.Generation)
	{
		return nullptr;
	}
	return &Runtime;
}

const FInstanceRuntime* FVfxModule::InstanceAtUnlocked(FVfxInstanceHandle Instance) const
{
	return const_cast<FVfxModule*>(this)->InstanceAtUnlocked(Instance);
}

bool FVfxModule::SpawnSystem(std::uint32_t SystemId, const FVec3& WorldPos, std::uint32_t Seed,
	FVfxInstanceHandle& OutHandle)
{
	OutHandle = FVfxInstanceHandle{};

	const std::unique_lock Lock(Mutex);
	const FStoredSystem*  Stored = SystemAtUnlocked(SystemId);
	if (Stored == nullptr || Instances.size() >= Maho::KVfxMaxLiveInstances)
	{
		++Stats.NumRejectedSpawns;
		return false;
	}

	std::uint32_t SlotIndex = 0u;
	if (!FreeInstanceSlots.empty())
	{
		SlotIndex = FreeInstanceSlots.back();
		FreeInstanceSlots.pop_back();
	}
	else
	{
		Instances.emplace_back();
		SlotIndex = static_cast<std::uint32_t>(Instances.size() - 1u);
	}

	FInstanceRuntime& Runtime = Instances[SlotIndex];
	Runtime.Emitters.resize(Stored->Emitters.size());
	for (std::size_t Index = 0; Index < Stored->Emitters.size(); ++Index)
	{
		Runtime.Emitters[Index].Desc = Stored->Emitters[Index];
		Runtime.Emitters[Index].Reset();
	}
	Runtime.SystemId        = SystemId;
	Runtime.Seed            = Seed;
	Runtime.RngState        = Seed;
	Runtime.Position        = WorldPos;
	Runtime.Age             = 0.0f;
	Runtime.DurationSeconds = Stored->Desc.DurationSeconds;
	Runtime.bLooping        = Stored->Desc.bLooping;
	Runtime.bUsed           = true;

	OutHandle = FVfxInstanceHandle{ SlotIndex + 1u, Runtime.Generation };
	return true;
}

void FVfxModule::ReleaseInstanceUnlocked(FInstanceRuntime& Instance, std::uint32_t SlotIndex)
{
	++Instance.Generation;
	Instance.bUsed = false;
	Instance.Emitters.clear();
	Instance.Emitters.shrink_to_fit();
	FreeInstanceSlots.push_back(SlotIndex);
}

bool FVfxModule::DespawnInstance(FVfxInstanceHandle Instance)
{
	const std::unique_lock Lock(Mutex);
	if (InstanceAtUnlocked(Instance) == nullptr)
	{
		return false;
	}
	ReleaseInstanceUnlocked(Instances[Instance.Index - 1u], Instance.Index - 1u);
	return true;
}

bool FVfxModule::SetInstancePosition(FVfxInstanceHandle Instance, const FVec3& WorldPos)
{
	const std::unique_lock Lock(Mutex);
	FInstanceRuntime*     Runtime = InstanceAtUnlocked(Instance);
	if (Runtime == nullptr)
	{
		return false;
	}
	Runtime->Position = WorldPos;
	return true;
}

bool FVfxModule::IsInstanceAlive(FVfxInstanceHandle Instance) const
{
	const std::shared_lock Lock(Mutex);
	return InstanceAtUnlocked(Instance) != nullptr;
}

// ---------------------------------------------------------------------------------------------
// simulation
// ---------------------------------------------------------------------------------------------

std::uint32_t FVfxModule::SpawnParticleUnlocked(FEmitterRuntime& Emitter, const FVec3& Origin,
	std::uint32_t& RngState, FVfxStats& StatsRef)
{
	if (Emitter.FreeSlots.empty())
	{
		return KInvalidParticleSlot;
	}

	const std::uint32_t Slot = Emitter.FreeSlots.back();
	Emitter.FreeSlots.pop_back();

	const FVfxEmitterDesc& Desc = Emitter.Desc;
	const FVec3 Direction       = SampleConeDirection(RngState, Desc.ConeHalfAngleRad);
	const float Speed           = Maho::VfxRandomRange(RngState, Desc.InitialSpeedMin,
		Desc.InitialSpeedMax);
	const float Lifetime        = Maho::VfxRandomRange(RngState, Desc.LifetimeMin, Desc.LifetimeMax);
	const std::uint32_t Seed    = Maho::VfxSplitMix32(RngState);

	Emitter.Positions[Slot]  = Origin;
	Emitter.Velocities[Slot] = Direction * Speed;
	Emitter.Ages[Slot]       = 0.0f;
	Emitter.Lifetimes[Slot]  = std::max(Lifetime, 1.0e-4f);
	Emitter.Sizes[Slot]      = Desc.SizeStart;
	Emitter.Colors[Slot]     = Desc.ColorStart;
	Emitter.Seeds[Slot]      = Seed;
	Emitter.Alive[Slot]      = 1u;
	++Emitter.LiveCount;
	++StatsRef.NumParticlesSpawned;
	return Slot;
}

void FVfxModule::IntegrateEmitterUnlocked(FEmitterRuntime& Emitter, float Dt,
	float NoiseClock, FVfxSdfSampleFn SdfFn, void* UserData, FVfxStats& StatsRef)
{
	const FVfxEmitterDesc& Desc = Emitter.Desc;
	const std::uint32_t    Count = Emitter.Capacity();

	// Explicit drag integration: `v /= (1 + Drag*dt)` is unconditionally stable, so a long frame can
	// never make a drag term overshoot into a negative velocity.
	const float Damp = 1.0f / (1.0f + Desc.Drag * Dt);

	for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
	{
		if (Emitter.Alive[Slot] == 0u)
		{
			continue;
		}

		Emitter.Ages[Slot] += Dt;
		const float Lifetime = Emitter.Lifetimes[Slot];
		if (!(Emitter.Ages[Slot] < Lifetime))
		{
			Emitter.Alive[Slot] = 0u;
			--Emitter.LiveCount;
			Emitter.FreeSlots.push_back(Slot);
			continue;
		}

		const float AgeFraction = std::clamp(Emitter.Ages[Slot] / Lifetime, 0.0f, 1.0f);

		FVec3 Velocity = Emitter.Velocities[Slot];
		Velocity += Desc.Gravity * Dt;

		if (Desc.CurlNoiseStrength != 0.0f)
		{
			const FVec3 Curl = CurlNoiseField(Emitter.Positions[Slot],
				NoisePhaseOf(Emitter.Seeds[Slot], NoiseClock));
			Velocity += Curl * (Desc.CurlNoiseStrength * Dt);
		}

		Velocity *= Damp;

		FVec3 Position = Emitter.Positions[Slot] + Velocity * Dt;

		if (Desc.bCollideWithSdf && SdfFn != nullptr)
		{
			FVec3       Normal{ 0.0f, 1.0f, 0.0f };
			const float Distance = SdfFn(UserData, Position, Normal);
			const float Radius   = std::max(Emitter.Sizes[Slot] * 0.5f, Maho::KVfxMinCollisionRadius);
			if (std::isfinite(Distance) && Distance < Radius && Normal.LengthSq() > 1.0e-8f)
			{
				const FVec3 UnitNormal = Normal.Normalized();
				Position += UnitNormal * (Radius - Distance);
				const float NormalVelocity = Velocity.Dot(UnitNormal);
				if (NormalVelocity < 0.0f)
				{
					// Reflect only the inward component: the tangential slide is what makes a spark
					// skid along a wall instead of sticking to it.
					Velocity -= UnitNormal * ((1.0f + std::clamp(Desc.Restitution, 0.0f, 1.0f))
						* NormalVelocity);
				}
				++StatsRef.NumCollisions;
			}
		}

		Emitter.Positions[Slot]  = Position;
		Emitter.Velocities[Slot] = Velocity;
		Emitter.Sizes[Slot]      = Desc.SizeStart + (Desc.SizeEnd - Desc.SizeStart) * AgeFraction;
		Emitter.Colors[Slot]     = Desc.ColorStart
			+ (Desc.ColorEnd - Desc.ColorStart) * AgeFraction;
	}

}

void FVfxModule::Tick(float Dt, FVfxSdfSampleFn SdfFn, void* UserData)
{
	if (!(Dt > 0.0f) || !std::isfinite(Dt))
	{
		return;
	}

	const std::unique_lock Lock(Mutex);
	if (!bStarted)
	{
		return;
	}

	Stats.LastTickSeconds = Dt;
	++Stats.NumTicks;

	for (std::size_t Index = 0; Index < Instances.size(); ++Index)
	{
		FInstanceRuntime& Runtime = Instances[Index];
		if (!Runtime.bUsed)
		{
			continue;
		}

		Runtime.Age += Dt;

		bool bSpawning = true;
		if (Runtime.DurationSeconds > 0.0f && Runtime.Age >= Runtime.DurationSeconds)
		{
			if (Runtime.bLooping)
			{
				// Wrap the clock instead of clamping it, so a looped effect keeps sub-frame phase.
				Runtime.Age = std::fmod(Runtime.Age, Runtime.DurationSeconds);
				for (FEmitterRuntime& Emitter : Runtime.Emitters)
				{
					Emitter.bBurstDone = false;
				}
			}
			else
			{
				bSpawning = false;
			}
		}

		std::uint32_t LiveTotal = 0;
		for (FEmitterRuntime& Emitter : Runtime.Emitters)
		{
			if (bSpawning)
			{
				if (Emitter.Desc.BurstCount > 0u && !Emitter.bBurstDone)
				{
					const std::uint32_t Burst = std::min(Emitter.Desc.BurstCount,
						KVfxMaxSpawnsPerTick);
					for (std::uint32_t Spawn = 0; Spawn < Burst; ++Spawn)
					{
						(void)SpawnParticleUnlocked(Emitter, Runtime.Position, Runtime.RngState, Stats);
					}
					Emitter.bBurstDone = true;
				}

				if (Emitter.Desc.SpawnRatePerSec > 0.0f)
				{
					Emitter.SpawnAccumulator += Emitter.Desc.SpawnRatePerSec * Dt;
					std::uint32_t SpawnedThisTick = 0u;
					while (Emitter.SpawnAccumulator >= 1.0f
						&& SpawnedThisTick < KVfxMaxSpawnsPerTick)
					{
						if (SpawnParticleUnlocked(Emitter, Runtime.Position, Runtime.RngState, Stats)
							== KInvalidParticleSlot)
						{
							// Pool full: drop the whole accumulated budget rather than banking it, so
							// a saturated emitter cannot fire a burst the moment a slot frees up.
							Emitter.SpawnAccumulator = 0.0f;
							break;
						}
						Emitter.SpawnAccumulator -= 1.0f;
						++SpawnedThisTick;
					}
				}
			}

			IntegrateEmitterUnlocked(Emitter, Dt, Runtime.Age, SdfFn, UserData, Stats);
			LiveTotal += Emitter.LiveCount;
		}

		// A finished, non-looping system is retired only once its last particle has died, so an
		// explosion is never cut off mid-air by its own duration.
		if (!bSpawning && LiveTotal == 0u)
		{
			ReleaseInstanceUnlocked(Runtime, static_cast<std::uint32_t>(Index));
		}
	}

	// Refresh the cheap counters once per tick instead of on every query.
	Stats.NumLiveInstances = 0;
	Stats.NumLiveParticles = 0;
	for (const FInstanceRuntime& Runtime : Instances)
	{
		if (!Runtime.bUsed)
		{
			continue;
		}
		++Stats.NumLiveInstances;
		for (const FEmitterRuntime& Emitter : Runtime.Emitters)
		{
			Stats.NumLiveParticles += Emitter.LiveCount;
		}
	}
}

// ---------------------------------------------------------------------------------------------
// render export
// ---------------------------------------------------------------------------------------------

void FVfxModule::BuildRenderBatch(FVfxRenderBatch& OutBatch)
{
	const std::unique_lock Lock(Mutex);

	std::uint32_t NumSprites       = 0;
	std::uint32_t NumRibbonVerts   = 0;
	std::uint32_t NumMeshInstances = 0;
	std::uint32_t NumLiveParticles = 0;

	// Two passes over the same live set: the first sizes the scratch, the second fills it. Counting
	// first keeps the export allocation-free after warm-up and keeps the ordering stable.
	for (const FInstanceRuntime& Runtime : Instances)
	{
		if (!Runtime.bUsed)
		{
			continue;
		}
		for (const FEmitterRuntime& Emitter : Runtime.Emitters)
		{
			NumLiveParticles += Emitter.LiveCount;
			switch (Emitter.Desc.RenderType)
			{
			case EVfxRenderType::Ribbon:
				if (Emitter.LiveCount >= 2u)
				{
					const std::uint32_t Vertices = Emitter.LiveCount * 2u;
					NumRibbonVerts = std::min(NumRibbonVerts + Vertices, KVfxMaxRibbonVertices);
				}
				break;
			case EVfxRenderType::MeshParticle:
				NumMeshInstances = std::min(NumMeshInstances + Emitter.LiveCount,
					KVfxMaxMeshInstances);
				break;
			case EVfxRenderType::SpriteBillboard:
			case EVfxRenderType::Count:
			default:
				NumSprites += Emitter.LiveCount;
				break;
			}
		}
	}

	SpriteScratch.resize(NumSprites);
	RibbonScratch.resize(NumRibbonVerts);
	MeshScratch.resize(NumMeshInstances);

	std::uint32_t SpriteCursor = 0u;
	std::uint32_t RibbonCursor = 0u;
	std::uint32_t MeshCursor   = 0u;

	// A zero-length camera direction means "no sort view was installed", which is the pre-Wave-2B
	// behaviour: every emitter keeps its pool order no matter what its SortMode says.
	const bool bSortViewValid = SortViewDirection.LengthSq() > 1.0e-8f;

	for (const FInstanceRuntime& Runtime : Instances)
	{
		if (!Runtime.bUsed)
		{
			continue;
		}
		for (const FEmitterRuntime& Emitter : Runtime.Emitters)
		{
			const std::uint32_t Count = Emitter.Capacity();
			const bool bSortThisEmitter = bSortViewValid
				&& Emitter.Desc.SortMode != EVfxSortModeType::None
				&& Emitter.Desc.SortMode != EVfxSortModeType::Count;

			// ── ribbon: a quad strip, one vertex pair per live sample ──────────────────────────
			if (Emitter.Desc.RenderType == EVfxRenderType::Ribbon)
			{
				if (Emitter.LiveCount < 2u)
				{
					continue;
				}

				// The live samples in SPAWN order (the trail order), gathered once so the tangent can
				// read its real neighbours instead of scanning the pool twice per sample.
				RibbonSlotScratch.clear();
				for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
				{
					if (Emitter.Alive[Slot] != 0u)
					{
						RibbonSlotScratch.push_back(Slot);
					}
				}
				const std::uint32_t TrailCount = static_cast<std::uint32_t>(RibbonSlotScratch.size());
				if (TrailCount < 2u)
				{
					continue;
				}

				// TRUE ARC LENGTH (task W2B.3): the U of a sample is the cumulative Euclidean distance
				// from the head of the trail divided by the TOTAL length. That is what makes the texture
				// occupy a constant number of METRES of trail: two samples 2 m apart and two samples
				// 2 cm apart no longer receive the same U step, so a speed change cannot stretch the
				// texture. A zero-length trail (all samples coincident) degrades to the evenly spaced
				// form, which is the only answer that is still in [0, 1].
				RibbonArcScratch.resize(TrailCount);
				RibbonArcScratch[0] = 0.0f;
				for (std::uint32_t Index = 1; Index < TrailCount; ++Index)
				{
					const FVec3 Delta = Emitter.Positions[RibbonSlotScratch[Index]]
						- Emitter.Positions[RibbonSlotScratch[Index - 1u]];
					RibbonArcScratch[Index] = RibbonArcScratch[Index - 1u] + Delta.Length();
				}
				const float TotalLength = RibbonArcScratch[TrailCount - 1u];

				for (std::uint32_t Index = 0; Index < TrailCount; ++Index)
				{
					if (RibbonCursor + 2u > RibbonScratch.size())
					{
						break;
					}
					const std::uint32_t Slot = RibbonSlotScratch[Index];

					const FVec3 Previous = Emitter.Positions[
						RibbonSlotScratch[Index > 0u ? Index - 1u : Index]];
					const FVec3 Next = Emitter.Positions[
						RibbonSlotScratch[(Index + 1u < TrailCount) ? Index + 1u : Index]];

					FVec3 Tangent = (Next - Previous).Normalized();
					if (!(Tangent.LengthSq() > 0.0f))
					{
						Tangent = FVec3{ 0.0f, 1.0f, 0.0f };
					}
					FVec3 Reference = FVec3{ 0.0f, 1.0f, 0.0f };
					if (std::fabs(Tangent.Dot(Reference)) > 0.99f)
					{
						Reference = FVec3{ 1.0f, 0.0f, 0.0f };
					}
					const FVec3 Side = Tangent.Cross(Reference).Normalized();
					const float HalfWidth = std::max(Emitter.Sizes[Slot] * 0.5f, 0.0f);
					const float U = (TotalLength > 0.0f)
						? (RibbonArcScratch[Index] / TotalLength)
						: (static_cast<float>(Index) / static_cast<float>(TrailCount - 1u));

					RibbonScratch[RibbonCursor].Position = Emitter.Positions[Slot] - Side * HalfWidth;
					RibbonScratch[RibbonCursor].Color    = Emitter.Colors[Slot];
					RibbonScratch[RibbonCursor].U        = U;
					++RibbonCursor;
					RibbonScratch[RibbonCursor].Position = Emitter.Positions[Slot] + Side * HalfWidth;
					RibbonScratch[RibbonCursor].Color    = Emitter.Colors[Slot];
					RibbonScratch[RibbonCursor].U        = U;
					++RibbonCursor;
				}
				continue;
			}

			// ── mesh particles: one 64-byte instance per live particle ─────────────────────────
			if (Emitter.Desc.RenderType == EVfxRenderType::MeshParticle)
			{
				const std::uint32_t MeshBegin = MeshCursor;
				for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
				{
					if (Emitter.Alive[Slot] == 0u || MeshCursor >= MeshScratch.size())
					{
						continue;
					}

					// The rotation is a deterministic yaw built from the particle's OWN seed (never from
					// its slot), so a leaf tumbles the same way after a spawn-order change.
					const float SeedUnit = static_cast<float>(Emitter.Seeds[Slot] >> 8u)
						* (1.0f / 16777216.0f);
					const float Angle = (SeedUnit * Maho::KTwoPi)
						+ (Emitter.Ages[Slot] * KVfxNoiseTimeScale);
					const float HalfAngle = Angle * 0.5f;

					FVfxMeshInstance& Instance      = MeshScratch[MeshCursor];
					Instance.Position               = Emitter.Positions[Slot];
					Instance.Scale                  = Emitter.Desc.MeshScale * Emitter.Sizes[Slot];
					Instance.Rotation               = FVec4{ 0.0f, std::sin(HalfAngle), 0.0f,
						std::cos(HalfAngle) };
					Instance.Color                  = Emitter.Colors[Slot];
					Instance.MeshId                 = Emitter.Desc.MeshId;
					Instance.AgeFraction            = (Emitter.Lifetimes[Slot] > 0.0f)
						? std::clamp(Emitter.Ages[Slot] / Emitter.Lifetimes[Slot], 0.0f, 1.0f)
						: 0.0f;
					Instance.Reserved               = 0u;
					Instance.SoftParticleDepthFadeDistance =
						Emitter.Desc.SoftParticleDepthFadeDistance;
					++MeshCursor;
				}

				if (bSortThisEmitter)
				{
					SortRangeFarFirst(std::span<FVfxMeshInstance>(MeshScratch.data(), MeshCursor),
						MeshBegin, MeshCursor, SortViewPosition, SortViewDirection,
						Emitter.Desc.SortMode, SortEntryScratch, MeshSortScratch);
				}
				continue;
			}

			// ── sprites: one billboard per live particle ───────────────────────────────────────
			const std::uint32_t SpriteBegin = SpriteCursor;
			for (std::uint32_t Slot = 0; Slot < Count; ++Slot)
			{
				if (Emitter.Alive[Slot] == 0u || SpriteCursor >= SpriteScratch.size())
				{
					continue;
				}
				FVfxSpriteInstance& Sprite = SpriteScratch[SpriteCursor];
				Sprite.Position = Emitter.Positions[Slot];
				Sprite.Size     = Emitter.Sizes[Slot];
				Sprite.Color    = Emitter.Colors[Slot];
				++SpriteCursor;
			}

			if (bSortThisEmitter)
			{
				SortRangeFarFirst(std::span<FVfxSpriteInstance>(SpriteScratch.data(), SpriteCursor),
					SpriteBegin, SpriteCursor, SortViewPosition, SortViewDirection,
					Emitter.Desc.SortMode, SortEntryScratch, SpriteSortScratch);
			}
		}
	}

	OutBatch.Sprites              = std::span<FVfxSpriteInstance>(SpriteScratch.data(), SpriteCursor);
	OutBatch.NumSprites           = SpriteCursor;
	OutBatch.RibbonVertices       = std::span<FVfxRibbonVertex>(RibbonScratch.data(), RibbonCursor);
	OutBatch.NumRibbonVertices    = RibbonCursor;
	OutBatch.MeshInstances        = std::span<FVfxMeshInstance>(MeshScratch.data(), MeshCursor);
	OutBatch.NumMeshInstances     = MeshCursor;
	OutBatch.NumLiveParticles     = NumLiveParticles;
	OutBatch.NumInstances         = Stats.NumLiveInstances;
}

// ---------------------------------------------------------------------------------------------
// sorting view (Wave 2B / W2B.3)
// ---------------------------------------------------------------------------------------------

void FVfxModule::SetSortView(const FVec3& CameraPosition, const FVec3& CameraDirection)
{
	const std::unique_lock Lock(Mutex);
	SortViewPosition  = CameraPosition;
	// `Normalized()` answers a zero vector for a degenerate input, which is exactly the "no sort view"
	// sentinel `BuildRenderBatch` tests -- a caller therefore cannot install a half-valid view.
	SortViewDirection = CameraDirection.Normalized();
}

// ---------------------------------------------------------------------------------------------
// diagnostics
// ---------------------------------------------------------------------------------------------

std::uint32_t FVfxModule::GetLiveParticleCount() const
{
	const std::shared_lock Lock(Mutex);
	std::uint32_t          Count = 0;
	for (const FInstanceRuntime& Runtime : Instances)
	{
		if (!Runtime.bUsed)
		{
			continue;
		}
		for (const FEmitterRuntime& Emitter : Runtime.Emitters)
		{
			Count += Emitter.LiveCount;
		}
	}
	return Count;
}

std::uint32_t FVfxModule::GetLiveInstanceCount() const
{
	const std::shared_lock Lock(Mutex);
	std::uint32_t          Count = 0;
	for (const FInstanceRuntime& Runtime : Instances)
	{
		if (Runtime.bUsed)
		{
			++Count;
		}
	}
	return Count;
}

FVfxStats FVfxModule::GetStats() const
{
	const std::shared_lock Lock(Mutex);
	return Stats;
}

// No cross-plugin dependency: the simulator is a pool of floats and one callback, so it installs first
// in any batch and works in a process that never installed Log.
static constexpr const char* KVfxDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FVfxModule, "VFX", KVfxDependencies)
