/// @file
/// @brief `LuaScript.dll` — the Lua 5.4.7 + sol2 language backend for `IScriptLanguage`.
///
/// This is the ONLY translation unit in Maho that includes `<lua.h>` / `<sol/sol.hpp>`, and the Lua
/// sources are compiled into a PRIVATE static library (`lua`) linked only into this DLL, so neither the
/// headers nor a `.lib` ever leak to `Script.dll`, to a project plugin or to a sample.
///
/// Design points that are load-bearing (each one is a real bug avoided):
///   - **UTF-8 paths.** `sol::state::safe_script_file` funnels the path through `fopen`, which on MSVC
///     interprets a narrow path in the ANSI code page -- a workspace under `...\中文目录\...` then simply
///     fails to open. Every file is therefore read into a byte buffer through
///     `std::filesystem::path(char8_t...)` (wide `CreateFile` underneath) and executed with
///     `safe_script(bytes, chunkname)`, so a Chinese path works like any other.
///   - **`require` obeys the same path rules.** `package.path` alone is not enough: Lua's own file
///     searcher opens `?.lua` through `fopen`, i.e. the ANSI code page (a CJK directory fails there) and
///     the OS filesystem (a module mounted in the VFS / a `.mpak` is invisible there). `Initialize`
///     therefore INSERTS a custom searcher at `package.searchers[2]` -- after `preload`, before the
///     default file searcher -- which resolves `a.b.c` to `a/b/c.lua` and `a/b/c/init.lua` through the
///     very same `ReadScriptSource` the module loader uses (VFS first for a `'/'`-rooted root, UTF-8
///     `PathFromUtf8` otherwise) and hands the compiled chunk straight back to `require`.
///   - **Slot table, not `new sol::object`.** `LoadModule`/`ReloadModule` keep their value in a
///     generational slot (`FScriptHandle{Index, Generation}`); releasing a slot bumps the generation, so
///     a stale handle is rejected instead of dereferencing recycled memory, and no module ever `delete`s
///     another module's object.
///   - **Sandboxed libraries.** Only `base/package/coroutine/string/table/math/utf8` are opened:
///     `os`/`io`/`debug` stay closed so a script cannot `os.execute` its way out, and `print` is
///     redirected into `MAHO_LOG_INFO("Lua", ...)` so script output lands in the engine log.
///   - **No exception escapes.** Every entry point goes through `safe_script` /
///     `sol::protected_function` with `sol::script_pass_on_error` and reports `ErrorMessage` verbatim.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Script/IScript.h>
#include <VFS/IVFS.h>

#if defined(_MSC_VER)
#	pragma warning(push, 0) // sol2 is third-party: its /W4 noise must never reach the engine's 0-warning bar
#endif
#define SOL_ALL_SAFETIES_ON 1
#include <sol/sol.hpp>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

namespace fs = std::filesystem;

/// @brief Builds a `std::filesystem::path` from UTF-8 bytes (never from the ANSI code page).
[[nodiscard]] fs::path PathFromUtf8(std::string_view Utf8)
{
	const std::u8string Bytes(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size());
	return fs::path(Bytes);
}

/// @brief Converts a path back into UTF-8 bytes (for `package.path`, logs and error messages).
[[nodiscard]] std::string PathToUtf8(const fs::path& Path)
{
	const std::u8string Bytes = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
}

/// @brief Reads a whole file into `OutBytes` through the wide-character path overload.
[[nodiscard]] bool ReadFileBytes(const fs::path& Path, std::string& OutBytes)
{
	std::ifstream Stream(Path, std::ios::binary);
	if (!Stream)
	{
		return false;
	}
	OutBytes.assign(std::istreambuf_iterator<char>(Stream), std::istreambuf_iterator<char>());
	return !Stream.bad();
}

[[nodiscard]] std::string MakeBindingKey(std::string_view ModuleName, std::string_view FunctionName)
{
	std::string Key;
	Key.reserve(ModuleName.size() + FunctionName.size() + 1u);
	Key.append(ModuleName);
	Key.push_back('\x1F');
	Key.append(FunctionName);
	return Key;
}

/// @brief Converts one Lua value (by absolute stack index) into the language-agnostic value ABI.
[[nodiscard]] Maho::FScriptValue FromLua(lua_State* Lua, int Index)
{
	switch (lua_type(Lua, Index))
	{
	case LUA_TBOOLEAN:
		return Maho::FScriptValue::MakeBool(lua_toboolean(Lua, Index) != 0);
	case LUA_TNUMBER:
		if (lua_isinteger(Lua, Index) != 0)
		{
			return Maho::FScriptValue::MakeInt(static_cast<std::int64_t>(lua_tointeger(Lua, Index)));
		}
		return Maho::FScriptValue::MakeDouble(static_cast<double>(lua_tonumber(Lua, Index)));
	case LUA_TSTRING:
	{
		std::size_t Length = 0;
		const char* Text   = lua_tolstring(Lua, Index, &Length);
		return Maho::FScriptValue::MakeString(Text != nullptr ? std::string_view(Text, Length) : std::string_view{});
	}
	default:
		return Maho::FScriptValue::MakeNil();
	}
}

