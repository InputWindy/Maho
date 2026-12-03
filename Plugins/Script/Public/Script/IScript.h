/// @file
/// @brief Language-agnostic scripting mechanism (`IScriptService` / `IScriptLanguage`): a pure value
///        ABI (`FScriptValue`, `FScriptHandle`) with ZERO Lua / sol2 / third-party leakage.
///
/// Layering (the whole reason this header exists): a script LANGUAGE is an installable backend plugin
/// (`LuaScript.dll` today, a Python/C# backend tomorrow), and the host only ever talks to the abstract
/// `IScriptLanguage` capability through `IScriptService`. Consequences that are enforced by this header
/// rather than by convention:
///   - **No VM type crosses the boundary.** Every argument / return value is an `FScriptValue`
///     (`Nil / Bool / Int64 / Double / String`), never a `sol::object`, `lua_State*` or Python pointer.
///   - **No raw pointer ownership crosses the boundary.** A script object (a returned Lua table, ...)
///     is referenced by the 8-byte generational value handle `FScriptHandle{Index, Generation}`; the
///     backend owns the slot table internally, so no module ever `delete`s another module's object.
///   - **Host code registers behaviour through one verb.** `RegisterNativeFunction` binds a
///     `FScriptNativeFn` C++ callable under `<Module>.<Function>` inside the script VM, which is what
///     lets a game/editor plugin expose `Game.SetPositionY` without including `<lua.h>`.
///   - **No `Delegate`, no `TMulticastEvent`.** Backends register/unregister themselves; the service
///     forwards calls. There is no synchronous broadcast on any worker thread.
///
/// @note `GetScriptService()` is the only way to reach the implementation: consumers link the
///       header-only `Script.Interfaces` target (include path only) and resolve the instance through
///       `Maho::GetService<IScriptService>()`, so `Script.dll` stays runtime-uninstallable.
#pragma once

