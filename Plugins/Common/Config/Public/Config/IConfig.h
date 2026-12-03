/// @file
/// @brief Pure interfaces for INI configuration (`IConfig`) and Console Variables (`ICVarRegistry`).
///        Zero link dependency on Config.dll.
///
/// Design:
///   - `ECVarFlags::Shipping` gates registration in Shipping builds (non-Shipping CVars degrade
///     to their compile-time defaults and are never registered).
///   - `ECVarFlags::ReadOnly` blocks runtime `Set*()` while still honoring initial `[ConsoleVariables]`
///     values loaded lazily from `Config/DefaultEngine.ini` (matching Maho's single-source K rule).
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

enum class ECVarFlags : std::uint32_t
{
	None     = 0,
	Cheat    = 1u << 0,
	ReadOnly = 1u << 1,
	Shipping = 1u << 2,
};

[[nodiscard]] constexpr ECVarFlags operator|(ECVarFlags A, ECVarFlags B) noexcept
{
	return static_cast<ECVarFlags>(static_cast<std::uint32_t>(A) | static_cast<std::uint32_t>(B));
}

[[nodiscard]] constexpr bool HasCVarFlag(ECVarFlags Flags, ECVarFlags Test) noexcept
{
	return (static_cast<std::uint32_t>(Flags) & static_cast<std::uint32_t>(Test)) != 0;
}

enum class ECVarType : std::uint8_t
{
	Int,
	Float,
	Bool,
	String,
};

class IConsoleVariable
{
public:
	virtual ~IConsoleVariable() = default;

	[[nodiscard]] virtual std::string_view GetName() const noexcept        = 0;
	[[nodiscard]] virtual std::string_view GetDescription() const noexcept = 0;
	[[nodiscard]] virtual ECVarType        GetType() const noexcept        = 0;
	[[nodiscard]] virtual ECVarFlags       GetFlags() const noexcept       = 0;

	[[nodiscard]] virtual int         GetInt() const    = 0;
	[[nodiscard]] virtual float       GetFloat() const  = 0;
	[[nodiscard]] virtual bool        GetBool() const   = 0;
	[[nodiscard]] virtual std::string GetString() const = 0;

	virtual bool SetInt(int Value)                 = 0;
	virtual bool SetFloat(float Value)             = 0;
	virtual bool SetBool(bool Value)               = 0;
	virtual bool SetString(std::string_view Value) = 0;
};

class IConfig
{
public:
	virtual ~IConfig() = default;

	/// @brief Loads/merges an INI file (`[Section]` + `Key=Value`). Returns true if opened & parsed.
	virtual bool LoadFile(const std::filesystem::path& FilePath) = 0;

	/// @brief Parses INI text directly (useful for tests or embedded defaults).
	virtual void LoadText(std::string_view IniText) = 0;

	[[nodiscard]] virtual bool        HasKey(std::string_view Section, std::string_view Key) const = 0;
	[[nodiscard]] virtual std::string GetString(std::string_view Section, std::string_view Key,
		std::string_view Default = {}) const = 0;
	[[nodiscard]] virtual int         GetInt(std::string_view Section, std::string_view Key,
		int Default = 0) const = 0;
	[[nodiscard]] virtual float       GetFloat(std::string_view Section, std::string_view Key,
		float Default = 0.0f) const = 0;
	[[nodiscard]] virtual bool        GetBool(std::string_view Section, std::string_view Key,
		bool Default = false) const = 0;

	virtual void SetString(std::string_view Section, std::string_view Key, std::string_view Value) = 0;
};

class ICVarRegistry
{
public:
	virtual ~ICVarRegistry() = default;

	virtual IConsoleVariable* RegisterInt(std::string_view Name, int DefaultValue,
		std::string_view Description, ECVarFlags Flags = ECVarFlags::None) = 0;
	virtual IConsoleVariable* RegisterFloat(std::string_view Name, float DefaultValue,
		std::string_view Description, ECVarFlags Flags = ECVarFlags::None) = 0;
	virtual IConsoleVariable* RegisterBool(std::string_view Name, bool DefaultValue,
		std::string_view Description, ECVarFlags Flags = ECVarFlags::None) = 0;
	virtual IConsoleVariable* RegisterString(std::string_view Name, std::string_view DefaultValue,
		std::string_view Description, ECVarFlags Flags = ECVarFlags::None) = 0;

	[[nodiscard]] virtual IConsoleVariable*       Find(std::string_view Name) const = 0;
	[[nodiscard]] virtual std::vector<std::string> ListNames() const                = 0;
};

[[nodiscard]] inline IConfig* GetConfig() noexcept
{
	return GetService<IConfig>();
}

[[nodiscard]] inline ICVarRegistry* GetCVarRegistry() noexcept
{
	return GetService<ICVarRegistry>();
}

} // namespace Maho