/// @brief Converts one `FScriptValue` into a Lua value sol2 can hand back to the VM.
[[nodiscard]] sol::object ToLua(sol::state_view Lua, const Maho::FScriptValue& Value)
{
	switch (Value.Type)
	{
	case Maho::EScriptValueType::Bool:
		return sol::make_object(Lua, Value.BoolValue);
	case Maho::EScriptValueType::Int64:
		return sol::make_object(Lua, static_cast<lua_Integer>(Value.IntValue));
	case Maho::EScriptValueType::Double:
		return sol::make_object(Lua, Value.DoubleValue);
	case Maho::EScriptValueType::String:
		return sol::make_object(Lua, Value.StringValue);
	case Maho::EScriptValueType::Nil:
	default:
		// A default-constructed `sol::object` is a state-less nil reference: pushing it emits Lua `nil`.
		// (Building it through `make_object` would push a registry reference we do not need.)
		return sol::object{};
	}
}

/// @brief One generational module slot (the storage behind `FScriptHandle`).
struct FModuleSlot
{
	sol::object   Object;
	std::uint32_t Generation = 1;
	bool          bUsed      = false;
};

/// @brief One native binding owned by this backend (mirror of the service's cache entry).
struct FNativeBinding
{
	std::string            ModuleName;
	std::string            FunctionName;
	Maho::FScriptNativeFn  Function;
};

/// @brief Everything that must not outlive the `lua_State`.
///
/// Member order is load-bearing: `Lua` is declared FIRST, so it is destroyed LAST -- the slot objects
/// and native bindings release their Lua registry references while the state is still alive.
struct FImpl
{
	sol::state                                      Lua;

	/// @brief The environment of the CURRENT ENTRY SCRIPT (`ExecuteFile`), or an invalid environment
	///        before the first one / after `ShutdownVm`.
	///
	/// WHY AN ENTRY SCRIPT GETS ITS OWN ENVIRONMENT (R0: this must hold for any project, not for one run).
	/// `ExecuteFile` loads the game's MAIN script, and a main script is not a `require` module: its
	/// top-level `function OnTick() ... end` is the host's callback table, not a library. If those
	/// definitions went into the ONE global table, loading a second entry script into the same process
	/// would inherit the first one's `OnTick` / `OnStart` -- the exact defect that makes "which script is
	/// running" unanswerable, and that silently turns an ABSENT optional callback into a stale one.
	///
	/// So each entry script runs in a fresh table whose `__index` chain is the shared global table:
	///   - the script reads `World` / `Log` / `require` / every other native module as before;
	///   - its OWN definitions live in its own environment, so a later entry script starts clean;
	///   - `ExecuteString` / `CallGlobal` resolve against this environment FIRST, which is what makes
	///     `type(OnStart)` and `CallGlobal("OnStart")` answer about the script that is actually loaded.
	///
	/// A project that spans several files shares code through `require` (the Lua module system), not
	/// through global side effects -- which is the only spelling that survives a reload.
	sol::environment                                 EntryEnv{};

	std::vector<FModuleSlot>                        Slots;
	std::vector<std::uint32_t>                      FreeSlots;
	std::unordered_map<std::string, FNativeBinding> Bindings;
};

