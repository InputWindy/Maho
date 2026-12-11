#include <Core/Module/Module.h>
#include <Config/IConfig.h>
#include <Paths/IPaths.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

struct FTransparentStringHash
{
	using is_transparent = void;

	[[nodiscard]] std::size_t operator()(std::string_view Value) const noexcept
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

[[nodiscard]] std::string_view TrimView(std::string_view Text) noexcept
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

[[nodiscard]] std::string_view StripInlineComment(std::string_view Text) noexcept
{
	bool bInQuotes = false;
	for (std::size_t I = 0; I < Text.size(); ++I)
	{
		const char Ch = Text[I];
		if (Ch == '"')
		{
			bInQuotes = !bInQuotes;
		}
		else if (!bInQuotes && (Ch == ';' || Ch == '#'))
		{
			return TrimView(Text.substr(0, I));
		}
	}
	return TrimView(Text);
}

[[nodiscard]] std::string ToLowerAscii(std::string_view Text)
{
	std::string Out;
	Out.reserve(Text.size());
	for (char Ch : Text)
	{
		Out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(Ch))));
	}
	return Out;
}

[[nodiscard]] bool TryParseInt(std::string_view Text, int& OutValue) noexcept
{
	const std::string_view Trimmed = TrimView(Text);
	if (Trimmed.empty())
	{
		return false;
	}
	int Parsed = 0;
	const char* Begin = Trimmed.data();
	const char* End   = Trimmed.data() + Trimmed.size();
	const auto [Ptr, Ec] = std::from_chars(Begin, End, Parsed);
	if (Ec == std::errc{} && Ptr == End)
	{
		OutValue = Parsed;
		return true;
	}
	return false;
}

[[nodiscard]] bool TryParseFloat(std::string_view Text, float& OutValue) noexcept
{
	const std::string_view Trimmed = TrimView(Text);
	if (Trimmed.empty())
	{
		return false;
	}
	float Parsed = 0.0f;
	const char* Begin = Trimmed.data();
	const char* End   = Trimmed.data() + Trimmed.size();
	const auto [Ptr, Ec] = std::from_chars(Begin, End, Parsed);
	if (Ec == std::errc{} && Ptr == End && std::isfinite(Parsed))
	{
		OutValue = Parsed;
		return true;
	}
	return false;
}

[[nodiscard]] bool TryParseBool(std::string_view Text, bool& OutValue)
{
	const std::string Lower = ToLowerAscii(TrimView(Text));
	if (Lower == "1" || Lower == "true" || Lower == "yes" || Lower == "on")
	{
		OutValue = true;
		return true;
	}
	if (Lower == "0" || Lower == "false" || Lower == "no" || Lower == "off")
	{
		OutValue = false;
		return true;
	}
	return false;
}

[[nodiscard]] std::string FormatFloat(float Value)
{
	std::ostringstream Stream;
	Stream << Value;
	return Stream.str();
}

class FConsoleVariable final : public Maho::IConsoleVariable
{
public:
	FConsoleVariable(std::string InName, std::string InDescription, Maho::ECVarType InType,
		Maho::ECVarFlags InFlags, int InInt, float InFloat, bool InBool, std::string InString)
		: Name(std::move(InName))
		, Description(std::move(InDescription))
		, Type(InType)
		, Flags(InFlags)
		, IntValue(InInt)
		, FloatValue(InFloat)
		, BoolValue(InBool)
		, StringValue(std::move(InString))
	{
	}

	std::string_view GetName() const noexcept override
	{
		return Name;
	}

	std::string_view GetDescription() const noexcept override
	{
		return Description;
	}

	Maho::ECVarType GetType() const noexcept override
	{
		return Type;
	}

	Maho::ECVarFlags GetFlags() const noexcept override
	{
		return Flags;
	}

	int GetInt() const override
	{
		std::lock_guard Lock(Mutex);
		return IntValue;
	}

	float GetFloat() const override
	{
		std::lock_guard Lock(Mutex);
		return FloatValue;
	}

	bool GetBool() const override
	{
		std::lock_guard Lock(Mutex);
		return BoolValue;
	}

	std::string GetString() const override
	{
		std::lock_guard Lock(Mutex);
		return StringValue;
	}

	bool SetInt(int Value) override
	{
		if (Maho::HasCVarFlag(Flags, Maho::ECVarFlags::ReadOnly))
		{
			return false;
		}
		std::lock_guard Lock(Mutex);
		AssignIntLocked(Value);
		return true;
	}

