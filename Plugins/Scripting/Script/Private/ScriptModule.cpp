/// @file
/// @brief `Script.dll` — the language-agnostic scripting HOST (pure mechanism, zero Lua / zero sol2).
///
/// This translation unit is deliberately the only implementation of `IScriptService`, and it contains
/// no VM code at all: it owns a registry of `IScriptLanguage` backends, forwards every verb to the
/// ACTIVE one, and caches native functions so a binding is never lost across a backend reinstall.
///
/// Three defects of the legacy `FScriptSystem` are structurally impossible here:
///   1. **No `TMulticastEvent`.** The old host broadcast `OnLanguageReady`; here a backend simply calls
///      `RegisterLanguage(this)` from its own `Startup`, and the service replays the cached native
///      functions into it. No synchronous callback ever runs on an unknown worker thread.
///   2. **No cross-DLL `delete`.** `RegisterLanguage` stores a borrowed pointer and NEVER deletes it —
///      the language plugin owns its instance and destroys it in its own module `Shutdown`, so the
///      deleting destructor and the vtable stay inside the module that constructed the object.
///   3. **No raw VM object in flight.** Module instances are `FScriptHandle` values; the slot table that
///      backs them lives entirely inside the backend.
///
/// Native-function ownership: the public verb takes a move-only `FScriptNativeFn`, so the service
/// stores it in a `shared_ptr` and hands each backend a forwarding wrapper. That is what lets
/// `Maho::Log`/`Game.SetPositionY` survive `LuaScript.dll` being uninstalled and reinstalled at
/// runtime without the host registering anything twice.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Script/IScript.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

[[nodiscard]] std::string MakeBindingKey(std::string_view ModuleName, std::string_view FunctionName)
{
	std::string Key;
	Key.reserve(ModuleName.size() + FunctionName.size() + 1u);
	Key.append(ModuleName);
	Key.push_back('\x1F'); // unit separator: a module/function pair can never collide with another pair
	Key.append(FunctionName);
	return Key;
}

/// @brief One cached native binding: the module/function names plus the owner of the callable.
struct FCachedNative
{
	std::string                             ModuleName;
	std::string                             FunctionName;
	std::shared_ptr<Maho::FScriptNativeFn>  Function;
};

