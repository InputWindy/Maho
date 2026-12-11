/// @file
/// @brief `FShaderBindingRegistry` -- Wave 1 / W1-1 (shared base B2): the ONE engine-wide declaration of the
///        GLSL binding contract of every cross-module shared GPU struct.
///
/// WHY a registry and not per-plugin hard-coded slot numbers:
///   - `IRHI` already fixes the Set 0 table to 20 bindings in four disjoint groups (UBO 0..3,
///     CombinedImageSampler 4..11, StorageBuffer 12..19, StorageImage 20..23) plus ONE Set 1 Bindless
///     table. Six subsystems (`SpatialAccel`, `VoxelSDF`, `SurfaceCache`, `VirtualTexture`, `GPUDriven`,
///     `Material`) all want a piece of that table, and before Wave 1 each one just picked a slot. Two of
///     them picking the same `(Set, Binding)` produces a pipeline that VALIDATES, runs, and silently reads
///     the wrong buffer -- the worst possible failure mode. This registry makes that a REFUSED registration
///     with a named error instead.
///   - It also carries the ABI of every shared struct (`AbiVersion` + `StructByteSize`), because a
///     producer/consumer pair compiled against different revisions of, say, `FUnifiedInstanceMetaGpu`
///     would otherwise read plausible garbage. A mismatch is REJECTED, never tolerated.
///
/// WHAT the 24-slot ceiling means for a modern 3A pipeline (and how `FSceneGlobalBindingsUbo` solves it):
///   24 descriptors cannot address an instance table, three material parameter blocks, a feedback hash
///   table, a CSM atlas, a surface-cache radiance atlas, a sky cube and a VT atlas at once. So the ONE
///   Set 0 UBO slot 0 (`FSceneGlobalBindingsUbo`) carries the HighEnd **Buffer Device Address** of the big
///   buffers plus the **Bindless slot indices** of the big textures. A `layout(buffer_reference)` or
///   `buffer_reference` pointer reaches an arbitrary number of buffers from a single push-constant-sized
///   struct, which is exactly how UE 5.6 addresses its GPUScene without consuming a descriptor per table.
///   The result: Set 0 never overflows, no matter how many subsystems register.
///
/// @note PURE MECHANISM: this header names `RHI/IRHI.h` (value handles + the frozen Set 0 constants) and
///       nothing else. No Vulkan header, no platform header, no third-party header, no `RHI.dll` import.
/// @note Naming discipline (task plan §0.9): every classification enum / field is `...Type`, never `Kind`.
/// @note The optional `Diag` dependency is probed with `__has_include`, so this header compiles in a
///       process that has neither `Diag.dll` nor its include path (the wrapper is then a literal no-op),
///       while a host that DOES include `Diag/IDiag.h` gets real `FMahoDiag` counters. That is what keeps
///       `PRIVATE_DEPS Diag.Interfaces` honest for the plugin DLL and zero-silent-failure honest for a
///       CPU-only unit test.
#pragma once

#include <RHI/IRHI.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#if defined(__has_include)
#	if __has_include(<Diag/IDiag.h>)
#		include <Diag/IDiag.h>
#		define MAHO_STREAMINGCORE_HAS_DIAG 1
#	endif
#endif

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0) ABI identity
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ABI revision of every cross-DLL / GPU structure this plugin owns (`1`).
///
/// Bumped whenever a shared GPU layout changes in a way that is NOT backward compatible. A registration
/// whose `AbiVersion` differs from the one a consumer validates against is REFUSED at pipeline-creation
/// time, which is the only place the mismatch can still be caught cheaply.
inline constexpr std::uint32_t KStreamingCoreAbiVersion = 1u;

/// @brief `KStreamingCoreAbiVersion` split for logging: major stays `1` until a breaking layout change.
inline constexpr std::uint32_t KStreamingCoreAbiVersionMajor = 1u;
inline constexpr std::uint32_t KStreamingCoreAbiVersionMinor = 0u;

/// @brief Everything after the last frozen Set 0 binding (`24`): the table is closed, not open-ended.
inline constexpr std::uint32_t KSet0UniformBindingBase       = 0u;
inline constexpr std::uint32_t KSet0SampledTextureBindingBase = KMaxUniformBindings;                 // 4
inline constexpr std::uint32_t KSet0StorageBufferBindingBase  = KStorageBufferBindingBase;           // 12
inline constexpr std::uint32_t KSet0StorageImageBindingBase   = KStorageImageBindingBase;            // 20