class FLuaScriptModule final
	: public Maho::IModule
	, public Maho::IScriptLanguage
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override
	{
		(void)Context;
		Maho::IScriptService* Service = Maho::GetScriptService();
		if (Service == nullptr)
		{
			// `Script` is a declared dependency, so this only happens when the module was loaded by hand.
			MAHO_LOG_ERROR("LuaScript", "Script service is absent; LuaScript.dll cannot start");
			return false;
		}
		if (!Service->RegisterLanguage(this))
		{
			MAHO_LOG_ERROR("LuaScript", "language backend 'Lua' failed to register");
			return false;
		}
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		(void)Context;
		// Unregister FIRST: the service must never be able to reach a backend that is tearing down.
		if (Maho::IScriptService* Service = Maho::GetScriptService())
		{
			(void)Service->UnregisterLanguage(this);
		}
		ShutdownVm();
	}

	// ── IScriptLanguage: identity / lifecycle ────────────────────────────────────────────────
	[[nodiscard]] std::string_view GetName() const override { return "Lua"; }

	bool Initialize(std::string_view InScriptsDirectory) override
	{
		if (Impl != nullptr)
		{
			return true;
		}

		ScriptsDirectory = InScriptsDirectory.empty() ? std::string("Scripts") : std::string(InScriptsDirectory);

		Impl = std::make_unique<FImpl>();
		Impl->Lua.open_libraries(
			sol::lib::base,
			sol::lib::package,
			sol::lib::coroutine,
			sol::lib::string,
			sol::lib::table,
			sol::lib::math,
			sol::lib::utf8); // deliberately NOT os / io / debug: the sandbox stays a sandbox

		InstallPrintRedirect();

		// `require` must resolve relative module names against the SAME directory `LoadModule` uses.
		// Paths go in as UTF-8 text (Lua is byte-oriented), so a workspace under a Chinese path works.
		const fs::path Root      = PathFromUtf8(ScriptsDirectory);
		const std::string Pattern = PathToUtf8(Root / "?.lua");
		const std::string PatternInit = PathToUtf8(Root / "?" / "init.lua");
		Impl->Lua["package"]["path"] = Pattern + ";" + PatternInit;

		// No directory is created here on purpose: a backend must not litter the working directory of
		// every process that installs it. A caller that loads by RELATIVE path owns the directory (the
		// Sandbox / editor tests create their own `Saved/...` trees before writing a `.lua` file).

		// Lua's own file searcher can serve neither a CJK directory (it uses `fopen`, i.e. the ANSI code
		// page) nor a VFS / `.mpak` mount at all, so `require` gets a searcher that goes through the very
		// same `ReadScriptSource` `LoadModule` uses. Inserted AFTER `preload`, BEFORE the file searcher.
		InstallPackageSearcher();

		bInitialized = true;

		// Bind whatever was registered while no VM existed (the service may have replayed before us).
		RebindAllNatives();

		MAHO_LOG_INFO("LuaScript", "Lua 5.4 backend initialized (scripts='{}', sandbox libs: "
			"base/package/coroutine/string/table/math/utf8)", ScriptsDirectory);
		return true;
	}

	void Shutdown() override
	{
		ShutdownVm();
	}

	[[nodiscard]] bool IsInitialized() const override { return bInitialized; }

	// ── IScriptLanguage: execution ───────────────────────────────────────────────────────────
	Maho::FScriptCallResult ExecuteString(std::string_view Code, std::string_view ChunkName) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}

		const std::string Name = ChunkName.empty() ? std::string("maho_chunk") : std::string(ChunkName);
		// A string runs in the CURRENT entry script's environment (when one is loaded), so a probe like
		// `return type(OnStart)` asks about the script the host is driving -- see `FImpl::EntryEnv`.
		sol::protected_function_result Result = Impl->EntryEnv.valid()
			? Impl->Lua.safe_script(Code, Impl->EntryEnv, sol::script_pass_on_error, Name)
			: Impl->Lua.safe_script(Code, sol::script_pass_on_error, Name);
		return ResultToCallResult(Result, Name);
	}

	Maho::FScriptCallResult ExecuteFile(std::string_view VirtualOrPhysicalPath) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}

		std::string Chunk;
		std::string Source;
		if (!ReadScriptSource(VirtualOrPhysicalPath, Chunk, Source))
		{
			return Maho::FScriptCallResult::Failure("cannot read script file '" + Chunk + "'");
		}

		// A new entry script: a NEW environment (`__index` = the shared global table), so nothing the
		// previous entry script defined survives -- see the note on `FImpl::EntryEnv`.
		Impl->EntryEnv = MakeEntryEnvironment();
		sol::protected_function_result Result =
			Impl->Lua.safe_script(Source, Impl->EntryEnv, sol::script_pass_on_error, Chunk);
		if (!Result.valid())
		{
			// A file that failed to load defines nothing worth keeping: dropping the half-built
			// environment keeps `CallGlobal` honest ("nothing is callable under that name") instead of
			// answering from a chunk that stopped in the middle.
			Impl->EntryEnv = sol::environment{};
		}
		return ResultToCallResult(Result, Chunk);
	}

	Maho::FScriptHandle LoadModule(std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			SetError(OutError, "Lua backend is not initialized");
			return {};
		}

		std::string Chunk;
		std::string Source;
		if (!ReadScriptSource(VirtualOrPhysicalPath, Chunk, Source))
		{
			SetError(OutError, "cannot read script module '" + Chunk + "'");
			return {};
		}
		return ExecuteModuleSource(Source, Chunk, OutError);
	}

	Maho::FScriptHandle LoadModuleFromString(std::string_view Code, std::string_view ChunkName,
		std::string* OutError = nullptr) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			SetError(OutError, "Lua backend is not initialized");
			return {};
		}
		const std::string Name = ChunkName.empty() ? std::string("maho_module") : std::string(ChunkName);
		return ExecuteModuleSource(std::string(Code), Name, OutError);
	}

	bool ReloadModule(Maho::FScriptHandle Handle, std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			SetError(OutError, "Lua backend is not initialized");
			return false;
		}
		FModuleSlot* Slot = ResolveSlot(Handle);
		if (Slot == nullptr)
		{
			SetError(OutError, "ReloadModule: stale script handle");
			return false;
		}

		std::string Chunk;
		std::string Source;
		if (!ReadScriptSource(VirtualOrPhysicalPath, Chunk, Source))
		{
			SetError(OutError, "cannot read script module '" + Chunk + "'");
			return false;
		}

		sol::protected_function_result Result =
			Impl->Lua.safe_script(Source, sol::script_pass_on_error, Chunk);
		if (!Result.valid())
		{
			const sol::error Error = Result;
			SetError(OutError, Error.what());
			MAHO_LOG_ERROR("LuaScript", "ReloadModule('{}') failed: {}", Chunk, Error.what());
			return false;
		}
		if (Result.return_count() <= 0)
		{
			SetError(OutError, "script module '" + Chunk + "' returned no value");
			return false;
		}

		// IN-PLACE reload: the slot keeps its Index/Generation, so every outstanding `FScriptHandle`
		// keeps pointing at the same logical module while the code behind it is the new one.
		Slot->Object = Result.get<sol::object>();
		MAHO_LOG_INFO("LuaScript", "module hot-reloaded in place: '{}'", Chunk);
		return true;
	}

	bool ReleaseModule(Maho::FScriptHandle Handle) override
	{
		FModuleSlot* Slot = ResolveSlot(Handle);
		if (Slot == nullptr || Impl == nullptr)
		{
			return false;
		}
		Slot->Object = sol::object{};
		Slot->bUsed  = false;
		Slot->Generation += 1u; // invalidates every handle ever issued for this slot
		Impl->FreeSlots.push_back(Handle.Index);
		return true;
	}

	Maho::FScriptCallResult CallGlobal(std::string_view FunctionName,
		std::span<const Maho::FScriptValue> Args = {}) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}

		const std::string  Name = std::string(FunctionName);
		// Resolve against the CURRENT entry script's environment first (it inherits the global table, so
		// every native module is still reachable), then report an ABSENT function the way the VM itself
		// would: "attempt to call a nil value". That wording is the host's only signal for "an optional
		// callback is not defined", so it is deliberately the VM's vocabulary rather than a private one.
		sol::object Entry = sol::lua_nil;
		if (Impl->EntryEnv.valid())
		{
			Entry = Impl->EntryEnv[Name];
		}
		if (Entry.get_type() == sol::type::nil || Entry.get_type() == sol::type::none)
		{
			Entry = Impl->Lua[Name];
		}
		if (Entry.get_type() != sol::type::function)
		{
			const std::string ActualType = (Entry.get_type() == sol::type::nil
					|| Entry.get_type() == sol::type::none)
				? std::string("nil")
				: std::string(sol::type_name(Impl->Lua, Entry.get_type()));
			return Maho::FScriptCallResult::Failure(
				"attempt to call a " + ActualType + " value (global '" + Name + "'; it is not a function)");
		}

		sol::protected_function Function = Entry.as<sol::protected_function>();
		const std::vector<sol::object> ArgObjects = MakeArguments(Args);
		sol::protected_function_result Result    = Function(sol::as_args(ArgObjects));
		return ResultToCallResult(Result, Name);
	}

	Maho::FScriptCallResult CallMethod(Maho::FScriptHandle Handle, std::string_view MethodName,
		std::span<const Maho::FScriptValue> Args = {}) override
	{
		if (!bInitialized || Impl == nullptr)
		{
			return Maho::FScriptCallResult::Failure("Lua backend is not initialized");
		}
		FModuleSlot* Slot = ResolveSlot(Handle);
		if (Slot == nullptr)
		{
			return Maho::FScriptCallResult::Failure("CallMethod: stale script handle");
		}

		const std::string Name = std::string(MethodName);
		if (Slot->Object.get_type() != sol::type::table)
		{
			return Maho::FScriptCallResult::Failure("CallMethod: the module value is not a table");
		}

		sol::table         Table = Slot->Object.as<sol::table>();
		const sol::object  Entry = Table[Name];
		if (Entry.get_type() != sol::type::function)
		{
			return Maho::FScriptCallResult::Failure("method '" + Name + "' is not defined on the module");
		}

		sol::protected_function Function = Entry.as<sol::protected_function>();

		// Lua's colon convention: `Table:Method(Args...)` passes the table as the first argument (self),
		// which is what `function M:OnUpdate(Dt)` expects -- so a script never special-cases its driver.
		std::vector<sol::object> ArgObjects;
		ArgObjects.reserve(Args.size());
		for (const Maho::FScriptValue& Value : Args)
		{
			ArgObjects.push_back(ToLua(Impl->Lua, Value));
		}

		sol::protected_function_result Result = Function(Table, sol::as_args(ArgObjects));
		return ResultToCallResult(Result, Name);
	}

	// ── IScriptLanguage: native bindings ────────────────────────────────────────────────────
	bool RegisterNativeFunction(std::string_view ModuleName, std::string_view FunctionName,
		Maho::FScriptNativeFn Fn) override
	{
		if (FunctionName.empty() || !Fn)
		{
			return false;
		}

		FNativeBinding Binding;
		Binding.ModuleName   = std::string(ModuleName);
		Binding.FunctionName = std::string(FunctionName);
		Binding.Function     = std::move(Fn);

		if (Impl == nullptr)
		{
			// No VM yet: remember it, `Initialize` binds everything through `RebindAllNatives`.
			PendingBindings[MakeBindingKey(ModuleName, FunctionName)] = std::move(Binding);
			return false;
		}

		const std::string Key = MakeBindingKey(Binding.ModuleName, Binding.FunctionName);
		Impl->Bindings.insert_or_assign(Key, std::move(Binding));
		PublishBinding(Key, Impl->Bindings[Key]);
		return true;
	}

	void UnregisterNativeModule(std::string_view ModuleName) override
	{
		for (auto It = PendingBindings.begin(); It != PendingBindings.end();)
		{
			It = (It->second.ModuleName == ModuleName) ? PendingBindings.erase(It) : std::next(It);
		}

		if (Impl == nullptr)
		{
			return;
		}

		for (auto It = Impl->Bindings.begin(); It != Impl->Bindings.end();)
		{
			if (It->second.ModuleName != ModuleName)
			{
				++It;
				continue;
			}
			if (!ModuleName.empty())
			{
				// Drop the individual field, then the (now empty) table itself so nothing half-baked
				// stays reachable from a script after its owner plugin was uninstalled.
				const sol::object Existing = Impl->Lua[std::string(ModuleName)];
				if (Existing.get_type() == sol::type::table)
				{
					sol::table Table = Existing.as<sol::table>();
					Table[std::string(It->second.FunctionName)] = sol::lua_nil;
				}
			}
			else
			{
				Impl->Lua[std::string(It->second.FunctionName)] = sol::lua_nil;
			}
			It = Impl->Bindings.erase(It);
		}

		if (!ModuleName.empty())
		{
			const sol::object Existing = Impl->Lua[std::string(ModuleName)];
			if (Existing.get_type() == sol::type::table && Existing.as<sol::table>().size() == 0u)
			{
				Impl->Lua[std::string(ModuleName)] = sol::lua_nil;
			}
		}
	}

	void CollectGarbage() override
	{
		if (Impl != nullptr)
		{
			Impl->Lua.collect_garbage();
		}
	}

	[[nodiscard]] std::size_t GetLoadedModuleCount() const override
	{
		if (Impl == nullptr)
		{
			return 0;
		}
		std::size_t Count = 0;
		for (const FModuleSlot& Slot : Impl->Slots)
		{
			Count += Slot.bUsed ? 1u : 0u;
		}
		return Count;
	}

