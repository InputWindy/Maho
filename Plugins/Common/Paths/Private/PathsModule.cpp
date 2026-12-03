#include <Core/Module/Assembly.h>
#include <Core/Module/Module.h>
#include <Paths/IPaths.h>

#include <cstddef>
#include <filesystem>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace
{

struct FTransparentStringHash
{
	using is_transparent = void;

	[[nodiscard]] std::size_t operator()(std::string_view Value) const noexcept
	{
		return std::hash<std::string_view>{}(Value);
	}

	[[nodiscard]] std::size_t operator()(const std::string& Value) const noexcept
	{
		return std::hash<std::string_view>{}(Value);
	}
};

struct FTransparentStringEqual
{
	using is_transparent = void;

	[[nodiscard]] bool operator()(std::string_view Left, std::string_view Right) const noexcept
	{
		return Left == Right;
	}
};

[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Utf8)
{
	const auto* Begin = reinterpret_cast<const char8_t*>(Utf8.data());
	return std::filesystem::path(Begin, Begin + Utf8.size());
}

class FPathsModule final
	: public Maho::IModule
	, public Maho::IPaths
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		const std::filesystem::path ExeDir = Maho::FAssembly::ExecutableDir();
		std::error_code ErrorCode;
		std::filesystem::path ProjectDir = std::filesystem::current_path(ErrorCode);
		if (ErrorCode)
		{
			ProjectDir = ExeDir;
		}

		{
			std::unique_lock Lock(Mutex);
			CachedExecutableDir = ExeDir;
			Roots.clear();
			Roots.emplace("Bin", ExeDir);
			Roots.emplace("Saved", ExeDir / "Saved");
			Roots.emplace("Config", ExeDir / "Config");
			Roots.emplace("Project", ProjectDir);
		}

		return Context.Services.Register<Maho::IPaths>(this);
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::IPaths>(this);
		std::unique_lock Lock(Mutex);
		Roots.clear();
		CachedExecutableDir.clear();
	}

	void SetRoot(std::string_view Alias, const std::filesystem::path& PhysicalPath) override
	{
		if (Alias.empty())
		{
			return;
		}
		std::unique_lock Lock(Mutex);
		const auto It = Roots.find(Alias);
		if (It != Roots.end())
		{
			It->second = PhysicalPath;
		}
		else
		{
			Roots.emplace(std::string(Alias), PhysicalPath);
		}
	}

	bool HasRoot(std::string_view Alias) const override
	{
		std::shared_lock Lock(Mutex);
		return Roots.find(Alias) != Roots.end();
	}

	std::filesystem::path Resolve(std::string_view VirtualPath) const override
	{
		if (VirtualPath.empty())
		{
			return {};
		}

		std::string_view Alias;
		std::string_view Remainder;
		bool             bHasSeparator = false;

		const std::size_t SepPos = VirtualPath.find_first_of(":/\\");
		if (SepPos == std::string_view::npos)
		{
			Alias = VirtualPath;
		}
		else if (SepPos > 0)
		{
			Alias         = VirtualPath.substr(0, SepPos);
			Remainder     = VirtualPath.substr(SepPos + 1);
			bHasSeparator = true;

			// Strip leading slashes after ':' or '/' (e.g. "Alias:/Sub/Path" or "Alias//Sub/Path").
			while (!Remainder.empty() && (Remainder.front() == '/' || Remainder.front() == '\\'))
			{
				Remainder.remove_prefix(1);
			}
		}

		if (!Alias.empty())
		{
			std::shared_lock Lock(Mutex);
			const auto It = Roots.find(Alias);
			if (It != Roots.end())
			{
				if (!bHasSeparator || Remainder.empty())
				{
					return It->second.lexically_normal();
				}
				return (It->second / PathFromUtf8(Remainder)).lexically_normal();
			}
		}

		return PathFromUtf8(VirtualPath).lexically_normal();
	}

	std::filesystem::path GetExecutableDir() const override
	{
		std::shared_lock Lock(Mutex);
		return CachedExecutableDir;
	}

private:
	using FRootMap = std::unordered_map<
		std::string,
		std::filesystem::path,
		FTransparentStringHash,
		FTransparentStringEqual>;

	mutable std::shared_mutex Mutex;
	std::filesystem::path     CachedExecutableDir;
	FRootMap                  Roots;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FPathsModule, "Paths", nullptr)