#include <Core/Base/UniqueFunction.h>
#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace Maho
{

/// @brief The value type tag of one `FScriptValue` (the ONLY set of values that may cross the ABI).
enum class EScriptValueType : std::uint8_t
{
	Nil    = 0,
	Bool   = 1,
	Int64  = 2,
	Double = 3,
	String = 4,
};

/// @brief One script value in flight between C++ and a language backend.
///
/// It is a deliberately "fat" struct (never a union): every language converts to/from these five
/// member fields, so a backend can be written without knowing anything about the caller's own types,
/// and a caller can inspect a value without knowing which language produced it.
struct FScriptValue
{
	EScriptValueType Type        = EScriptValueType::Nil;
	bool             BoolValue   = false;
	std::int64_t     IntValue    = 0;
	double           DoubleValue = 0.0;
	std::string      StringValue;

	/// @brief The Nil value (no member is meaningful).
	[[nodiscard]] static FScriptValue MakeNil() noexcept
	{
		return FScriptValue{};
	}

	/// @brief A boolean value.
	[[nodiscard]] static FScriptValue MakeBool(bool Value) noexcept
	{
		FScriptValue Result;
		Result.Type      = EScriptValueType::Bool;
		Result.BoolValue = Value;
		return Result;
	}

	/// @brief A 64-bit signed integer value (`lua_Integer` on a 64-bit build).
	[[nodiscard]] static FScriptValue MakeInt(std::int64_t Value) noexcept
	{
		FScriptValue Result;
		Result.Type     = EScriptValueType::Int64;
		Result.IntValue = Value;
		return Result;
	}

	/// @brief A double-precision floating point value (`lua_Number`).
	[[nodiscard]] static FScriptValue MakeDouble(double Value) noexcept
	{
		FScriptValue Result;
		Result.Type        = EScriptValueType::Double;
		Result.DoubleValue = Value;
		return Result;
	}

	/// @brief A UTF-8 string value (the only heap-carrying member, hence the only allocation).
	[[nodiscard]] static FScriptValue MakeString(std::string_view Value)
	{
		FScriptValue Result;
		Result.Type        = EScriptValueType::String;
		Result.StringValue = std::string(Value);
		return Result;
	}

	[[nodiscard]] bool IsNil() const noexcept { return Type == EScriptValueType::Nil; }
	[[nodiscard]] bool IsNumber() const noexcept
	{
		return Type == EScriptValueType::Int64 || Type == EScriptValueType::Double;
	}

	/// @brief Numeric view: `Bool` -> 1/0, `Int64` -> cast, `Double` -> itself; otherwise `Default`.
	[[nodiscard]] double AsNumber(double Default = 0.0) const noexcept
	{
		switch (Type)
		{
		case EScriptValueType::Bool:   return BoolValue ? 1.0 : 0.0;
		case EScriptValueType::Int64:  return static_cast<double>(IntValue);
		case EScriptValueType::Double: return DoubleValue;
		default:                       return Default;
		}
	}

	/// @brief Integer view: truncates `Double`, maps `Bool` to 1/0; otherwise `Default`.
	[[nodiscard]] std::int64_t AsInt(std::int64_t Default = 0) const noexcept
	{
		switch (Type)
		{
		case EScriptValueType::Bool:   return BoolValue ? 1 : 0;
		case EScriptValueType::Int64:  return IntValue;
		case EScriptValueType::Double: return static_cast<std::int64_t>(DoubleValue);
		default:                       return Default;
		}
	}

	/// @brief Boolean view: non-zero numbers are true, non-empty strings are true; Nil is `Default`.
	[[nodiscard]] bool AsBool(bool Default = false) const noexcept
	{
		switch (Type)
		{
		case EScriptValueType::Bool:   return BoolValue;
		case EScriptValueType::Int64:  return IntValue != 0;
		case EScriptValueType::Double: return DoubleValue != 0.0;
		case EScriptValueType::String: return !StringValue.empty();
		default:                       return Default;
		}
	}

	/// @brief String view (empty when this value is not a `String`).
	[[nodiscard]] std::string_view AsString() const noexcept
	{
		return Type == EScriptValueType::String ? std::string_view(StringValue) : std::string_view{};
	}
};

/// @brief 8-byte generational value handle to one script object (a returned table/module instance).
///
/// `Index` is 1-based (0 is never issued) and `Generation` is bumped every time a slot is released, so
/// a stale handle is REJECTED by the backend instead of dereferencing recycled memory -- the value ABI
/// answer to the legacy `new sol::object` / cross-DLL `delete` hazard.
struct FScriptHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0 && Index != 0; }
	[[nodiscard]] constexpr bool operator==(const FScriptHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FScriptHandle&) const noexcept = default;
};

/// @brief Result of one script invocation: success flag, value, and the backend's verbatim error text.
///
/// A failure is NEVER an exception thrown across the ABI: the backend catches the VM error, logs it and
/// reports it here, so a script syntax error can be asserted on by a caller without any `try/catch`.
struct FScriptCallResult
{
	bool         bSucceeded = false;
	FScriptValue ReturnValue;
	std::string  ErrorMessage;

	/// @brief A successful invocation carrying `Value`.
	[[nodiscard]] static FScriptCallResult Success(FScriptValue Value = FScriptValue::MakeNil())
	{
		FScriptCallResult Result;
		Result.bSucceeded  = true;
		Result.ReturnValue = std::move(Value);
		return Result;
	}

	/// @brief A failed invocation carrying the backend's error text.
	[[nodiscard]] static FScriptCallResult Failure(std::string Message)
	{
		FScriptCallResult Result;
		Result.bSucceeded   = false;
		Result.ErrorMessage = std::move(Message);
		return Result;
	}
};

/// @brief A C++ native function callable FROM any script language (the host's only injection verb).
///
/// The backend converts its own VM arguments into `Args` and converts the returned `FScriptValue` back
/// into a VM value. Move-only (`TUniqueFunction`), which is why the service keeps a shared handle to it
/// when the same function must be replayed into a backend that is (re)installed later.
using FScriptNativeFn = TUniqueFunction<FScriptValue(std::span<const FScriptValue> Args)>;

