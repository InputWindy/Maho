/// @file
/// @brief 路径与文本 IO 的两个小工具（`GameWorld` 私有）。
///
/// 路径为什么要两套转换：一个公开的路径参数可能来自两种拼写 ——
///   - UTF-8（引擎自己生成的，例如 `IPaths::GetExecutableDir()`），若按进程 ANSI 代码页解码就会变成
///     乱码路径，表现为"我刚写的文件不存在"；
///   - 进程自身的窄编码（`argv` 透传），它不是合法 UTF-8，用 MSVC 的 `u8string` 构造会抛
///     `system_error`。
/// 所以先试 UTF-8，失败再退回窄编码 —— 两条路都不抛异常到调用方。
#pragma once

#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace Maho::WorldDetail
{

/// @brief 把引擎路径字符串转成 `std::filesystem::path`（绝不抛出）。
[[nodiscard]] inline std::filesystem::path PathFromUtf8(std::string_view Text)
{
	const std::u8string Utf8(reinterpret_cast<const char8_t*>(Text.data()), Text.size());
	try
	{
		return std::filesystem::path(Utf8);
	}
	catch (const std::exception&)
	{
		return std::filesystem::path(std::string(Text));
	}
}

/// @brief 读一个文本文件（二进制读，不做换行转换）。空文件视为成功（`Out` 为空）。
[[nodiscard]] inline bool ReadTextFile(const std::filesystem::path& Path, std::string& Out,
	std::string* OutError = nullptr)
{
	Out.clear();

	std::ifstream File(Path, std::ios::binary | std::ios::ate);
	if (!File.is_open())
	{
		if (OutError != nullptr)
		{
			*OutError = "cannot open '" + Path.generic_string() + "'";
		}
		return false;
	}

	const std::streampos End = File.tellg();
	if (End < std::streampos(0))
	{
		if (OutError != nullptr)
		{
			*OutError = "cannot size '" + Path.generic_string() + "'";
		}
		return false;
	}
	const std::size_t Size = static_cast<std::size_t>(End);
	if (Size == 0)
	{
		return true;
	}

	Out.resize(Size);
	File.seekg(std::streampos(0), std::ios::beg);
	File.read(Out.data(), static_cast<std::streamsize>(Size));
	if (File.fail())
	{
		Out.clear();
		if (OutError != nullptr)
		{
			*OutError = "cannot read '" + Path.generic_string() + "'";
		}
		return false;
	}
	return true;
}

/// @brief 小写化（只用于 ASCII 的扩展名 / 枚举名比较，不做 locale 折叠）。
[[nodiscard]] inline std::string ToLowerAscii(std::string_view Text)
{
	std::string Result;
	Result.reserve(Text.size());
	for (const char Character : Text)
	{
		const char Lower = (Character >= 'A' && Character <= 'Z')
			? static_cast<char>(Character - 'A' + 'a')
			: Character;
		Result.push_back(Lower);
	}
	return Result;
}

/// @brief 扩展名比较（大小写不敏感，含 `.mworldfx.json` 这类双段后缀）。
[[nodiscard]] inline bool HasSuffix(const std::filesystem::path& Path, std::string_view Suffix)
{
	const std::string Name = ToLowerAscii(Path.filename().string());
	const std::string Tail = ToLowerAscii(Suffix);
	return Name.size() >= Tail.size()
		&& Name.compare(Name.size() - Tail.size(), Tail.size(), Tail) == 0;
}

} // namespace Maho::WorldDetail