/// @brief The Set 1 Bindless sampled-texture table lives at exactly ONE binding (`0`).
inline constexpr std::uint32_t KSet1BindlessTableBinding = 0u;

/// @brief The Set 0 slot the unified 3A pipeline always binds `FSceneGlobalBindingsUbo` into (`0`).
inline constexpr std::uint32_t KSceneGlobalBindingsUboSlot = 0u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Classification enums (always `...Type`, never `Kind`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which subsystem a binding belongs to (the "pass scope" every registration is filed under).
///
/// The values are FROZEN in the order the subsystems appear in the task plan's architecture diagram, so a
/// serialized or CSV-exported registry keeps a stable column order.
enum class EShaderPassScopeType : std::uint8_t
{
	Global         = 0, ///< the shared Set 0 / Set 1 contract itself (owned by this registry)
	SpatialAccel   = 1, ///< TLAS / BLAS, ray-query payloads
	VoxelSDF       = 2, ///< sparse brick volume, clipmap cascades
	SurfaceCache   = 3, ///< mesh cards, probe atlases, relight
	VirtualTexture = 4, ///< page tables, feedback, physical atlas
	GPUDriven      = 5, ///< cull / classify / indirect args, NanoMesh pages
	Material       = 6, ///< parameter blocks, texture tables
	StreamingCore  = 7, ///< this plugin's own B3 / B4 / B5 GPU kernels
	Count          = 8, ///< array extent, never a scope
};

/// @brief How many pass scopes are addressable (`8`).
inline constexpr std::size_t KShaderPassScopeTypeCount =
	static_cast<std::size_t>(EShaderPassScopeType::Count);

/// @brief Stable textual name of a pass scope (diagnostics, CSV, error text).
[[nodiscard]] constexpr const char* ToString(EShaderPassScopeType Scope) noexcept
{
	switch (Scope)
	{
	case EShaderPassScopeType::Global:         return "Global";
	case EShaderPassScopeType::SpatialAccel:   return "SpatialAccel";
	case EShaderPassScopeType::VoxelSDF:       return "VoxelSDF";
	case EShaderPassScopeType::SurfaceCache:   return "SurfaceCache";
	case EShaderPassScopeType::VirtualTexture: return "VirtualTexture";
	case EShaderPassScopeType::GPUDriven:      return "GPUDriven";
	case EShaderPassScopeType::Material:       return "Material";
	case EShaderPassScopeType::StreamingCore:  return "StreamingCore";
	case EShaderPassScopeType::Count:          break;
	}
	return "Unknown";
}

/// @brief The Vulkan descriptor category a binding declares.
///
/// Mirrors the four Set 0 groups `IRHI` already fixes (`KMaxUniformBindings` / `KMaxSampledTextureBindings`
/// / `KMaxStorageBufferBindings` / `KMaxStorageImageBindings`) plus the bindless sampled-image table.
enum class ERHIBindingDescriptorType : std::uint8_t
{
	UniformBuffer        = 0, ///< `layout(std140) uniform` block (Set 0 bindings 0..3)
	CombinedImageSampler = 1, ///< `uniform sampler2D` / a bindless sampled image (Set 0 4..11, Set 1 0)
	StorageBuffer        = 2, ///< `layout(std430) buffer` (Set 0 bindings 12..19)
	StorageImage         = 3, ///< `uniform image2D` (Set 0 bindings 20..23)
	Count                = 4,
};

/// @brief Stable textual name of a descriptor category.
[[nodiscard]] constexpr const char* ToString(ERHIBindingDescriptorType Type) noexcept
{
	switch (Type)
	{
	case ERHIBindingDescriptorType::UniformBuffer:        return "UniformBuffer";
	case ERHIBindingDescriptorType::CombinedImageSampler: return "CombinedImageSampler";
	case ERHIBindingDescriptorType::StorageBuffer:        return "StorageBuffer";
	case ERHIBindingDescriptorType::StorageImage:         return "StorageImage";
	case ERHIBindingDescriptorType::Count:                break;
	}
	return "Unknown";
}

/// @brief The descriptor category the FROZEN Set 0 table mandates for `Binding`, or `Count` when the
///        binding is outside the 24-slot table.
///
/// This is a pure arithmetic function of the same constants `IRHI` publishes; it exists so a registration
/// can be checked against the table the backend really builds instead of trusting the caller.
[[nodiscard]] constexpr ERHIBindingDescriptorType GetSet0DescriptorType(std::uint32_t Binding) noexcept
{
	if (Binding < KSet0SampledTextureBindingBase)
	{
		return ERHIBindingDescriptorType::UniformBuffer;
	}
	if (Binding < KSet0StorageBufferBindingBase)
	{
		return ERHIBindingDescriptorType::CombinedImageSampler;
	}
	if (Binding < KSet0StorageImageBindingBase)
	{
		return ERHIBindingDescriptorType::StorageBuffer;
	}
	if (Binding < KSet0BindingCount)
	{
		return ERHIBindingDescriptorType::StorageImage;
	}
	return ERHIBindingDescriptorType::Count;
}

/// @brief `true` when `Binding` is inside the frozen 24-slot Set 0 table.
[[nodiscard]] constexpr bool IsSet0BindingInRange(std::uint32_t Binding) noexcept
{
	return Binding < KSet0BindingCount;
}

/// @brief `true` when `Binding` is a legal Set 1 binding (the ONE bindless table at binding 0).
[[nodiscard]] constexpr bool IsSet1BindingInRange(std::uint32_t Binding) noexcept
{
	return Binding == KSet1BindlessTableBinding;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Registration records
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One binding a pass WANTS (the input of `RegisterBinding`).
///
/// `OwnerName` is copied into the registry, so a caller may pass a temporary: the registry never stores a
/// `const char*` that could dangle (the same discipline the instance table follows for its dirty set).
struct FShaderBindingDesc
{
	EShaderPassScopeType      PassScope    = EShaderPassScopeType::Count;
	std::uint32_t             Set          = 0;
	std::uint32_t             Binding      = 0;
	ERHIBindingDescriptorType DescriptorType = ERHIBindingDescriptorType::Count;
	std::string_view          OwnerName;
	/// @brief ABI of the struct the binding points at (`0` for a bare image / sampler).
	std::uint32_t             AbiVersion   = 0;
	/// @brief `sizeof` of the struct the binding points at (`0` for a bare image / sampler).
	std::uint32_t             StructByteSize = 0;
};

/// @brief A stored, validated binding (the registry's row type).
struct FShaderBindingRecord
{
	EShaderPassScopeType      PassScope      = EShaderPassScopeType::Global;
	std::uint32_t             Set            = 0;
	std::uint32_t             Binding        = 0;
	ERHIBindingDescriptorType DescriptorType = ERHIBindingDescriptorType::UniformBuffer;
	std::string               OwnerName;
	std::uint32_t             AbiVersion     = 0;
	std::uint32_t             StructByteSize = 0;

	/// @brief Same `(PassScope, Set, Binding)` -- the uniqueness key.
	[[nodiscard]] bool SameSlot(const FShaderBindingRecord& Rhs) const noexcept
	{
		return PassScope == Rhs.PassScope && Set == Rhs.Set && Binding == Rhs.Binding;
	}
};

/// @brief One binding a pass NEEDS when its PSO is created (the input of `ValidatePassBindings`).
struct FShaderBindingExpectation
{
	std::uint32_t             Set            = 0;
	std::uint32_t             Binding        = 0;
	ERHIBindingDescriptorType DescriptorType = ERHIBindingDescriptorType::Count;
	std::uint32_t             AbiVersion     = 0;
	std::uint32_t             StructByteSize = 0;
	std::string_view          OwnerName;
};

/// @brief A shared GPU struct's layout identity (`AbiVersion` + `sizeof`), keyed by its name.
struct FShaderAbiMetaRecord
{
	std::string   StructName;
	std::uint32_t AbiVersion     = 0;
	std::uint32_t StructByteSize = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The registry
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ONE engine-wide `(PassScope, Set, Binding, DescriptorType, Owner, AbiVersion, sizeof)` table.
///
/// Contract:
///   - a second registration of the same `(PassScope, Set, Binding)` is REFUSED (naming both owners),
///     counted through `FMahoDiag` (`Overflow`) and warned once per `(scope, slot)` pair;
///   - a binding outside the frozen Set 0 table, or one whose declared descriptor category disagrees with
///     the table's group, is REFUSED;
///   - a Set 1 registration is only legal at binding 0 as `CombinedImageSampler`;
///   - `AbiVersion` / `StructByteSize` are stored with the row and re-checked by `ValidatePassBindings`,
///     so a stale producer cannot quietly bind to a newer consumer.
///
/// Threading: NOT internally synchronized. Registration happens once, on the module-installation thread,
/// before any pass is recorded; validation may then be called from any thread (it only reads). That keeps
/// the hot path lock-free -- a registry mutex would be taken on every PSO creation.
class FShaderBindingRegistry
{
public:
	FShaderBindingRegistry()                                    = default;
	FShaderBindingRegistry(const FShaderBindingRegistry&)        = delete;
	FShaderBindingRegistry& operator=(const FShaderBindingRegistry&) = delete;

	/// @brief Empties every row and clears the counters (hot-reload / unit-test reset).
	void Reset()
	{
		Bindings.clear();
		AbiMetas.clear();
		ConflictCount     = 0;
		AbiMismatchCount  = 0;
		RejectedCount     = 0;
		AcceptedCount     = 0;
	}

	// ── Registration ──────────────────────────────────────────────────────────────────────

	/// @brief Registers one binding; `false` (with a precise reason in `OutError`) when it is refused.
	/// @param OutError Optional human-readable reason, always fully overwritten on refusal.
	[[nodiscard]] bool RegisterBinding(const FShaderBindingDesc& Desc, std::string* OutError = nullptr)
	{
		if (!IsValidScope(Desc.PassScope))
		{
			return Reject("RegisterBinding: an invalid PassScope", Desc.OwnerName, OutError);
		}
		if (Desc.DescriptorType == ERHIBindingDescriptorType::Count)
		{
			return Reject("RegisterBinding: an unspecified DescriptorType", Desc.OwnerName, OutError);
		}
		if (Desc.Set == 0u)
		{
			if (!IsSet0BindingInRange(Desc.Binding))
			{
				return RejectSlot("RegisterBinding: Set 0 binding " + std::to_string(Desc.Binding)
						+ " is outside the frozen " + std::to_string(KSet0BindingCount) + "-slot table",
					Desc.PassScope, Desc.OwnerName, OutError);
			}
			const ERHIBindingDescriptorType Required = GetSet0DescriptorType(Desc.Binding);
			if (Required != Desc.DescriptorType)
			{
				return RejectSlot(std::string("RegisterBinding: Set 0 binding ")
						+ std::to_string(Desc.Binding) + " is the "
						+ ToString(Required) + " group, not " + ToString(Desc.DescriptorType),
					Desc.PassScope, Desc.OwnerName, OutError);
			}
		}
		else if (Desc.Set == 1u)
		{
			if (!IsSet1BindingInRange(Desc.Binding))
			{
				return RejectSlot("RegisterBinding: Set 1 has exactly ONE binding (the bindless table)",
					Desc.PassScope, Desc.OwnerName, OutError);
			}
			if (Desc.DescriptorType != ERHIBindingDescriptorType::CombinedImageSampler)
			{
				return RejectSlot("RegisterBinding: the Set 1 bindless table is a sampled-image array",
					Desc.PassScope, Desc.OwnerName, OutError);
			}
		}
		else
		{
			return RejectSlot("RegisterBinding: only Set 0 and Set 1 exist", Desc.PassScope,
				Desc.OwnerName, OutError);
		}

		FShaderBindingRecord Row;
		Row.PassScope      = Desc.PassScope;
		Row.Set            = Desc.Set;
		Row.Binding        = Desc.Binding;
		Row.DescriptorType = Desc.DescriptorType;
		Row.OwnerName.assign(Desc.OwnerName.data(), Desc.OwnerName.size());
		Row.AbiVersion     = Desc.AbiVersion;
		Row.StructByteSize = Desc.StructByteSize;

		for (const FShaderBindingRecord& Existing : Bindings)
		{
			if (!Existing.SameSlot(Row))
			{
				continue;
			}
			// A duplicate is a HARD failure: two owners cannot share one descriptor, and picking a winner
			// silently is precisely the bug class this registry exists to eliminate.
			++ConflictCount;
			CountDiag(EBindingDiagEventType::Conflict);
			WarnThrottled(EventIdForSlot(Row.PassScope, Row.Set, Row.Binding),
				"binding conflict: " + DescribeSlot(Row) + " already owned by '" + Existing.OwnerName
					+ "', refused '" + Row.OwnerName + "'");
			if (OutError != nullptr)
			{
				*OutError = "binding conflict: " + DescribeSlot(Row) + " is already owned by '"
					+ Existing.OwnerName + "'; '" + Row.OwnerName + "' was refused";
			}
			return false;
		}

		Bindings.push_back(std::move(Row));
		++AcceptedCount;
		if (OutError != nullptr)
		{
			OutError->clear();
		}
		return true;
	}

	/// @brief Registers a shared GPU struct's layout identity (`AbiVersion` + `sizeof`).
	///
	/// Re-registering the SAME name with a DIFFERENT `(AbiVersion, StructByteSize)` is refused: that is a
	/// build where two translation units disagree about one struct, which cannot be repaired at run time.
	[[nodiscard]] bool RegisterAbiMeta(std::string_view StructName, std::uint32_t AbiVersion,
		std::uint32_t StructByteSize, std::string* OutError = nullptr)
	{
		if (StructName.empty() || StructByteSize == 0u)
		{
			return Reject("RegisterAbiMeta: an empty name or a zero StructByteSize", StructName, OutError);
		}
		for (const FShaderAbiMetaRecord& Existing : AbiMetas)
		{
			if (std::string_view(Existing.StructName) != StructName)
			{
				continue;
			}
			if (Existing.AbiVersion == AbiVersion && Existing.StructByteSize == StructByteSize)
			{
				if (OutError != nullptr)
				{
					OutError->clear();
				}
				return true; // idempotent: the same layout restated
			}
			++AbiMismatchCount;
			CountDiag(EBindingDiagEventType::AbiMismatch);
			const std::string Message = std::string("ABI mismatch for '") + std::string(StructName)
				+ "': registered v" + std::to_string(Existing.AbiVersion) + " / "
				+ std::to_string(Existing.StructByteSize) + " B, refused v"
				+ std::to_string(AbiVersion) + " / " + std::to_string(StructByteSize) + " B";
			WarnThrottled(EventIdForAbi(StructName), Message);
			if (OutError != nullptr)
			{
				*OutError = Message;
			}
			return false;
		}
		FShaderAbiMetaRecord Row;
		Row.StructName     = std::string(StructName);
		Row.AbiVersion     = AbiVersion;
		Row.StructByteSize = StructByteSize;
		AbiMetas.push_back(std::move(Row));
		if (OutError != nullptr)
		{
			OutError->clear();
		}
		return true;
	}

	/// @brief Convenience: registers `T` at `Name` with `sizeof(T)` under `AbiVersion`.
	/// @note `static_assert` is the compile-time half of the same contract: a shared struct MUST be
	///       trivially copyable to cross a DLL / GPU boundary at all.
	template <typename T>
	[[nodiscard]] bool RegisterStructAbi(std::string_view Name,
		std::uint32_t AbiVersion = KStreamingCoreAbiVersion, std::string* OutError = nullptr)
	{
		static_assert(std::is_trivially_copyable_v<T>,
			"a shared GPU struct must be trivially copyable to cross the DLL / device boundary");
		return RegisterAbiMeta(Name, AbiVersion, static_cast<std::uint32_t>(sizeof(T)), OutError);
	}

	// ── Validation (the PSO-creation gate) ────────────────────────────────────────────────

	/// @brief Checks every expectation of one pass against the registry.
	///
	/// A pass is rejected when ANY of these holds (the first failure is reported, and every successful
	/// expectation is still checked up to that point):
	///   - the `(Set, Binding)` was never registered for this scope;
	///   - the registered `DescriptorType` differs from the expected one;
	///   - the registered `AbiVersion` / `StructByteSize` differs from the expected ones (a producer built
	///     against another revision of the struct);
	///   - the expectation itself points outside the frozen Set 0 table / the single Set 1 binding.
	[[nodiscard]] bool ValidatePassBindings(EShaderPassScopeType PassScope,
		std::span<const FShaderBindingExpectation> Expectations, std::string& OutError) const
	{
		OutError.clear();
		if (!IsValidScope(PassScope))
		{
			OutError = "ValidatePassBindings: an invalid PassScope";
			return false;
		}
		for (const FShaderBindingExpectation& Expectation : Expectations)
		{
			if (Expectation.Set == 0u && !IsSet0BindingInRange(Expectation.Binding))
			{
				OutError = "ValidatePassBindings(" + std::string(ToString(PassScope)) + "): expected Set 0 binding "
					+ std::to_string(Expectation.Binding) + " is outside the frozen " + std::to_string(KSet0BindingCount) + "-slot table";
				return false;
			}
			if (Expectation.Set == 1u && !IsSet1BindingInRange(Expectation.Binding))
			{
				OutError = "ValidatePassBindings(" + std::string(ToString(PassScope))
					+ "): Set 1 has exactly one binding";
				return false;
			}

			const FShaderBindingRecord* Row = FindBinding(PassScope, Expectation.Set, Expectation.Binding);
			if (Row == nullptr)
			{
				OutError = "ValidatePassBindings(" + std::string(ToString(PassScope)) + "): (set "
					+ std::to_string(Expectation.Set) + ", binding "
					+ std::to_string(Expectation.Binding) + ") was never registered for this scope";
				return false;
			}
			if (Row->DescriptorType != Expectation.DescriptorType)
			{
				OutError = "ValidatePassBindings(" + DescribeSlot(*Row) + "): registered as "
					+ ToString(Row->DescriptorType) + ", expected " + ToString(Expectation.DescriptorType);
				return false;
			}
			if (Row->AbiVersion != Expectation.AbiVersion
				|| Row->StructByteSize != Expectation.StructByteSize)
			{
				OutError = "ValidatePassBindings(" + DescribeSlot(*Row) + "): ABI v"
					+ std::to_string(Row->AbiVersion) + " / " + std::to_string(Row->StructByteSize)
					+ " B does not match the expected v" + std::to_string(Expectation.AbiVersion) + " / "
					+ std::to_string(Expectation.StructByteSize) + " B (owner '" + Row->OwnerName + "')";
				return false;
			}
		}
		return true;
	}

	/// @brief Looks up an ABI row by struct name (`nullptr` when it was never registered).
	[[nodiscard]] const FShaderAbiMetaRecord* FindAbiMeta(std::string_view StructName) const noexcept
	{
		for (const FShaderAbiMetaRecord& Row : AbiMetas)
		{
			if (Row.StructName == StructName)
			{
				return &Row;
			}
		}
		return nullptr;
	}

	/// @brief Validates one consumer's idea of a shared struct's layout against the registered one.
	[[nodiscard]] bool ValidateAbi(std::string_view StructName, std::uint32_t AbiVersion,
		std::uint32_t StructByteSize, std::string& OutError) const
	{
		OutError.clear();
		const FShaderAbiMetaRecord* Row = FindAbiMeta(StructName);
		if (Row == nullptr)
		{
			OutError = "ValidateAbi: '" + std::string(StructName) + "' was never registered";
			return false;
		}
		if (Row->AbiVersion != AbiVersion || Row->StructByteSize != StructByteSize)
		{
			OutError = "ValidateAbi: '" + std::string(StructName) + "' is registered as v"
				+ std::to_string(Row->AbiVersion) + " / " + std::to_string(Row->StructByteSize)
				+ " B, the consumer expects v" + std::to_string(AbiVersion) + " / "
				+ std::to_string(StructByteSize) + " B";
			return false;
		}
		return true;
	}

	// ── Observation ───────────────────────────────────────────────────────────────────────

	[[nodiscard]] const FShaderBindingRecord* FindBinding(EShaderPassScopeType PassScope, std::uint32_t Set,
		std::uint32_t Binding) const noexcept
	{
		for (const FShaderBindingRecord& Row : Bindings)
		{
			if (Row.PassScope == PassScope && Row.Set == Set && Row.Binding == Binding)
			{
				return &Row;
			}
		}
		return nullptr;
	}

	[[nodiscard]] const std::vector<FShaderBindingRecord>& GetBindings() const noexcept { return Bindings; }
	[[nodiscard]] const std::vector<FShaderAbiMetaRecord>& GetAbiMetas() const noexcept { return AbiMetas; }

	[[nodiscard]] std::size_t GetBindingCount() const noexcept { return Bindings.size(); }
	[[nodiscard]] std::size_t GetAbiMetaCount() const noexcept { return AbiMetas.size(); }
	[[nodiscard]] std::size_t GetAcceptedCount() const noexcept { return AcceptedCount; }
	[[nodiscard]] std::size_t GetConflictCount() const noexcept { return ConflictCount; }
	[[nodiscard]] std::size_t GetAbiMismatchCount() const noexcept { return AbiMismatchCount; }
	[[nodiscard]] std::size_t GetRejectedCount() const noexcept { return RejectedCount; }

	/// @brief How many bindings `PassScope` owns (a per-subsystem footprint report).
	[[nodiscard]] std::size_t CountBindings(EShaderPassScopeType PassScope) const noexcept
	{
		std::size_t Count = 0;
		for (const FShaderBindingRecord& Row : Bindings)
		{
			Count += (Row.PassScope == PassScope) ? 1u : 0u;
		}
		return Count;
	}

	/// @brief `"PassScope(set/binding)"`, the canonical spelling used in every error above.
	[[nodiscard]] static std::string DescribeSlot(const FShaderBindingRecord& Row)
	{
		return std::string(ToString(Row.PassScope)) + "(set " + std::to_string(Row.Set) + ", binding "
			+ std::to_string(Row.Binding) + ")";
	}

	[[nodiscard]] static bool IsValidScope(EShaderPassScopeType Scope) noexcept
	{
		return static_cast<std::size_t>(Scope) < KShaderPassScopeTypeCount;
	}

private:
	// ── Diagnostics plumbing ──────────────────────────────────────────────────────────────

	/// @brief The two `FMahoDiag` counters a registry refusal maps onto.
	///
	/// The frozen `EDiagCounterType` set has no dedicated "binding conflict" counter, and Wave 0's contract
	/// forbids inventing one: a duplicate slot is a fixed-capacity table that could not give the slot away
	/// (`Overflow`), and a stale ABI is exactly a producer/consumer generation mismatch (`StaleFeedback`).
	/// Both are mapped HERE, in one place, so the mapping is auditable.
	enum class EBindingDiagEventType : std::uint8_t
	{
		Conflict    = 0, ///< duplicate `(scope, set, binding)` / out-of-table slot / bad descriptor type
		AbiMismatch = 1, ///< a shared struct restated with a different `(AbiVersion, sizeof)`
	};

	static void CountDiag([[maybe_unused]] EBindingDiagEventType Event) noexcept
	{
#if defined(MAHO_STREAMINGCORE_HAS_DIAG)
		MahoDiagAdd("StreamingCore", (Event == EBindingDiagEventType::Conflict)
				? EDiagCounterType::Overflow
				: EDiagCounterType::StaleFeedback);
#endif
	}

	static void WarnThrottled([[maybe_unused]] std::uint32_t EventId,
		[[maybe_unused]] const std::string& Message)
	{
#if defined(MAHO_STREAMINGCORE_HAS_DIAG)
		MahoDiagWarnThrottled("StreamingCore", EventId, 0u, Message);
#endif
	}

	/// @brief A stable 15-bit event id derived from the slot, so two different conflicts do not share a
	///        throttle key (and one conflict does not spam one warning per frame).
	[[nodiscard]] static std::uint32_t EventIdForSlot(EShaderPassScopeType PassScope, std::uint32_t Set,
		std::uint32_t Binding) noexcept
	{
		const std::uint32_t ScopeBits = (static_cast<std::uint32_t>(PassScope) & 0x7u) << 5;
		const std::uint32_t SetBits   = (Set & 0x1u) << 4;
		const std::uint32_t BindBits  = Binding & 0xFu;
		return 0x0100u | ScopeBits | SetBits | BindBits;
	}

	/// @brief A stable event id derived from a struct name (FNV-1a, folded into 11 bits).
	[[nodiscard]] static std::uint32_t EventIdForAbi(std::string_view Name) noexcept
	{
		std::uint32_t Hash = 2166136261u;
		for (const char Character : Name)
		{
			Hash ^= static_cast<std::uint32_t>(static_cast<unsigned char>(Character));
			Hash *= 16777619u;
		}
		return 0x0200u | (Hash & 0x7FFu);
	}

	// ── Rejection helpers ────────────────────────────────────────────────────────────────

	[[nodiscard]] bool Reject(const std::string& Message, std::string_view OwnerName,
		std::string* OutError)
	{
		++RejectedCount;
		CountDiag(EBindingDiagEventType::Conflict);
		if (OutError != nullptr)
		{
			*OutError = Message + " (owner '" + std::string(OwnerName) + "')";
		}
		return false;
	}

	[[nodiscard]] bool RejectSlot(const std::string& Message, EShaderPassScopeType PassScope,
		std::string_view OwnerName, std::string* OutError)
	{
		++RejectedCount;
		CountDiag(EBindingDiagEventType::Conflict);
		const std::string Full = Message + " [" + std::string(ToString(PassScope)) + ", owner '"
			+ std::string(OwnerName) + "']";
		WarnThrottled(EventIdForSlot(PassScope, 0u, 0u), Full);
		if (OutError != nullptr)
		{
			*OutError = Full;
		}
		return false;
	}

	std::vector<FShaderBindingRecord>  Bindings;
	std::vector<FShaderAbiMetaRecord>  AbiMetas;
	std::size_t                        AcceptedCount    = 0;
	std::size_t                        ConflictCount    = 0;
	std::size_t                        AbiMismatchCount = 0;
	std::size_t                        RejectedCount    = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The unified 3A-pipeline Set 0 contract (W1-1: "Set 0 24 slots never overflow")
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ONE uniform block a 3A pipeline binds at Set 0 binding 0, however many subsystems exist.
///
/// Two mechanisms replace "one descriptor per table", which is what keeps the frozen 24-slot Set 0 from
/// overflowing no matter how many subsystems register:
///   - **BDA pointers** (`*Bda`, HighEnd only): a `layout(buffer_reference, std430)` pointer addresses an
///     arbitrary number of buffers from ONE 8-byte field. The RHI exposes the address through
///     `IRHI::GetBufferDeviceAddress`, and a buffer created while BDA is available already carries
///     `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`, so no extra call-site flag is needed. `0` means
///     "this device has no BDA" and the consumer must fall back to its own SSBO slot.
///   - **Bindless slot indices** (`*BindlessSlot`, HighEnd only): the index returned by
///     `IRHI::RegisterBindlessTexture`, or `KInvalidBindlessIndex` when Bindless is off (Desktop).
///
/// Layout is `std140`-compatible (`vec4`/`uvec4` aligned rows), and every field is a scalar or a 64-bit
/// address, so `sizeof` is 80 bytes with `alignas(16)` and no implicit padding surprise. The struct is
/// trivially copyable: it is uploaded as bytes.
struct alignas(16) FSceneGlobalBindingsUbo
{
	/// @brief BDA of the resident `FUnifiedInstanceBoundsGpu[]` SSBO (B5), `0` when unavailable.
	std::uint64_t InstanceBoundsBda = 0;
	/// @brief BDA of the resident `FUnifiedInstanceMetaGpu[]` SSBO (B5).
	std::uint64_t InstanceMetaBda = 0;
	/// @brief BDA of the resident `FUnifiedInstanceCustomDataGpu[]` SSBO (B5).
	std::uint64_t InstanceCustomDataBda = 0;
	/// @brief BDA of the `Material` plugin's parameter block SSBO (L3 per-instance / per-material data).
	std::uint64_t MaterialParamBda = 0;
	/// @brief BDA of the compacted feedback hash table (B3), so a cull pass can read it without a slot.
	std::uint64_t FeedbackHashBda = 0;

	/// @brief Bindless slot of the 4-cascade CSM shadow atlas (`KInvalidBindlessIndex` when off).
	std::uint32_t CsmAtlasBindlessSlot = KInvalidBindlessIndex;
	/// @brief Bindless slot of the surface-cache HDR radiance atlas.
	std::uint32_t SurfaceCacheRadianceBindlessSlot = KInvalidBindlessIndex;
	/// @brief Bindless slot of the sky `TextureCube`.
	std::uint32_t SkyCubeBindlessSlot = KInvalidBindlessIndex;
	/// @brief Bindless slot of the virtual-texture physical atlas.
	std::uint32_t VtAtlasBindlessSlot = KInvalidBindlessIndex;

	/// @brief ABI of this block (`KStreamingCoreAbiVersion`); a shader compares it at frame start.
	std::uint32_t AbiVersion = KStreamingCoreAbiVersion;
	/// @brief Number of live instances in the B5 table this frame.
	std::uint32_t InstanceCount = 0;
	/// @brief Capacity of the B5 table (the SSBO's element count).
	std::uint32_t InstanceCapacity = 0;
	/// @brief Frame epoch the block was filled for (`IRHI::GetCurrentFrameEpoch`), for stale-frame gating.
	std::uint32_t Reserved = 0;
};

static_assert(std::is_trivially_copyable_v<FSceneGlobalBindingsUbo>,
	"the unified Set 0 block is uploaded as raw bytes, so it must be trivially copyable");
static_assert(alignof(FSceneGlobalBindingsUbo) == 16,
	"std140 requires the block to start on a 16-byte boundary");
static_assert(sizeof(FSceneGlobalBindingsUbo) == 80,
	"the block is five 64-bit addresses + eight 32-bit words (72 B), padded to a 16-byte multiple");
static_assert(offsetof(FSceneGlobalBindingsUbo, InstanceBoundsBda) == 0,
	"ABI: the first address is the first word");
static_assert(offsetof(FSceneGlobalBindingsUbo, FeedbackHashBda) == 32,
	"ABI: the fifth address starts at byte 32 (the five occupy bytes 0..39)");
static_assert(offsetof(FSceneGlobalBindingsUbo, CsmAtlasBindlessSlot) == 40,
	"ABI: the four bindless slots start at byte 40");
static_assert(offsetof(FSceneGlobalBindingsUbo, AbiVersion) == 56,
	"ABI: AbiVersion starts at byte 56");
static_assert(offsetof(FSceneGlobalBindingsUbo, Reserved) == 68,
	"ABI: the last word is at byte 68 (bytes 72..79 are the std140 tail padding)");

/// @brief GLSL twin of `FSceneGlobalBindingsUbo` (`std140`, 80 bytes), for a consumer's own kernel.
#include "Shaders/KSceneGlobalBindingsUboGlsl.glsl.h"

} // namespace Maho