	bool SetFloat(float Value) override
	{
		if (Maho::HasCVarFlag(Flags, Maho::ECVarFlags::ReadOnly))
		{
			return false;
		}
		std::lock_guard Lock(Mutex);
		AssignFloatLocked(Value);
		return true;
	}

	bool SetBool(bool Value) override
	{
		if (Maho::HasCVarFlag(Flags, Maho::ECVarFlags::ReadOnly))
		{
			return false;
		}
		std::lock_guard Lock(Mutex);
		AssignBoolLocked(Value);
		return true;
	}

	bool SetString(std::string_view Value) override
	{
		if (Maho::HasCVarFlag(Flags, Maho::ECVarFlags::ReadOnly))
		{
			return false;
		}
		std::lock_guard Lock(Mutex);
		return AssignFromStringLocked(Value);
	}

	/// @brief Applies an initial value from `[ConsoleVariables]` in INI, bypassing `ReadOnly`.
	bool ApplyInitialFromIni(std::string_view Value)
	{
		std::lock_guard Lock(Mutex);
		return AssignFromStringLocked(Value);
	}

private:
	void AssignIntLocked(int Value)
	{
		IntValue    = Value;
		FloatValue  = static_cast<float>(Value);
		BoolValue   = (Value != 0);
		StringValue = std::to_string(Value);
	}

	void AssignFloatLocked(float Value)
	{
		FloatValue  = Value;
		IntValue    = static_cast<int>(Value);
		BoolValue   = (Value != 0.0f);
		StringValue = FormatFloat(Value);
	}

	void AssignBoolLocked(bool Value)
	{
		BoolValue   = Value;
		IntValue    = Value ? 1 : 0;
		FloatValue  = Value ? 1.0f : 0.0f;
		StringValue = Value ? "true" : "false";
	}

	bool AssignFromStringLocked(std::string_view Value)
	{
		switch (Type)
		{
		case Maho::ECVarType::Int:
		{
			int Parsed = 0;
			if (!TryParseInt(Value, Parsed))
			{
				return false;
			}
			AssignIntLocked(Parsed);
			return true;
		}
		case Maho::ECVarType::Float:
		{
			float Parsed = 0.0f;
			if (!TryParseFloat(Value, Parsed))
			{
				return false;
			}
			AssignFloatLocked(Parsed);
			return true;
		}
		case Maho::ECVarType::Bool:
		{
			bool Parsed = false;
			if (!TryParseBool(Value, Parsed))
			{
				return false;
			}
			AssignBoolLocked(Parsed);
			return true;
		}
		case Maho::ECVarType::String:
		{
			StringValue.assign(Value.data(), Value.size());
			int ParsedInt = 0;
			if (TryParseInt(Value, ParsedInt))
			{
				IntValue = ParsedInt;
			}
			float ParsedFloat = 0.0f;
			if (TryParseFloat(Value, ParsedFloat))
			{
				FloatValue = ParsedFloat;
			}
			bool ParsedBool = false;
			if (TryParseBool(Value, ParsedBool))
			{
				BoolValue = ParsedBool;
			}
			return true;
		}
		}
		return false;
	}

	std::string       Name;
	std::string       Description;
	Maho::ECVarType   Type;
	Maho::ECVarFlags  Flags;

	mutable std::mutex Mutex;
	int                IntValue    = 0;
	float              FloatValue  = 0.0f;
	bool               BoolValue   = false;
	std::string        StringValue;
};