/// @brief Builds a fresh `FScriptNativeFn` that forwards into the shared callable.
/// @note A `TUniqueFunction` is move-only, so a backend cannot be handed the same instance twice; the
///       wrapper is copyable-per-backend while the callable itself stays single-source in the cache.
[[nodiscard]] Maho::FScriptNativeFn MakeForwarder(std::shared_ptr<Maho::FScriptNativeFn> Shared)
{
	return Maho::FScriptNativeFn(
		[Owner = std::move(Shared)](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
		{
			return (*Owner)(Args);
		});
}

class FScriptService final
	: public Maho::IModule
	, public Maho::IScriptService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IScriptService>(this))
		{
			MAHO_LOG_ERROR("Script", "IScriptService registration failed (already present)");
			return false;
		}

		// The host comes up with the default scripts directory; a language backend installed later
		// self-initializes against it (see `RegisterLanguage`). A caller may still point the service at
		// an absolute directory -- `Initialize` is idempotent and re-points the module search path.
		(void)Initialize("Scripts");
		MAHO_LOG_INFO("Script", "script service started (language-agnostic host, backends register themselves)");
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::IScriptService>(this);
		ShutdownAllBackends();
	}

	// ── Backend registry ─────────────────────────────────────────────────────────────────────
	bool RegisterLanguage(Maho::IScriptLanguage* Language) override
	{
		if (Language == nullptr)
		{
			return false;
		}

		std::vector<FCachedNative> Replay;
		std::string                ScriptsRoot;
		bool                       bInitializeNow = false;
		{
			std::lock_guard Lock(Mutex);
			const std::string_view Name = Language->GetName();
			for (const Maho::IScriptLanguage* Existing : Languages)
			{
				if (Existing->GetName() == Name)
				{
					// Idempotent by name: the already-registered backend stays, and the caller keeps
					// ownership of the duplicate it just passed in.
					return Existing == Language;
				}
			}

			Languages.push_back(Language);
			if (Active == nullptr)
			{
				Active = Language;
			}
			bInitializeNow = bInitialized;
			Replay         = CachedNatives;
			ScriptsRoot    = ScriptsDirectory;
		}

		if (bInitializeNow && !Language->IsInitialized())
		{
			(void)Language->Initialize(ScriptsRoot);
		}

		// A native function registered BEFORE this backend existed must be visible to it immediately,
		// otherwise a `Script`-first / `LuaScript`-later install order would silently lose bindings.
		for (const FCachedNative& Entry : Replay)
		{
			(void)Language->RegisterNativeFunction(Entry.ModuleName, Entry.FunctionName,
				MakeForwarder(Entry.Function));
		}

		MAHO_LOG_INFO("Script", "language backend '{}' registered ({} total, {} native bindings replayed)",
			Language->GetName(), GetLanguageCount(), Replay.size());
		return true;
	}

	bool UnregisterLanguage(Maho::IScriptLanguage* Language) override
	{
		if (Language == nullptr)
		{
			return false;
		}

		std::lock_guard Lock(Mutex);
		const auto It = std::find(Languages.begin(), Languages.end(), Language);
		if (It == Languages.end())
		{
			return false;
		}
		Languages.erase(It);

		// Removing the ACTIVE backend must never leave a dangling pointer: hand the role to whatever
		// remains, or clear it. The caller destroys the backend itself (no cross-module delete).
		if (Active == Language)
		{
			Active = Languages.empty() ? nullptr : Languages.front();
		}
		return true;
	}

	Maho::IScriptLanguage* GetLanguage(std::string_view Name) override
	{
		std::lock_guard Lock(Mutex);
		for (Maho::IScriptLanguage* Language : Languages)
		{
			if (Language->GetName() == Name)
			{
				return Language;
			}
		}
		return nullptr;
	}

	Maho::IScriptLanguage* GetActiveLanguage() override
	{
		std::lock_guard Lock(Mutex);
		return Active;
	}

	bool SetActiveLanguage(std::string_view Name) override
	{
		std::lock_guard Lock(Mutex);
		for (Maho::IScriptLanguage* Language : Languages)
		{
			if (Language->GetName() == Name)
			{
				Active = Language;
				return true;
			}
		}
		return false;
	}

	std::size_t GetLanguageCount() const override
	{
		std::lock_guard Lock(Mutex);
		return Languages.size();
	}

	std::size_t GetNativeFunctionCount() const override
	{
		std::lock_guard Lock(Mutex);
		return CachedNatives.size();
	}

	// ── Service lifecycle ────────────────────────────────────────────────────────────────────
	bool Initialize(std::string_view InScriptsDirectory) override
	{
		std::vector<Maho::IScriptLanguage*> Backends;
		std::vector<FCachedNative>          Replay;
		std::string                         ScriptsRoot;
		{
			std::lock_guard Lock(Mutex);
			ScriptsDirectory = InScriptsDirectory.empty() ? std::string("Scripts") : std::string(InScriptsDirectory);
			ScriptsRoot      = ScriptsDirectory;
			bInitialized     = true;
			Backends         = Languages;
			Replay           = CachedNatives;
		}

		bool bAllReady = true;
		for (Maho::IScriptLanguage* Language : Backends)
		{
			if (!Language->IsInitialized())
			{
				bAllReady = Language->Initialize(ScriptsRoot) && bAllReady;
			}
			for (const FCachedNative& Entry : Replay)
			{
				(void)Language->RegisterNativeFunction(Entry.ModuleName, Entry.FunctionName,
					MakeForwarder(Entry.Function));
			}
		}

		if (!Backends.empty())
		{
			MAHO_LOG_INFO("Script", "script service initialized (scripts='{}', {} backend(s))",
				ScriptsRoot, Backends.size());
		}
		return bAllReady;
	}

	void Shutdown() override
	{
		ShutdownAllBackends();
	}

	bool IsInitialized() const override
	{
		std::lock_guard Lock(Mutex);
		return bInitialized;
	}

	std::string_view GetScriptsDirectory() const override
	{
		std::lock_guard Lock(Mutex);
		return ScriptsDirectory;
	}

	// ── Forwarding ──────────────────────────────────────────────────────────────────────────
	Maho::FScriptCallResult ExecuteString(std::string_view Code, std::string_view ChunkName) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		if (Language == nullptr)
		{
			return Maho::FScriptCallResult::Failure("no script language backend is registered");
		}
		return Language->ExecuteString(Code, ChunkName);
	}

	Maho::FScriptCallResult ExecuteFile(std::string_view VirtualOrPhysicalPath) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		if (Language == nullptr)
		{
			return Maho::FScriptCallResult::Failure("no script language backend is registered");
		}
		return Language->ExecuteFile(VirtualOrPhysicalPath);
	}

	Maho::FScriptHandle LoadModule(std::string_view VirtualOrPhysicalPath, std::string* OutError) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		if (Language == nullptr)
		{
			if (OutError != nullptr)
			{
				*OutError = "no script language backend is registered";
			}
			return {};
		}
		return Language->LoadModule(VirtualOrPhysicalPath, OutError);
	}

	Maho::FScriptHandle LoadModuleFromString(std::string_view Code, std::string_view ChunkName,
		std::string* OutError) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		if (Language == nullptr)
		{
			if (OutError != nullptr)
			{
				*OutError = "no script language backend is registered";
			}
			return {};
		}
		return Language->LoadModuleFromString(Code, ChunkName, OutError);
	}

	bool ReloadModule(Maho::FScriptHandle Handle, std::string_view VirtualOrPhysicalPath,
		std::string* OutError) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		if (Language == nullptr)
		{
			if (OutError != nullptr)
			{
				*OutError = "no script language backend is registered";
			}
			return false;
		}
		return Language->ReloadModule(Handle, VirtualOrPhysicalPath, OutError);
	}

	bool ReleaseModule(Maho::FScriptHandle Handle) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		return Language != nullptr && Language->ReleaseModule(Handle);
	}

	Maho::FScriptCallResult CallGlobal(std::string_view FunctionName,
		std::span<const Maho::FScriptValue> Args) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		if (Language == nullptr)
		{
			return Maho::FScriptCallResult::Failure("no script language backend is registered");
		}
		return Language->CallGlobal(FunctionName, Args);
	}

	Maho::FScriptCallResult CallMethod(Maho::FScriptHandle Handle, std::string_view MethodName,
		std::span<const Maho::FScriptValue> Args) override
	{
		Maho::IScriptLanguage* Language = GetActiveLanguage();
		if (Language == nullptr)
		{
			return Maho::FScriptCallResult::Failure("no script language backend is registered");
		}
		return Language->CallMethod(Handle, MethodName, Args);
	}

	// ── Native bindings ─────────────────────────────────────────────────────────────────────
	bool RegisterNativeFunction(std::string_view ModuleName, std::string_view FunctionName,
		Maho::FScriptNativeFn Fn) override
	{
		if (FunctionName.empty())
		{
			return false;
		}
		if (!Fn)
		{
			return false;
		}

		auto          Shared = std::make_shared<Maho::FScriptNativeFn>(std::move(Fn));
		FCachedNative Entry;
		Entry.ModuleName   = std::string(ModuleName);
		Entry.FunctionName = std::string(FunctionName);
		Entry.Function     = Shared;

		std::vector<Maho::IScriptLanguage*> Backends;
		{
			std::lock_guard Lock(Mutex);
			const std::string Key = MakeBindingKey(Entry.ModuleName, Entry.FunctionName);
			const auto It = std::find_if(CachedNatives.begin(), CachedNatives.end(),
				[&Key](const FCachedNative& Existing)
				{
					return MakeBindingKey(Existing.ModuleName, Existing.FunctionName) == Key;
				});
			if (It != CachedNatives.end())
			{
				It->Function = Shared; // re-registration replaces the callable in place
			}
			else
			{
				CachedNatives.push_back(Entry);
			}
			Backends = Languages;
		}

		for (Maho::IScriptLanguage* Language : Backends)
		{
			(void)Language->RegisterNativeFunction(Entry.ModuleName, Entry.FunctionName,
				MakeForwarder(Shared));
		}
		return true;
	}

	void UnregisterNativeModule(std::string_view ModuleName) override
	{
		std::vector<Maho::IScriptLanguage*> Backends;
		{
			std::lock_guard Lock(Mutex);
			CachedNatives.erase(
				std::remove_if(CachedNatives.begin(), CachedNatives.end(),
					[ModuleName](const FCachedNative& Entry) { return Entry.ModuleName == ModuleName; }),
				CachedNatives.end());
			Backends = Languages;
		}

		for (Maho::IScriptLanguage* Language : Backends)
		{
			Language->UnregisterNativeModule(ModuleName);
		}
	}

	void CollectGarbage() override
	{
		if (Maho::IScriptLanguage* Language = GetActiveLanguage())
		{
			Language->CollectGarbage();
		}
	}

	std::size_t GetLoadedModuleCount() const override
	{
		std::lock_guard Lock(Mutex);
		return Active != nullptr ? Active->GetLoadedModuleCount() : 0u;
	}

private:
	/// @brief The shared body of the two `Shutdown` entry points (module stage and service verb).
	void ShutdownAllBackends()
	{
		std::vector<Maho::IScriptLanguage*> Backends;
		{
			std::lock_guard Lock(Mutex);
			Backends = Languages;
			Active   = nullptr;
			Languages.clear();
			CachedNatives.clear();
			bInitialized = false;
		}

		// Only the backend's own module may destroy it; stopping the VM is the most this host may do.
		for (Maho::IScriptLanguage* Language : Backends)
		{
			Language->Shutdown();
		}
	}

	mutable std::mutex                 Mutex;
	std::vector<Maho::IScriptLanguage*> Languages; ///< borrowed; the backend plugin owns each instance
	Maho::IScriptLanguage*             Active = nullptr;
	std::vector<FCachedNative>         CachedNatives;
	std::string                        ScriptsDirectory = "Scripts";
	bool                               bInitialized     = false;
};

const char* const KScriptDependencies[] = { "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FScriptService, "Script", KScriptDependencies)