/// @brief One script language backend (`"Lua"`, `"Python"`, `"CSharp"`, ...).
///
/// Implemented by a LANGUAGE plugin (e.g. `LuaScript.dll`), which owns its VM, its slot table and all
/// third-party code. The host never destroys an instance: the backend unregisters itself during its own
/// module `Shutdown`, which keeps every `delete` inside the module that did the `new`.
class IScriptLanguage
{
public:
	virtual ~IScriptLanguage() = default;

	/// @brief Stable language name used for registration / selection / logs (e.g. `"Lua"`).
	[[nodiscard]] virtual std::string_view GetName() const = 0;

	/// @brief Starts the VM and points its module search path at `ScriptsDirectory`.
	/// @param ScriptsDirectory Directory used to resolve RELATIVE script paths (`require` too).
	/// @return true when the VM is ready to execute code.
	virtual bool Initialize(std::string_view ScriptsDirectory) = 0;

	/// @brief Destroys the VM, its slot table and every pending native function.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const = 0;

	/// @brief Executes a source string; `ChunkName` only appears in diagnostics.
	virtual FScriptCallResult ExecuteString(std::string_view Code, std::string_view ChunkName = {}) = 0;

	/// @brief Executes a script file (absolute path, or relative to the scripts directory).
	virtual FScriptCallResult ExecuteFile(std::string_view VirtualOrPhysicalPath) = 0;

	/// @brief Loads a script file and keeps its top-level return value (usually a table) in a slot.
	/// @param OutError Optional error text; left untouched on success.
	/// @return An INVALID handle (`IsValid() == false`) on failure.
	virtual FScriptHandle LoadModule(std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) = 0;

	/// @brief Loads a module from a source string instead of a file.
	virtual FScriptHandle LoadModuleFromString(std::string_view Code, std::string_view ChunkName = {},
		std::string* OutError = nullptr) = 0;

	/// @brief Re-executes a module file IN PLACE: the handle stays valid and points at the NEW value.
	virtual bool ReloadModule(FScriptHandle Handle, std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) = 0;

	/// @brief Releases a module slot; the handle (and every older generation of that slot) goes stale.
	virtual bool ReleaseModule(FScriptHandle Handle) = 0;

	/// @brief Calls a GLOBAL function, e.g. `OnTick(0.016)`.
	virtual FScriptCallResult CallGlobal(std::string_view FunctionName,
		std::span<const FScriptValue> Args = {}) = 0;

	/// @brief Calls a method ON a loaded module, with Lua's colon convention: `Module:Method(Args...)`.
	///
	/// The module value is passed as the FIRST argument (i.e. `self`), which is exactly what
	/// `function M:OnUpdate(Dt)` expects, so a script never has to special-case how it is driven.
	virtual FScriptCallResult CallMethod(FScriptHandle Handle, std::string_view MethodName,
		std::span<const FScriptValue> Args = {}) = 0;

	/// @brief Binds `FunctionName` under the global table `ModuleName` (empty = the global scope).
	/// @return true when the binding is live; false when the backend is not initialized yet (it queues).
	virtual bool RegisterNativeFunction(std::string_view ModuleName, std::string_view FunctionName,
		FScriptNativeFn Fn) = 0;

	/// @brief Removes every function previously bound under `ModuleName` (and the table itself).
	virtual void UnregisterNativeModule(std::string_view ModuleName) = 0;

	/// @brief Runs a full VM garbage-collection cycle.
	virtual void CollectGarbage() = 0;

	/// @brief Number of live module slots (i.e. handles that have not been released).
	[[nodiscard]] virtual std::size_t GetLoadedModuleCount() const = 0;
};

/// @brief The host-side script service: a multi-language registry plus one forwarding surface.
///
/// Self-consistency rules this interface guarantees:
///   - **Backend lifetime is the backend's own.** `RegisterLanguage`/`UnregisterLanguage` never
///     `new`/`delete` a `IScriptLanguage`; the language plugin owns its instance.
///   - **Unregistration can never dangle.** Removing the ACTIVE language moves `GetActiveLanguage()`
///     to a remaining backend (or to `nullptr`), in the same call.
///   - **A native function registered early is not lost.** Registrations made before any backend is
///     installed (or before it finished initializing) are cached and replayed into every backend that
///     registers later, which is what makes a runtime `LuaScript.dll` reinstall seamless.
class IScriptService
{
public:
	virtual ~IScriptService() = default;

