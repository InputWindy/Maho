#include <Runtime/CommandLine.h>

#include <cctype>
#include <charconv>

namespace Maho
{

namespace
{

[[nodiscard]] std::string_view NormalizeKey(std::string_view RawKey) noexcept
{
	if (RawKey.starts_with("--"))
	{
		RawKey.remove_prefix(2);
	}
	else if (RawKey.starts_with('-'))
	{
		RawKey.remove_prefix(1);
	}
	return RawKey;
}

[[nodiscard]] std::string_view TrimAscii(std::string_view Text) noexcept
{
	while (!Text.empty() && std::isspace(static_cast<unsigned char>(Text.front())) != 0)
	{
		Text.remove_prefix(1);
	}
	while (!Text.empty() && std::isspace(static_cast<unsigned char>(Text.back())) != 0)
	{
		Text.remove_suffix(1);
	}
	return Text;
}

[[nodiscard]] bool EqualsIgnoreCase(std::string_view A, std::string_view B) noexcept
{
	if (A.size() != B.size())
	{
		return false;
	}
	for (std::size_t I = 0; I < A.size(); ++I)
	{
		if (std::tolower(static_cast<unsigned char>(A[I])) != std::tolower(static_cast<unsigned char>(B[I])))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool IsOptionToken(std::string_view Token) noexcept
{
	if (Token.size() < 2 || Token[0] != '-')
	{
		return false;
	}
	// Treat negative numeric literals (e.g. "-5", "-0.5") as values rather than short flags.
	if (Token[1] != '-' && std::isdigit(static_cast<unsigned char>(Token[1])) != 0)
	{
		return false;
	}
	return true;
}

} // namespace

void FCommandLine::Parse(int Argc, const char* const* Argv)
{
	Executable.clear();
	Options.clear();
	Positionals.clear();

	if (Argc <= 0 || Argv == nullptr)
	{
		return;
	}

	if (Argv[0] != nullptr)
	{
		Executable = Argv[0];
	}

	bool bPositionalOnly = false;
	for (int I = 1; I < Argc; ++I)
	{
		if (Argv[I] == nullptr)
		{
			continue;
		}

		const std::string_view Token(Argv[I]);
		if (bPositionalOnly)
		{
			Positionals.emplace_back(Token);
			continue;
		}

		if (Token == "--")
		{
			bPositionalOnly = true;
			continue;
		}

		if (Token.starts_with("--"))
		{
			const std::string_view Body = Token.substr(2);
			if (Body.empty())
			{
				continue;
			}

			const std::size_t EqPos = Body.find('=');
			if (EqPos != std::string_view::npos)
			{
				const std::string_view Key = Body.substr(0, EqPos);
				const std::string_view Val = Body.substr(EqPos + 1);
				if (!Key.empty())
				{
					UpsertOption(Key, Val, true);
				}
			}
			else
			{
				UpsertOption(Body, {}, false);
			}
			continue;
		}

		if (IsOptionToken(Token))
		{
			const std::string_view Body = Token.substr(1);
			const std::size_t EqPos     = Body.find('=');
			if (EqPos != std::string_view::npos)
			{
				const std::string_view Key = Body.substr(0, EqPos);
				const std::string_view Val = Body.substr(EqPos + 1);
				if (!Key.empty())
				{
					UpsertOption(Key, Val, true);
				}
				continue;
			}

			// Short option `-k value` consumes the following token when it is not another option.
			if (I + 1 < Argc && Argv[I + 1] != nullptr)
			{
				const std::string_view Next(Argv[I + 1]);
				if (Next != "--" && !IsOptionToken(Next))
				{
					UpsertOption(Body, Next, true);
					++I;
					continue;
				}
			}

			UpsertOption(Body, {}, false);
			continue;
		}

		Positionals.emplace_back(Token);
	}
}

bool FCommandLine::Has(std::string_view Key) const
{
	return FindOption(NormalizeKey(Key)) != nullptr;
}

std::string FCommandLine::Get(std::string_view Key, std::string_view Default) const
{
	const FOption* Opt = FindOption(NormalizeKey(Key));
	if (Opt == nullptr || !Opt->bHasValue)
	{
		return std::string(Default);
	}
	return Opt->Value;
}

int FCommandLine::GetInt(std::string_view Key, int Default) const
{
	const FOption* Opt = FindOption(NormalizeKey(Key));
	if (Opt == nullptr || !Opt->bHasValue)
	{
		return Default;
	}

	const std::string_view Trimmed = TrimAscii(Opt->Value);
	if (Trimmed.empty())
	{
		return Default;
	}

	int Parsed = 0;
	const char* const Begin = Trimmed.data();
	const char* const End   = Trimmed.data() + Trimmed.size();
	const auto [Ptr, Ec]    = std::from_chars(Begin, End, Parsed);
	if (Ec != std::errc{} || Ptr != End)
	{
		return Default;
	}
	return Parsed;
}

std::int64_t FCommandLine::GetInt64(std::string_view Key, std::int64_t Default) const
{
	const FOption* Opt = FindOption(NormalizeKey(Key));
	if (Opt == nullptr || !Opt->bHasValue)
	{
		return Default;
	}

	const std::string_view Trimmed = TrimAscii(Opt->Value);
	if (Trimmed.empty())
	{
		return Default;
	}

	std::int64_t Parsed     = 0;
	const char* const Begin = Trimmed.data();
	const char* const End   = Trimmed.data() + Trimmed.size();
	const auto [Ptr, Ec]    = std::from_chars(Begin, End, Parsed);
	if (Ec != std::errc{} || Ptr != End)
	{
		return Default;
	}
	return Parsed;
}

bool FCommandLine::GetBool(std::string_view Key, bool Default) const
{
	const FOption* Opt = FindOption(NormalizeKey(Key));
	if (Opt == nullptr)
	{
		return Default;
	}
	if (!Opt->bHasValue)
	{
		return true;
	}

	const std::string_view Trimmed = TrimAscii(Opt->Value);
	if (EqualsIgnoreCase(Trimmed, "1") || EqualsIgnoreCase(Trimmed, "true")
		|| EqualsIgnoreCase(Trimmed, "yes") || EqualsIgnoreCase(Trimmed, "on"))
	{
		return true;
	}
	if (EqualsIgnoreCase(Trimmed, "0") || EqualsIgnoreCase(Trimmed, "false")
		|| EqualsIgnoreCase(Trimmed, "no") || EqualsIgnoreCase(Trimmed, "off"))
	{
		return false;
	}
	return Default;
}

const FCommandLine::FOption* FCommandLine::FindOption(std::string_view Key) const noexcept
{
	for (const FOption& Opt : Options)
	{
		if (Opt.Key == Key)
		{
			return &Opt;
		}
	}
	return nullptr;
}

void FCommandLine::UpsertOption(std::string_view Key, std::string_view Value, bool bHasValue)
{
	for (FOption& Opt : Options)
	{
		if (Opt.Key == Key)
		{
			Opt.Value     = Value;
			Opt.bHasValue = bHasValue;
			return;
		}
	}
	Options.push_back(FOption{ std::string(Key), std::string(Value), bHasValue });
}

} // namespace Maho
