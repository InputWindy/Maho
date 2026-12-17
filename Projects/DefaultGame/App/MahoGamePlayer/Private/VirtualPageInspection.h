/// @file Read-only, single-page probe. No project import, pak extraction, world or graphics module.
#pragma once

#include "InspectionHost.h"
#include <Runtime/CommandLine.h>
#include <Runtime/EngineRuntime.h>
#include <VirtualResource/VirtualResource.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <string>
#include <string_view>

namespace Maho::Inspection
{
namespace VirtualPageDetail
{
template <typename UInt>
[[nodiscard]] inline bool ParseUnsigned(std::string_view Text, UInt& Out)
{
	if (Text.empty())
	{
		return false;
	}
	const auto End = Text.data() + Text.size();
	const auto Result = std::from_chars(Text.data(), End, Out);
	return Result.ec == std::errc{} && Result.ptr == End;
}

[[nodiscard]] inline bool ValidRelative(std::string_view Path)
{
	if (Path.empty() || Path.find_first_of("\\:") != std::string_view::npos
		|| std::any_of(Path.begin(), Path.end(), [](char C) { return static_cast<unsigned char>(C) < 32u; }))
	{
		return false;
	}
	for (;;)
	{
		const auto Slash = Path.find('/');
		const auto Segment = Path.substr(0, Slash);
		if (Segment.empty() || Segment.ends_with('.') || Segment.ends_with(' '))
		{
			return false;
		}
		if (Slash == std::string_view::npos)
		{
			return true;
		}
		Path.remove_prefix(Slash + 1);
	}
}

[[nodiscard]] inline bool InsidePhysicalRoot(std::string_view Directory, std::string_view Relative)
{
	std::error_code Error;
	const auto Root = std::filesystem::canonical(ProjectImport::PathFromText(Directory), Error);
	if (Error)
	{
		return false;
	}
	const auto Target = std::filesystem::canonical(Root / ProjectImport::PathFromText(Relative), Error);
	if (Error)
	{
		return false;
	}
	const auto Within = Target.lexically_relative(Root);
	return !Within.empty() && *Within.begin() != ".." && std::filesystem::is_regular_file(Target, Error) && !Error;
}
} // namespace VirtualPageDetail

[[nodiscard]] inline int RunVirtualPageInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory)
{
	// FCommandLine coalesces duplicate keys. Check the raw argument count as well as the unique keys.
	const bool bPak = CommandLine.Has("pak");
	if (Argc != 8 || CommandLine.OptionCount() != 7 || !CommandLine.GetPositionals().empty()
		|| bPak == CommandLine.Has("content-dir")
		|| std::none_of(Argv + 1, Argv + Argc, [](const char* Arg)
		{
			return Arg && std::string_view(Arg) == "--inspect-virtual-page";
		}))
	{
		return Fail("InvalidVirtualPageArguments");
	}
	const auto SourcePath = CommandLine.Get(bPak ? "pak" : "content-dir");
	const auto Relative = CommandLine.Get("resource");
	if (SourcePath.empty() || !VirtualPageDetail::ValidRelative(Relative)
		|| (!bPak && !VirtualPageDetail::InsidePhysicalRoot(SourcePath, Relative)))
	{
		return Fail("InvalidVirtualPagePath");
	}
	FVirtualResourceId Identity;
	std::uint64_t PageId = 0;
	if (!VirtualPageDetail::ParseUnsigned(CommandLine.Get("producer-type"), Identity.ProducerType)
		|| !VirtualPageDetail::ParseUnsigned(CommandLine.Get("producer-version"), Identity.ProducerVersion)
		|| !FContentHash256::FromHexString(CommandLine.Get("build-key"), Identity.BuildKey)
		|| !Identity.IsValid() || !VirtualPageDetail::ParseUnsigned(CommandLine.Get("page-id"), PageId))
	{
		return Fail("InvalidVirtualPageIdentity");
	}

	FEngineRuntime Runtime;
	if (!Initialize(Runtime, Argc, Argv, ProgramDirectory, {"VFS"}))
	{
		return Fail("VirtualPageRuntimeFailed");
	}
	auto* Vfs = GetVFS();
	if (!Vfs)
	{
		return Fail("VirtualPageVfsUnavailable");
	}
	const auto Handle = bPak ? Vfs->MountPak("/", SourcePath) : Vfs->MountPhysical("/", SourcePath, 0, true);
	FVFSRangeSource Source;
	if (!Handle.IsValid() || !Vfs->OpenRangeSource("/" + Relative, Source))
	{
		return Fail("VirtualPageSourceFailed");
	}
	FVirtualResourceReader Reader;
	if (!Reader.Open(std::move(Source), Identity))
	{
		return Fail("VirtualPageDirectoryRejected");
	}
	const auto& Directory = *Reader.GetDirectory();
	const auto* Page = Directory.FindPage(PageId);
	if (!Page)
	{
		return Fail("VirtualPageMissing");
	}
	std::vector<std::byte> Bytes;
	if (!Reader.ReadPage(PageId, Bytes))
	{
		return Fail("VirtualPageDataRejected");
	}
	const auto& Chunk = Directory.Chunks[Page->ChunkIndex];
	// The first chunk starts exactly after the fixed header and directory. IDs are decimal strings
	// so platforms using binary64 for JSON numbers cannot lose high bits of a producer address.
	return WriteJson(std::format(
		R"({{"ok":true,"resource":{},"producerType":{},"producerVersion":{},"buildKey":"{}",)"
		R"("pageId":"{}","chunkId":"{}","directoryBytes":{},"fileOffset":{},"storedBytes":{},)"
		R"("logicalBytes":{},"gpuBytes":{},"sha256":"{}"}})",
		JsonQuoted(Relative), Identity.ProducerType, Identity.ProducerVersion, Identity.BuildKey.ToHexString(),
		PageId, Chunk.Id, Directory.Chunks.front().FileOffset, Chunk.FileOffset + Page->ChunkOffset,
		Page->StoredBytes, Bytes.size(), Page->GpuBytes, ComputeSha256(Bytes).ToHexString()), 0);
}
} // namespace Maho::Inspection