	// ── Backend registry ───────────────────────────────────────────────────────────────────────
	/// @brief Adds a language backend (idempotent by name; the caller keeps ownership).
	/// @return true when the backend is registered (and initialized, if the service already is).
	virtual bool RegisterLanguage(IScriptLanguage* Language) = 0;

	/// @brief Removes a language backend (shutting it down and moving the active pointer away).
	virtual bool UnregisterLanguage(IScriptLanguage* Language) = 0;

	[[nodiscard]] virtual IScriptLanguage* GetLanguage(std::string_view Name) = 0;
	[[nodiscard]] virtual IScriptLanguage* GetActiveLanguage() = 0;
	[[nodiscard]] virtual bool SetActiveLanguage(std::string_view Name) = 0;
	[[nodiscard]] virtual std::size_t GetLanguageCount() const = 0;
	[[nodiscard]] virtual std::size_t GetNativeFunctionCount() const = 0;

	// ── Service lifecycle ──────────────────────────────────────────────────────────────────────
	/// @brief Initializes every registered backend (idempotent; later backends self-initialize).
	/// @param ScriptsDirectory Base directory for relative script paths and the module search path.
	virtual bool Initialize(std::string_view ScriptsDirectory = "Scripts") = 0;

	/// @brief Shuts every backend down and drops the cached/pending native functions.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const = 0;
	[[nodiscard]] virtual std::string_view GetScriptsDirectory() const = 0;

	// ── Forwarding to the ACTIVE language (a graceful failure when there is none) ──────────────
	virtual FScriptCallResult ExecuteString(std::string_view Code, std::string_view ChunkName = {}) = 0;
	virtual FScriptCallResult ExecuteFile(std::string_view VirtualOrPhysicalPath) = 0;
	virtual FScriptHandle LoadModule(std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) = 0;
	virtual FScriptHandle LoadModuleFromString(std::string_view Code, std::string_view ChunkName = {},
		std::string* OutError = nullptr) = 0;
	virtual bool ReloadModule(FScriptHandle Handle, std::string_view VirtualOrPhysicalPath,
		std::string* OutError = nullptr) = 0;
	virtual bool ReleaseModule(FScriptHandle Handle) = 0;
	virtual FScriptCallResult CallGlobal(std::string_view FunctionName,
		std::span<const FScriptValue> Args = {}) = 0;
	virtual FScriptCallResult CallMethod(FScriptHandle Handle, std::string_view MethodName,
		std::span<const FScriptValue> Args = {}) = 0;

	// ── Native bindings (cached in the service, replayed into every backend) ───────────────────
	/// @brief Binds a C++ callable as `<ModuleName>.<FunctionName>` in EVERY registered backend.
	/// @note The service keeps a shared reference to `Fn`, so the binding survives a language plugin
	///       being uninstalled and reinstalled; `UnregisterNativeModule` is what removes it for good.
	virtual bool RegisterNativeFunction(std::string_view ModuleName, std::string_view FunctionName,
		FScriptNativeFn Fn) = 0;

	/// @brief Removes every cached + live function bound under `ModuleName`.
	virtual void UnregisterNativeModule(std::string_view ModuleName) = 0;

	/// @brief Runs a garbage-collection cycle on the active language.
	virtual void CollectGarbage() = 0;

	/// @brief Number of live module handles on the active language (0 without a backend).
	[[nodiscard]] virtual std::size_t GetLoadedModuleCount() const = 0;
};

/// @brief Cross-DLL accessor for the process-wide script service (`nullptr` when not installed).
[[nodiscard]] inline IScriptService* GetScriptService() noexcept
{
	return GetService<IScriptService>();
}

} // namespace Maho