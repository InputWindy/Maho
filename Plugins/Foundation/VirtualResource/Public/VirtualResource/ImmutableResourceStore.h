/// Create-if-absent publication shared by MVRS objects and their entry points.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace Maho
{
enum class EVirtualResourcePublication : std::uint8_t
{
	Published,
	AlreadyPresent,
	InvalidInput,
	Conflict,
	Failed
};

/// The application owns the root and its directory structure. All writers may race to
/// publish objects, but never rename parent directories or mutate committed objects.
/// This promises atomic visibility on hard-link capable volumes, not power-loss durability.
class FImmutableResourceStore
{
public:
	explicit FImmutableResourceStore(std::filesystem::path InRoot) : Root(std::move(InRoot)) {}

	/// Only generated names (lowercase ASCII letters, digits, dots and hyphens) below Root.
	/// Check each existing ancestor before creating the next. Reject junctions/redirects.
	[[nodiscard]] bool Resolve(const std::filesystem::path& Relative, bool bCreate,
		std::filesystem::path& Out) const
	{
		namespace Fs = std::filesystem;
		if (Root.empty() || Relative.empty() || Relative.has_root_path()) return false;
		for (const auto& Part : Relative)
		{
			const auto Name = Part.generic_u8string();
			if (Name.empty() || Name.front() == '.' || Name.back() == '.'
				|| Name.find_first_not_of(u8"abcdefghijklmnopqrstuvwxyz0123456789.-") != Name.npos)
				return false;
		}
		std::error_code Error;
		if (bCreate)
		{
			Fs::create_directories(Root, Error);
			if (Error) return false;
		}
		auto Parent = Fs::canonical(Root, Error);
		if (Error) return false;
		for (const auto& Component : Relative.parent_path())
		{
			Parent /= Component;
			if (bCreate)
			{
				Fs::create_directory(Parent, Error);
				if (Error) return false;
			}
			if (Fs::canonical(Parent, Error) != Parent || Error) return false;
		}
		auto File = Parent / Relative.filename();
		if (!bCreate && (!Fs::is_regular_file(Fs::symlink_status(File, Error)) || Error
			|| Fs::canonical(File, Error) != File || Error)) return false;
		Out = std::move(File);
		return true;
	}

	/// Write a private file, close and verify it, then arbitrate against a concurrent
	/// winner. Verify receives (path, isExistingWinner) and returns a publication status.
	template<class TWrite, class TVerify>
	[[nodiscard]] EVirtualResourcePublication Publish(const std::filesystem::path& Relative,
		TWrite Write, TVerify Verify) const
	{
		using EResult = EVirtualResourcePublication;
		std::filesystem::path Destination;
		FStagingArea Stage;
		if (!Resolve(Relative, true, Destination) || !Stage.Create(Destination.parent_path())
			|| !Write(Stage.File)) return EResult::Failed;
		const auto Status = Verify(Stage.File, false);
		if (Status != EResult::Published) return Status;
		std::error_code Error;
		std::filesystem::create_hard_link(Stage.File, Destination, Error);
		if (!Error) return EResult::Published;
		if (!Resolve(Relative, false, Destination)) return EResult::Failed;
		return Verify(Destination, true);
	}

	[[nodiscard]] static bool WriteImage(const std::filesystem::path& Path, std::span<const std::byte> Image)
	{
		if (Image.empty() || Image.size() > static_cast<std::uint64_t>((std::numeric_limits<std::streamsize>::max)()))
			return false;
		std::ofstream File(Path, std::ios::binary | std::ios::trunc);
		File.write(reinterpret_cast<const char*>(Image.data()), static_cast<std::streamsize>(Image.size()));
		File.close();
		return static_cast<bool>(File);
	}

private:
	struct FStagingArea
	{
		std::filesystem::path Directory;
		std::filesystem::path File;

		[[nodiscard]] bool Create(const std::filesystem::path& Parent)
		{
			static std::atomic<std::uint64_t> Sequence{0};
			const auto Prefix = ".stage-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
			for (;;)
			{
				const auto Path = Parent / (Prefix + "-" + std::to_string(Sequence.fetch_add(1, std::memory_order_relaxed)));
				std::error_code Error;
				if (std::filesystem::create_directory(Path, Error))
				{
					Directory = Path;
					File = Directory / "artifact";
					return true;
				}
				if (Error) return false;
			}
		}

		~FStagingArea()
		{
			std::error_code Ignored;
			if (!File.empty()) std::filesystem::remove(File, Ignored);
			if (!Directory.empty()) std::filesystem::remove(Directory, Ignored);
		}
	};

	std::filesystem::path Root;
};
} // namespace Maho