private:
	// ── `require` module searcher (VFS / UTF-8) ───────────────────────────────────────────────
	/// @brief `package.searchers[2]`: resolves `a.b.c` against `ScriptsDirectory` through the VFS / UTF-8
	///        reader, so a module inside a `.mpak` or under `...\中文目录\...` is `require`-able.
	/// @note Lua's searcher contract: return the loader function + its chunk name on success, or ONE
	///       string explaining why this searcher did not find the module (that string is what `require`
	///       prints when no searcher succeeds).
	static int PackageSearcher(lua_State* Lua);

	/// @brief Inserts `PackageSearcher` at `package.searchers[2]`, keeping every built-in searcher
	///        reachable behind it (so a plain `fopen`-able module still loads through Lua's own path).
	void InstallPackageSearcher();

	/// @brief The shared body of the two `Shutdown` entry points (module stage and language verb).
	void ShutdownVm()
	{
		if (Impl == nullptr)
		{
			bInitialized = false;
			return;
		}
		// `FImpl` is destroyed as a whole: its member order releases every `sol::object` / binding
		// reference BEFORE the `lua_State` closes (see the note on `FImpl`).
		Impl.reset();
		bInitialized = false;
	}

	// ── helpers ─────────────────────────────────────────────────────────────────────────────
	/// @brief A fresh entry-script environment whose `__index` chain is the ONE shared global table.
	///
	/// Built explicitly (new table + a metatable holding `__index` at the globals) rather than by copying
	/// the globals: a script must READ `World` / `Log` / `require` through the live table -- a snapshot
	/// would freeze a module that is (re)bound later, which is exactly what `UnbindAll` must not do -- and
	/// must WRITE its own definitions into its own table so the next entry script starts clean.
	/// No `__newindex` is installed: a write inside a script creates the key in its own environment,
	/// which is what "this script's callbacks" means.
	[[nodiscard]] sol::environment MakeEntryEnvironment()
	{
		sol::environment Environment(Impl->Lua, sol::create);
		sol::table       Meta = Impl->Lua.create_table(0, 1);
		Meta[sol::meta_function::index] = Impl->Lua.globals();
		Environment.set(sol::metatable_key, Meta);
		return Environment;
	}

	[[nodiscard]] fs::path ResolvePath(std::string_view VirtualOrPhysicalPath) const
	{
		const fs::path Given = PathFromUtf8(VirtualOrPhysicalPath);
		if (Given.is_absolute() || ScriptsDirectory.empty())
		{
			return Given;
		}
		return PathFromUtf8(ScriptsDirectory) / Given;
	}

	/// @brief Reads one script source: through the VFS for a `'/'`-rooted path when it is installed,
	///        otherwise through the OS at the resolved physical path.
	///
	/// `OutChunk` always names the source (it becomes Lua's chunk name and the error text), even when
	/// the read fails.
	[[nodiscard]] bool ReadScriptSource(std::string_view Requested, std::string& OutChunk,
		std::string& OutSource) const
	{
		OutChunk.assign(Requested);
		OutSource.clear();

		// The VFS is an OPTIONAL capability resolved at call time: without `VFS.dll` (or without a leading
		// '/') the very same string keeps the legacy physical resolution, so every pre-VFS script path --
		// including an absolute one -- behaves exactly as before.
		if (!Requested.empty() && Requested.front() == '/')
		{
			if (Maho::IVirtualFileSystem* Vfs = Maho::GetVFS())
			{
				// No file is written and nothing is extracted: the source comes straight out of the
				// mount table (a `.mpak` entry or a `Memory` store executes exactly like a loose file).
				return Vfs->ReadTextFile(Requested, OutSource);
			}
		}

		const fs::path Resolved = ResolvePath(Requested);
		OutChunk = PathToUtf8(Resolved);
		return ReadFileBytes(Resolved, OutSource);
	}

	static void SetError(std::string* OutError, std::string Message)
	{
		if (OutError != nullptr)
		{
			*OutError = std::move(Message);
		}
	}

	/// @brief Turns a `protected_function_result` into the ABI result (never throws, never asserts).
	[[nodiscard]] Maho::FScriptCallResult ResultToCallResult(sol::protected_function_result& Result,
		std::string_view ChunkName) const
	{
		// `ChunkName` only ever reaches the log, and `MAHO_LOG_ERROR` compiles out in Shipping: the cast
		// keeps the Shipping build at the same 0-warning bar as Debug / Release.
		(void)ChunkName;
		if (!Result.valid())
		{
			const sol::error Error = Result;
			std::string       Text  = Error.what();
			if (Text.empty())
			{
				Text = "unknown Lua error";
			}
			MAHO_LOG_ERROR("LuaScript", "script '{}' failed: {}", ChunkName, Text);
			return Maho::FScriptCallResult::Failure(std::move(Text));
		}
		if (Result.return_count() <= 0)
		{
			return Maho::FScriptCallResult::Success();
		}
		return Maho::FScriptCallResult::Success(FromLua(Impl->Lua.lua_state(), Result.stack_index()));
	}

	[[nodiscard]] std::vector<sol::object> MakeArguments(std::span<const Maho::FScriptValue> Args) const
	{
		std::vector<sol::object> Objects;
		Objects.reserve(Args.size());
		for (const Maho::FScriptValue& Value : Args)
		{
			Objects.push_back(ToLua(Impl->Lua, Value));
		}
		return Objects;
	}

	/// @brief Executes module source and parks its top-level value in a fresh slot.
	[[nodiscard]] Maho::FScriptHandle ExecuteModuleSource(const std::string& Source, const std::string& Chunk,
		std::string* OutError)
	{
		sol::protected_function_result Result =
			Impl->Lua.safe_script(Source, sol::script_pass_on_error, Chunk);
		if (!Result.valid())
		{
			const sol::error Error = Result;
			SetError(OutError, Error.what());
			MAHO_LOG_ERROR("LuaScript", "module '{}' failed: {}", Chunk, Error.what());
			return {};
		}
		if (Result.return_count() <= 0)
		{
			SetError(OutError, "script module '" + Chunk + "' returned no value");
			return {};
		}
		return AcquireSlot(Result.get<sol::object>());
	}

	[[nodiscard]] Maho::FScriptHandle AcquireSlot(sol::object Object)
	{
		std::uint32_t Index = 0;
		if (!Impl->FreeSlots.empty())
		{
			Index = Impl->FreeSlots.back();
			Impl->FreeSlots.pop_back();
		}
		else
		{
			FModuleSlot Slot;
			Impl->Slots.push_back(std::move(Slot));
			Index = static_cast<std::uint32_t>(Impl->Slots.size());
		}

		FModuleSlot& Slot = Impl->Slots[static_cast<std::size_t>(Index - 1u)];
		Slot.Object       = std::move(Object);
		Slot.bUsed        = true;

		Maho::FScriptHandle Handle;
		Handle.Index      = Index;
		Handle.Generation = Slot.Generation;
		return Handle;
	}

	[[nodiscard]] FModuleSlot* ResolveSlot(Maho::FScriptHandle Handle)
	{
		if (Impl == nullptr || Handle.Index == 0)
		{
			return nullptr;
		}
		const std::size_t Index = static_cast<std::size_t>(Handle.Index - 1u);
		if (Index >= Impl->Slots.size())
		{
			return nullptr;
		}
		FModuleSlot& Slot = Impl->Slots[Index];
		if (!Slot.bUsed || Slot.Generation != Handle.Generation)
		{
			return nullptr;
		}
		return &Slot;
	}

	/// @brief Replaces Lua's `print` with the engine log (script output reaches the console / file).
	void InstallPrintRedirect()
	{
		Impl->Lua["print"] = [](sol::variadic_args Args)
		{
			lua_State* Lua      = Args.lua_state();
			const int  Count    = static_cast<int>(Args.size());
			const int  Base     = Args.stack_index();
			std::string Line;
			for (int Offset = 0; Offset < Count; ++Offset)
			{
				std::size_t Length = 0;
				const char* Text   = luaL_tolstring(Lua, Base + Offset, &Length);
				if (Offset != 0)
				{
					Line.push_back('\t');
				}
				if (Text != nullptr)
				{
					Line.append(Text, Length);
				}
				lua_pop(Lua, 1); // luaL_tolstring pushes the string it returned
			}
			MAHO_LOG_INFO("Lua", "{}", Line);
		};
	}

	void RebindAllNatives()
	{
		if (Impl == nullptr)
		{
			return;
		}
		for (auto& Entry : PendingBindings)
		{
			Impl->Bindings.insert_or_assign(Entry.first, std::move(Entry.second));
		}
		PendingBindings.clear();

		for (auto& Entry : Impl->Bindings)
		{
			PublishBinding(Entry.first, Entry.second);
		}
	}

	/// @brief Installs one binding into the live VM (`<Module>.<Function>`, or a global when empty).
	void PublishBinding(const std::string& Key, const FNativeBinding& Binding)
	{
		if (Impl == nullptr)
		{
			return;
		}

		// The closure is keyed by STRING, not by a captured pointer, so re-registering a name simply
		// rebinds it and `UnregisterNativeModule` can neutralise every closure it published.
		auto Caller = [this, Key](sol::variadic_args Args) -> sol::object
		{
			const auto It = Impl->Bindings.find(Key);
			if (It == Impl->Bindings.end() || !It->second.Function)
			{
				return sol::object{};
			}

			lua_State* Lua   = Args.lua_state();
			const int  Count = static_cast<int>(Args.size());
			const int  Base  = Args.stack_index();

			std::vector<Maho::FScriptValue> Values;
			Values.reserve(static_cast<std::size_t>(Count));
			for (int Offset = 0; Offset < Count; ++Offset)
			{
				Values.push_back(FromLua(Lua, Base + Offset));
			}

			Maho::FScriptValue Returned;
			try
			{
				Returned = It->second.Function(std::span<const Maho::FScriptValue>(Values.data(), Values.size()));
			}
			catch (const std::exception& Error)
			{
				// A C++ exception must never unwind through the Lua C stack.
				MAHO_LOG_ERROR("LuaScript", "native function '{}' threw: {}", It->second.FunctionName, Error.what());
				(void)Error; // the log above compiles out in Shipping
				return sol::object{};
			}
			catch (...)
			{
				MAHO_LOG_ERROR("LuaScript", "native function '{}' threw an unknown exception",
					It->second.FunctionName);
				return sol::object{};
			}
			return ToLua(Impl->Lua, Returned);
		};

		if (Binding.ModuleName.empty())
		{
			Impl->Lua[Binding.FunctionName] = Caller;
			return;
		}

		const sol::object Existing = Impl->Lua[Binding.ModuleName];
		sol::table Table = (Existing.get_type() == sol::type::table)
			? Existing.as<sol::table>()
			: Impl->Lua.create_named_table(Binding.ModuleName);
		Table[Binding.FunctionName] = Caller;
	}

	std::string                                      ScriptsDirectory;
	std::unordered_map<std::string, FNativeBinding>  PendingBindings;
	std::unique_ptr<FImpl>                           Impl;
	bool                                             bInitialized = false;
};