class FConfigModule final
	: public Maho::IModule
	, public Maho::IConfig
	, public Maho::ICVarRegistry
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		{
			std::lock_guard Lock(Mutex);
			Sections.clear();
			CVars.clear();
		}

		// Load default engine config if available (missing file is not an error).
		if (Maho::IPaths* Paths = Maho::GetPaths())
		{
			std::error_code ErrorCode;
			const std::filesystem::path PrimaryPath = Paths->Resolve("Config/DefaultEngine.ini");
			if (!PrimaryPath.empty() && std::filesystem::exists(PrimaryPath, ErrorCode) && !ErrorCode)
			{
				(void)LoadFile(PrimaryPath);
			}
			else
			{
				ErrorCode.clear();
				const std::filesystem::path FallbackPath = Paths->Resolve("Project/Config/DefaultEngine.ini");
				if (!FallbackPath.empty() && std::filesystem::exists(FallbackPath, ErrorCode) && !ErrorCode)
				{
					(void)LoadFile(FallbackPath);
				}
			}
		}

		// Core frame-in-flight depth CVar (read-only at runtime, Shipping-enabled, INI-overridable).
		(void)RegisterInt(
			"r.FramesInFlight",
			2,
			"Number of frames allowed in flight concurrently.",
			Maho::ECVarFlags::ReadOnly | Maho::ECVarFlags::Shipping);

		if (!Context.Services.Register<Maho::IConfig>(this))
		{
			return false;
		}
		if (!Context.Services.Register<Maho::ICVarRegistry>(this))
		{
			Context.Services.Unregister<Maho::IConfig>(this);
			return false;
		}
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::ICVarRegistry>(this);
		Context.Services.Unregister<Maho::IConfig>(this);
		std::lock_guard Lock(Mutex);
		CVars.clear();
		Sections.clear();
	}

	// ---- IConfig ----------------------------------------------------------------

	bool LoadFile(const std::filesystem::path& FilePath) override
	{
		// A `'/'`-rooted `.ini` with a VFS installed is read straight out of the mount table, so a
		// packaged configuration (`/Bundle/Config/game.ini` inside a `.mpak`) needs zero extraction.
		// Without `VFS.dll` the very same path keeps the legacy physical behaviour below.
		const std::u8string Utf8Path = FilePath.u8string();
		const std::string   Requested(reinterpret_cast<const char*>(Utf8Path.data()), Utf8Path.size());
		if (!Requested.empty() && Requested.front() == '/' && Requested.find("://") == std::string::npos)
		{
			if (Maho::IVirtualFileSystem* Vfs = Maho::GetVFS())
			{
				std::string VirtualText;
				if (!Vfs->ReadTextFile(Requested, VirtualText))
				{
					return false;
				}
				LoadText(VirtualText);
				return true;
			}
		}

		std::ifstream File(FilePath, std::ios::binary);
		if (!File.is_open())
		{
			return false;
		}
		std::ostringstream Buffer;
		Buffer << File.rdbuf();
		if (File.bad())
		{
			return false;
		}
		LoadText(Buffer.str());
		return true;
	}

	void LoadText(std::string_view IniText) override
	{
		std::lock_guard Lock(Mutex);
		ParseIniLocked(IniText);
		ApplyIniConsoleVariablesLocked();
	}

	bool HasKey(std::string_view Section, std::string_view Key) const override
	{
		std::lock_guard Lock(Mutex);
		const auto SecIt = Sections.find(Section);
		if (SecIt == Sections.end())
		{
			return false;
		}
		return SecIt->second.find(Key) != SecIt->second.end();
	}

	std::string GetString(std::string_view Section, std::string_view Key,
		std::string_view Default) const override
	{
		std::lock_guard Lock(Mutex);
		const std::string* Value = FindValueLocked(Section, Key);
		return (Value != nullptr) ? *Value : std::string(Default);
	}

	int GetInt(std::string_view Section, std::string_view Key, int Default) const override
	{
		std::lock_guard Lock(Mutex);
		const std::string* Value = FindValueLocked(Section, Key);
		if (Value == nullptr)
		{
			return Default;
		}
		int Parsed = Default;
		return TryParseInt(*Value, Parsed) ? Parsed : Default;
	}

	float GetFloat(std::string_view Section, std::string_view Key, float Default) const override
	{
		std::lock_guard Lock(Mutex);
		const std::string* Value = FindValueLocked(Section, Key);
		if (Value == nullptr)
		{
			return Default;
		}
		float Parsed = Default;
		return TryParseFloat(*Value, Parsed) ? Parsed : Default;
	}

	bool GetBool(std::string_view Section, std::string_view Key, bool Default) const override
	{
		std::lock_guard Lock(Mutex);
		const std::string* Value = FindValueLocked(Section, Key);
		if (Value == nullptr)
		{
			return Default;
		}
		bool Parsed = Default;
		return TryParseBool(*Value, Parsed) ? Parsed : Default;
	}

	void SetString(std::string_view Section, std::string_view Key, std::string_view Value) override
	{
		std::lock_guard Lock(Mutex);
		auto& EntryMap = FindOrCreateSectionLocked(Section);
		SetKeyValueLocked(EntryMap, Key, Value);

		if (Section == "ConsoleVariables")
		{
			const auto VarIt = CVars.find(Key);
			if (VarIt != CVars.end() && VarIt->second)
			{
				(void)VarIt->second->ApplyInitialFromIni(Value);
			}
		}
	}

	// ---- ICVarRegistry ----------------------------------------------------------

	Maho::IConsoleVariable* RegisterInt(std::string_view Name, int DefaultValue,
		std::string_view Description, Maho::ECVarFlags Flags) override
	{
		return RegisterInternal(
			Name,
			Description,
			Maho::ECVarType::Int,
			Flags,
			DefaultValue,
			static_cast<float>(DefaultValue),
			DefaultValue != 0,
			std::to_string(DefaultValue));
	}

	Maho::IConsoleVariable* RegisterFloat(std::string_view Name, float DefaultValue,
		std::string_view Description, Maho::ECVarFlags Flags) override
	{
		return RegisterInternal(
			Name,
			Description,
			Maho::ECVarType::Float,
			Flags,
			static_cast<int>(DefaultValue),
			DefaultValue,
			DefaultValue != 0.0f,
			FormatFloat(DefaultValue));
	}

	Maho::IConsoleVariable* RegisterBool(std::string_view Name, bool DefaultValue,
		std::string_view Description, Maho::ECVarFlags Flags) override
	{
		return RegisterInternal(
			Name,
			Description,
			Maho::ECVarType::Bool,
			Flags,
			DefaultValue ? 1 : 0,
			DefaultValue ? 1.0f : 0.0f,
			DefaultValue,
			DefaultValue ? "true" : "false");
	}

	Maho::IConsoleVariable* RegisterString(std::string_view Name, std::string_view DefaultValue,
		std::string_view Description, Maho::ECVarFlags Flags) override
	{
		int ParsedInt = 0;
		(void)TryParseInt(DefaultValue, ParsedInt);
		float ParsedFloat = 0.0f;
		(void)TryParseFloat(DefaultValue, ParsedFloat);
		bool ParsedBool = false;
		(void)TryParseBool(DefaultValue, ParsedBool);

		return RegisterInternal(
			Name,
			Description,
			Maho::ECVarType::String,
			Flags,
			ParsedInt,
			ParsedFloat,
			ParsedBool,
			std::string(DefaultValue));
	}

	Maho::IConsoleVariable* Find(std::string_view Name) const override
	{
		std::lock_guard Lock(Mutex);
		const auto It = CVars.find(Name);
		return (It != CVars.end()) ? It->second.get() : nullptr;
	}

	std::vector<std::string> ListNames() const override
	{
		std::lock_guard Lock(Mutex);
		std::vector<std::string> Names;
		Names.reserve(CVars.size());
		for (const auto& [Name, Var] : CVars)
		{
			Names.push_back(Name);
		}
		std::sort(Names.begin(), Names.end());
		return Names;
	}

