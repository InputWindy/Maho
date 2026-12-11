/// @file
/// @brief Lightweight command-line parser (`FCommandLine`) supporting `--key=value`, `--flag`,
///        and `-k value` forms with zero third-party dependencies.
#pragma once

#include "MahoRuntimeApi.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

class MAHO_MAHORUNTIME_API FCommandLine
{
public:
	FCommandLine() = default;

	/// @brief Parses standard `main(argc, argv)` arguments, replacing any previously parsed state.
	void Parse(int Argc, const char* const* Argv);

	/// @brief Overload accepting non-const `char**` directly from `main(int argc, char** argv)`.
	void Parse(int Argc, char** Argv)
	{
		Parse(Argc, static_cast<const char* const*>(Argv));
	}

	/// @brief Returns true if the option or flag `Key` was present (leading `-`/`--` optional).
	[[nodiscard]] bool Has(std::string_view Key) const;

	/// @brief Returns the string value of `Key`, or `Default` if absent or specified as a bare flag.
	[[nodiscard]] std::string Get(std::string_view Key, std::string_view Default = {}) const;

	/// @brief Parses `Key` as a 32-bit signed integer, returning `Default` if absent or malformed.
	[[nodiscard]] int GetInt(std::string_view Key, int Default = 0) const;

	/// @brief Parses `Key` as a 64-bit signed integer, returning `Default` if absent or malformed.
	[[nodiscard]] std::int64_t GetInt64(std::string_view Key, std::int64_t Default = 0) const;

	/// @brief Parses `Key` as a boolean. A bare `--flag` evaluates to `true`; explicit values
	///        accept `1/0`, `true/false`, `yes/no`, `on/off` (case-insensitive).
	[[nodiscard]] bool GetBool(std::string_view Key, bool Default = false) const;

	/// @brief Returns `argv[0]` if provided during `Parse`.
	[[nodiscard]] std::string_view GetExecutable() const noexcept { return Executable; }

	/// @brief Returns positional (non-option) arguments in order.
	[[nodiscard]] const std::vector<std::string>& GetPositionals() const noexcept { return Positionals; }

	/// @brief Total number of parsed options/flags.
	[[nodiscard]] std::size_t OptionCount() const noexcept { return Options.size(); }

private:
	struct FOption
	{
		std::string Key;
		std::string Value;
		bool        bHasValue = false;
	};

	[[nodiscard]] const FOption* FindOption(std::string_view Key) const noexcept;
	void                         UpsertOption(std::string_view Key, std::string_view Value, bool bHasValue);

	std::string              Executable;
	std::vector<FOption>     Options;
	std::vector<std::string> Positionals;
};

} // namespace Maho