// ── `require` module searcher (VFS / UTF-8) ──────────────────────────────────────────────────────
//
// Why a searcher instead of a longer `package.path`: `require`'s built-in file searcher opens its
// candidate with `fopen`, which on Windows decodes a narrow path in the ANSI code page (so
// `...\中文目录\...\a.lua` cannot be opened) and which only ever looks at the OS filesystem (so a module
// mounted in the VFS or stored in a `.mpak` is invisible). This searcher routes the resolution through
// the backend's own `ReadScriptSource`, i.e. the exact code path `ExecuteFile` / `LoadModule` use, so
// `require` and the explicit loader can never disagree about where a script lives.

int FLuaScriptModule::PackageSearcher(lua_State* Lua)
{
	auto*       Self    = static_cast<FLuaScriptModule*>(lua_touserdata(Lua, lua_upvalueindex(1)));
	const char* NameRaw = lua_tostring(Lua, 1);
	if (Self == nullptr || NameRaw == nullptr)
	{
		lua_pushliteral(Lua, "LuaScript: require() needs a string module name");
		return 1;
	}

	const std::string ModuleName(NameRaw);
	if (ModuleName.empty())
	{
		lua_pushliteral(Lua, "LuaScript: an empty module name cannot be resolved");
		return 1;
	}

	// `a.b.c` -> `a/b/c`, so the two candidates are `a/b/c.lua` and `a/b/c/init.lua` (Lua's own rule).
	std::string Relative = ModuleName;
	std::replace(Relative.begin(), Relative.end(), '.', '/');

	// A `'/'`-rooted `ScriptsDirectory` is a VFS mount, so the candidate is joined here and handed to
	// `ReadScriptSource` as a virtual path. Anything else stays RELATIVE and is resolved by that same
	// function against `ScriptsDirectory` through `PathFromUtf8` (wide-character IO -> CJK paths work).
	const bool bVirtualRoot = !Self->ScriptsDirectory.empty() && Self->ScriptsDirectory.front() == '/';

	std::string Tried;
	for (const char* Suffix : { ".lua", "/init.lua" })
	{
		std::string Request;
		if (bVirtualRoot)
		{
			Request = Self->ScriptsDirectory;
			if (!Request.empty() && Request.back() == '/')
			{
				Request.pop_back();
			}
			Request.push_back('/');
			Request.append(Relative);
			Request.append(Suffix);
		}
		else
		{
			Request = Relative;
			Request.append(Suffix);
		}

		if (!Tried.empty())
		{
			Tried.append("\n\t");
		}
		Tried.append("no file '");
		Tried.append(Request);
		Tried.push_back('\'');

		std::string Chunk;
		std::string Source;
		if (!Self->ReadScriptSource(Request, Chunk, Source))
		{
			continue;
		}

		// Compile HERE, so `require` receives a ready loader and a compile error stays attributable to
		// THIS module instead of turning into a generic "no searcher found it" message.
		if (luaL_loadbufferx(Lua, Source.data(), Source.size(), Chunk.c_str(), "t") != LUA_OK)
		{
			return 1; // the compiler's message is already on the stack: hand it back to `require` verbatim
		}
		lua_pushlstring(Lua, Chunk.data(), Chunk.size());
		return 2; // the loader plus the chunk name it was compiled with
	}

	lua_pushlstring(Lua, Tried.data(), Tried.size());
	return 1;
}