private:
	using FKeyMap = std::unordered_map<
		std::string,
		std::string,
		FTransparentStringHash,
		FTransparentStringEqual>;

	using FSectionMap = std::unordered_map<
		std::string,
		FKeyMap,
		FTransparentStringHash,
		FTransparentStringEqual>;

	using FCVarMap = std::unordered_map<
		std::string,
		std::unique_ptr<FConsoleVariable>,
		FTransparentStringHash,
		FTransparentStringEqual>;

	FKeyMap& FindOrCreateSectionLocked(std::string_view Section)
	{
		const auto It = Sections.find(Section);
		if (It != Sections.end())
		{
			return It->second;
		}
		auto [InsertedIt, bInserted] = Sections.emplace(std::string(Section), FKeyMap{});
		(void)bInserted;
		return InsertedIt->second;
	}

	static void SetKeyValueLocked(FKeyMap& Map, std::string_view Key, std::string_view Value)
	{
		const auto It = Map.find(Key);
		if (It != Map.end())
		{
			It->second.assign(Value.data(), Value.size());
		}
		else
		{
			Map.emplace(std::string(Key), std::string(Value));
		}
	}

	const std::string* FindValueLocked(std::string_view Section, std::string_view Key) const
	{
		const auto SecIt = Sections.find(Section);
		if (SecIt == Sections.end())
		{
			return nullptr;
		}
		const auto KeyIt = SecIt->second.find(Key);
		return (KeyIt != SecIt->second.end()) ? &KeyIt->second : nullptr;
	}

	void ParseIniLocked(std::string_view IniText)
	{
		// Strip UTF-8 BOM if present.
		if (IniText.size() >= 3
			&& static_cast<unsigned char>(IniText[0]) == 0xEF
			&& static_cast<unsigned char>(IniText[1]) == 0xBB
			&& static_cast<unsigned char>(IniText[2]) == 0xBF)
		{
			IniText.remove_prefix(3);
		}

		std::string CurrentSection;
		std::size_t Pos = 0;

		while (Pos <= IniText.size())
		{
			const std::size_t NextNewline = IniText.find('\n', Pos);
			std::string_view Line = (NextNewline == std::string_view::npos)
				? IniText.substr(Pos)
				: IniText.substr(Pos, NextNewline - Pos);

			if (!Line.empty() && Line.back() == '\r')
			{
				Line.remove_suffix(1);
			}

			const std::string_view Trimmed = TrimView(Line);
			if (!Trimmed.empty() && Trimmed.front() != ';' && Trimmed.front() != '#')
			{
				if (Trimmed.front() == '[')
				{
					const std::size_t CloseBracket = Trimmed.find(']');
					if (CloseBracket != std::string_view::npos)
					{
						CurrentSection = std::string(TrimView(Trimmed.substr(1, CloseBracket - 1)));
					}
				}
				else
				{
					const std::size_t EqualPos = Trimmed.find('=');
					if (EqualPos != std::string_view::npos)
					{
						const std::string_view Key = TrimView(Trimmed.substr(0, EqualPos));
						std::string_view Value     = StripInlineComment(Trimmed.substr(EqualPos + 1));
						if (Value.size() >= 2 && Value.front() == '"' && Value.back() == '"')
						{
							Value = Value.substr(1, Value.size() - 2);
						}
						if (!Key.empty())
						{
							auto& SectionEntries = FindOrCreateSectionLocked(CurrentSection);
							SetKeyValueLocked(SectionEntries, Key, Value);
						}
					}
				}
			}

			if (NextNewline == std::string_view::npos)
			{
				break;
			}
			Pos = NextNewline + 1;
		}
	}

	void ApplyIniConsoleVariablesLocked()
	{
		const auto SecIt = Sections.find("ConsoleVariables");
		if (SecIt == Sections.end())
		{
			return;
		}
		for (const auto& [Name, Value] : SecIt->second)
		{
			const auto VarIt = CVars.find(Name);
			if (VarIt != CVars.end() && VarIt->second)
			{
				(void)VarIt->second->ApplyInitialFromIni(Value);
			}
		}
	}

	Maho::IConsoleVariable* RegisterInternal(std::string_view Name, std::string_view Description,
		Maho::ECVarType Type, Maho::ECVarFlags Flags, int DefaultInt, float DefaultFloat,
		bool DefaultBool, std::string DefaultString)
	{
		if (Name.empty())
		{
			return nullptr;
		}

#if defined(MAHO_BUILD_SHIPPING) && MAHO_BUILD_SHIPPING
		if (!Maho::HasCVarFlag(Flags, Maho::ECVarFlags::Shipping))
		{
			return nullptr;
		}
#endif

		std::lock_guard Lock(Mutex);
		const auto ExistingIt = CVars.find(Name);
		if (ExistingIt != CVars.end())
		{
			return ExistingIt->second.get();
		}

		auto Variable = std::make_unique<FConsoleVariable>(
			std::string(Name),
			std::string(Description),
			Type,
			Flags,
			DefaultInt,
			DefaultFloat,
			DefaultBool,
			std::move(DefaultString));

		// Lazily apply any `[ConsoleVariables]` override from INI, including for ReadOnly CVars.
		if (const std::string* IniValue = FindValueLocked("ConsoleVariables", Name))
		{
			(void)Variable->ApplyInitialFromIni(*IniValue);
		}

		FConsoleVariable* RawPtr = Variable.get();
		CVars.emplace(std::string(Name), std::move(Variable));
		return RawPtr;
	}

	mutable std::mutex Mutex;
	FSectionMap        Sections;
	FCVarMap           CVars;
};

const char* const KConfigDependencies[] = { "Paths", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FConfigModule, "Config", KConfigDependencies)
