/// @file
/// @brief The two enumerations every shader path in the engine names -- the SHADER STAGE and the SHADER
///        PLATFORM (the SPIR-V target) -- with their `ToString` overloads and the one device-derived
///        platform resolve (`GetDeviceShaderPlatform`).
///
/// ## Why they live here now
///
/// `EShaderStageType` used to be declared in `Plugins/Rendering/Render/Public/Render/ShaderProgramDesc.h` and
/// `EShaderPlatformType` in `Plugins/Rendering/Render/Public/Render/IRender.h`. That was fine while the only
/// consumer of a stage or a platform was the renderer itself. After the F3-F7 split the SHADER LIBRARY
/// (`Plugins/Rendering/ShaderProgram`, `TYPE Runtime`) owns the key, the catalog and the binary container, and it
/// must be able to say "this blob is a Compute / Vulkan12 program" WITHOUT including `Render` -- a
/// library module that knows the frame graph would invert the layering.
///
/// Both historical headers now `#include <Shader/ShaderPlatform.h>` and keep every consumer unchanged:
/// the enumerators, the `ToString` overload set and the signature of `GetDeviceShaderPlatform` are
/// byte-for-byte the ones that shipped. `Render` depends on `ShaderProgram` (`Runtime -> Runtime`),
/// never the other way round.
///
/// ## Why the platform is resolved from the DEVICE and never from the source text
///
/// One value per DEVICE tier, resolved from the hardware, exactly like UE's per-machine `EShaderPlatform`
/// (`Engine/Source/Runtime/RHI/Public/RHIGlobals.h:965` "Get the shader platform associated with the
/// supplied feature level on this machine", over the `EShaderPlatform` enumeration of
/// `Engine/Source/Runtime/RHI/Public/RHIShaderPlatform.h:10`). A translator therefore has to be TOLD
/// which platform it targets; it must never sniff the source for extension strings and guess.
#pragma once

#include <RHI/IRHI.h>

#include <cstdint>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The stage
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which shader stage a GLSL string compiles as.
///
/// A plain `uint8` enum -- no shaderc type leaks through it, and this header stays third-party free.
/// `Render/ShaderProgramDesc.h` includes THIS header, so every existing consumer is unchanged.
enum class EShaderStageType : std::uint8_t
{
	Vertex   = 0,
	Fragment = 1,
	Compute  = 2,
};

/// @brief Human-readable stage name (`"Vertex"` / `"Fragment"` / `"Compute"`).
[[nodiscard]] constexpr const char* ToString(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return "Vertex";
	case EShaderStageType::Fragment: return "Fragment";
	case EShaderStageType::Compute:  return "Compute";
	}
	return "Unknown";
}

/// @brief How many values `EShaderStageType` has (the loop bound of every table that is indexed by it).
inline constexpr std::uint32_t KShaderStageTypeCount = 3u;

/// @brief `true` when `Value` is one of the three enumerators (guards a value read from a binary file).
[[nodiscard]] constexpr bool IsValidShaderStageType(std::uint8_t Value) noexcept
{
	return Value < static_cast<std::uint8_t>(KShaderStageTypeCount);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The platform (the SPIR-V target)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The SPIR-V target a shader is compiled for -- the engine's `EShaderPlatform` analogue.
enum class EShaderPlatformType : std::uint8_t
{
	/// @brief Vulkan 1.1 track (SPIR-V 1.3): no descriptor indexing, no buffer device address.
	Vulkan11 = 0,
	/// @brief Vulkan 1.2+ track (SPIR-V 1.5): `RuntimeDescriptorArray`, `PhysicalStorageBuffer`,
	///        `GroupNonUniform*` -- the bindless / BDA / subgroup capabilities of a `HighEnd` device.
	Vulkan12 = 1,
};

/// @brief Human-readable shader-platform name (`"Vulkan11"` / `"Vulkan12"`).
[[nodiscard]] constexpr const char* ToString(EShaderPlatformType Platform) noexcept
{
	switch (Platform)
	{
	case EShaderPlatformType::Vulkan11: return "Vulkan11";
	case EShaderPlatformType::Vulkan12: return "Vulkan12";
	}
	return "Unknown";
}

/// @brief How many values `EShaderPlatformType` has (the loop bound of every per-platform table).
inline constexpr std::uint32_t KShaderPlatformTypeCount = 2u;

/// @brief `true` when `Value` is one of the two enumerators (guards a value read from a binary file).
[[nodiscard]] constexpr bool IsValidShaderPlatformType(std::uint8_t Value) noexcept
{
	return Value < static_cast<std::uint8_t>(KShaderPlatformTypeCount);
}

/// @brief The shader platform of the device THIS process drives -- the single source of truth for the
///        SPIR-V target, exactly like UE's per-machine `EShaderPlatform`.
///
/// The device tier already says everything the target needs: `ERHIFeatureLevel::HighEnd` means
/// descriptor indexing + buffer device address are probed and enabled, which is precisely the
/// capability set that only exists in SPIR-V 1.5; `Desktop` is the Vulkan 1.1-compatible baseline.
/// @param OutPlatform Receives the platform of the installed device.
/// @return `false` when no RHI service is installed (there is no device, so there is no platform: the
///         caller must refuse to compile rather than silently guess a target).
[[nodiscard]] inline bool GetDeviceShaderPlatform(EShaderPlatformType& OutPlatform) noexcept
{
	const IRHI* Rhi = GetRHI();
	if (Rhi == nullptr)
	{
		return false;
	}
	OutPlatform = (Rhi->GetCapabilities().FeatureLevel == ERHIFeatureLevel::HighEnd)
		? EShaderPlatformType::Vulkan12
		: EShaderPlatformType::Vulkan11;
	return true;
}

} // namespace Maho