void FLuaScriptModule::InstallPackageSearcher()
{
	lua_State* Lua = Impl->Lua.lua_state();

	lua_getglobal(Lua, "package");
	if (lua_istable(Lua, -1) == 0)
	{
		lua_pop(Lua, 1);
		MAHO_LOG_WARN("LuaScript", "'package' is not a table; the VFS/UTF-8 require() searcher is absent");
		return;
	}

	lua_getfield(Lua, -1, "searchers");
	if (lua_istable(Lua, -1) == 0)
	{
		lua_pop(Lua, 2);
		MAHO_LOG_WARN("LuaScript", "'package.searchers' is not a table; require() keeps its default search");
		return;
	}

	// Shift `searchers[2..n]` up by one, so index 2 becomes free for this backend's searcher: `preload`
	// keeps index 1 (a caller may still override a module explicitly) and Lua's own file / C searchers
	// stay reachable behind it as a fallback.
	const lua_Integer SearcherCount = luaL_len(Lua, -1);
	for (lua_Integer Index = SearcherCount; Index >= 2; --Index)
	{
		lua_geti(Lua, -1, Index);
		lua_seti(Lua, -2, Index + 1);
	}

	lua_pushlightuserdata(Lua, this);
	lua_pushcclosure(Lua, &FLuaScriptModule::PackageSearcher, 1);
	lua_seti(Lua, -2, 2);

	lua_pop(Lua, 2);
	MAHO_LOG_INFO("LuaScript", "require() searcher installed at package.searchers[2] (VFS + UTF-8 module search)");
}

const char* const KLuaScriptDependencies[] = { "Script", "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FLuaScriptModule, "LuaScript", KLuaScriptDependencies)