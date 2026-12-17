/// @file
/// @brief CPU-only host and stdout contract shared by asset and page inspection.
#pragma once

#include <ProjectImporter/ProjectImporterTypes.h>
#include <Runtime/EngineRuntime.h>
#include <Log/ILog.h>

#include <cstdio>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::Inspection
{

[[nodiscard]] inline std::string JsonEscape(std::string_view Text)
{
	std::string Result;
	Result.reserve(Text.size() + 8u);
	for (const char Character : Text)
	{
		switch (Character)
		{
		case '"':  Result += "\\\""; break;
		case '\\': Result += "\\\\"; break;
		case '\n': Result += "\\n"; break;
		case '\r': Result += "\\r"; break;
		case '\t': Result += "\\t"; break;
		default:
		{
			const unsigned char Byte = static_cast<unsigned char>(Character);
			if (Byte < 0x20u)
			{
				char Buffer[8] = {};
				std::snprintf(Buffer, sizeof(Buffer), "\\u%04x", static_cast<unsigned int>(Byte));
				Result += Buffer;
			}
			else
			{
				Result += Character;
			}
			break;
		}
		}
	}
	return Result;
}

[[nodiscard]] inline std::string JsonQuoted(std::string_view Text)
{
	return std::string("\"") + JsonEscape(Text) + "\"";
}

[[nodiscard]] inline std::string JsonStringArray(const std::vector<std::string>& Items)
{
	std::string Result = "[";
	for (std::size_t Index = 0; Index < Items.size(); ++Index)
	{
		if (Index != 0u)
		{
			Result += ", ";
		}
		Result += JsonQuoted(Items[Index]);
	}
	Result += "]";
	return Result;
}

[[nodiscard]] inline int WriteJson(std::string_view Text, int ExitCode)
{
	if (std::fwrite(Text.data(), 1, Text.size(), stdout) != Text.size()
		|| std::fputc('\n', stdout) == EOF || std::fflush(stdout) != 0)
	{
		return 1;
	}
	return ExitCode;
}

[[nodiscard]] inline int Fail(std::string_view Error)
{
	return WriteJson("{\"ok\":false,\"error\":" + JsonQuoted(Error) + "}", 1);
}

/// Reject overwrites, alternate streams and exports into the deployment.
[[nodiscard]] inline bool OpenSceneDump(const std::filesystem::path& Root, std::filesystem::path& Path, std::FILE*& File)
{
	if (Path.filename().empty() || Path.filename().native().find(L':') != std::wstring::npos) return false;
	std::error_code Ec;
	const auto Parent = std::filesystem::canonical(Path.has_parent_path() ? Path.parent_path() : std::filesystem::path("."),Ec);
	if (Ec) return false;
	for (auto P = Parent; ; P = P.parent_path())
	{
		if (std::filesystem::equivalent(P,Root,Ec) || Ec) return false;
		if (P == P.root_path()) break;
	}
	Path = Parent/Path.filename();
	return _wfopen_s(&File,Path.c_str(),L"wbx") == 0 && File;
}

/// Runtime owns the CPU module batch until scope exit. No window, device or simulation loop.
[[nodiscard]] inline bool Initialize(FEngineRuntime& Runtime, int Argc, char** Argv,
	const std::filesystem::path& ProgramDirectory, std::initializer_list<std::string_view> ModuleNames)
{
	FEngineConfig Config;
	for (std::string_view Name : ModuleNames)
	{
		Config.StartupModules.push_back(ProjectImport::ToUtf8Text(ProgramDirectory / (std::string(Name) + ".dll")));
	}
	// Reserve stdout for exactly one JSON document even during plugin startup and teardown.
	FLogStartupOptions Options{ ELogConsoleStreamType::Stderr, false };
	if (!GetServiceRegistry().Register(&Options))
	{
		return false;
	}
	struct FRegistration
	{
		FLogStartupOptions* Value;
		~FRegistration() { GetServiceRegistry().Unregister(Value); }
	} Registration{ &Options };
	return Runtime.Initialize(Argc, Argv, Config);
}

} // namespace Maho::Inspection
