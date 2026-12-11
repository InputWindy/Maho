/// @file
/// @brief `Reflect.dll` -- the process-wide, thread-safe reflection table behind `IReflectRegistry`.
///
/// Purity (verified with `dumpbin /DEPENDENTS Reflect.dll`):
///   - the ONLY module dependency is `Log` (declared below), and even that is used for nothing but
///     three informational lines -- the table itself is pure data;
///   - `CMakeLists.txt` lists `Log.Interfaces` (an include path) and nothing else: zero `Math`, zero
///     `Asset`, zero `Windows.h`, zero third-party, zero cross-plugin `.lib`;
///   - `Public/Reflect/IReflect.h` is the whole public surface: an enum, four value types, one pure
///     interface and a header-only builder. No platform header, no `Delegate`, no macro.
///
/// Threading model: one `std::shared_mutex` guards a flat `std::vector<FReflectTypeDesc>`. Writers
/// (`RegisterType` / `UnregisterType`) take it exclusively; every reader takes it shared and returns a
/// COPY, so a caller can never observe a descriptor that a concurrent unregister (or a plugin unload)
/// has already destroyed. The table is tiny (tens of entries), so the linear scans are the right shape:
/// a hash table would buy nothing and would make the "registration order" that `ListTypes` promises
/// undefined.
#include <Reflect/IReflect.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

/// @brief The anonymous `Reflect` module: `IModule` + the one `IReflectRegistry` instance of the process.
class FReflectModule final : public Maho::IModule, public Maho::IReflectRegistry
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IReflectRegistry>(
				static_cast<Maho::IReflectRegistry*>(this)))
		{
			MAHO_LOG_ERROR("Reflect", "IReflectRegistry registration failed");
			return false;
		}
		MAHO_LOG_INFO("Reflect", "reflection registry ready ({} types, value-copy queries)",
			GetTypeCount());
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		// Drop every descriptor BEFORE the service disappears: each one owns std::string / std::vector
		// storage and (for an Array) three function pointers whose code lives in the registering module.
		// A leftover entry after this DLL unloads would be a call into an unmapped image, not a leak.
		{
			std::unique_lock Lock(Mutex);
			Types.clear();
		}

		Context.Services.Unregister<Maho::IReflectRegistry>(static_cast<Maho::IReflectRegistry*>(this));
		MAHO_LOG_INFO("Reflect", "reflection registry shut down (table cleared)");
	}

	// ── IReflectRegistry: registration ──────────────────────────────────────────────────────

	bool RegisterType(Maho::FReflectTypeDesc Desc) override
	{
		// Everything is validated BEFORE the lock: a rejected descriptor never enters the table, so a
		// bad builder call is a `false` at the call site instead of a crash inside a codec later.
		if (Desc.TypeId == nullptr || Desc.TypeName.empty() || Desc.Size == 0)
		{
			MAHO_LOG_WARN("Reflect", "RegisterType rejected a descriptor with no id / name / size");
			return false;
		}

		for (const Maho::FReflectFieldDesc& Field : Desc.Fields)
		{
			if (Field.Name.empty() || Field.Size == 0 || Field.Offset > Desc.Size
				|| Field.Size > Desc.Size - Field.Offset)
			{
				MAHO_LOG_WARN("Reflect", "RegisterType('{}') rejected field '{}': it escapes the type's {} bytes",
					Desc.TypeName, Field.Name, Desc.Size);
				return false;
			}
			if (Field.FieldType == Maho::EReflectFieldType::Struct && Field.SubTypeId == nullptr)
			{
				MAHO_LOG_WARN("Reflect", "RegisterType('{}') rejected struct field '{}': no SubTypeId",
					Desc.TypeName, Field.Name);
				return false;
			}
			if (Field.FieldType == Maho::EReflectFieldType::Array
				&& (Field.ArrayOps.GetSize == nullptr || Field.ArrayOps.Resize == nullptr
					|| Field.ArrayOps.GetElement == nullptr || Field.ArrayOps.GetElementConst == nullptr
					|| Field.ElementSize == 0))
			{
				MAHO_LOG_WARN("Reflect", "RegisterType('{}') rejected array field '{}': incomplete ArrayOps",
					Desc.TypeName, Field.Name);
				return false;
			}
			if (Field.FieldType == Maho::EReflectFieldType::Array
				&& Field.ElementType == Maho::EReflectFieldType::Struct && Field.SubTypeId == nullptr)
			{
				MAHO_LOG_WARN("Reflect",
					"RegisterType('{}') rejected array field '{}': element struct has no SubTypeId",
					Desc.TypeName, Field.Name);
				return false;
			}
		}

		std::unique_lock Lock(Mutex);
		const bool bCollision = std::any_of(Types.begin(), Types.end(),
			[&Desc](const Maho::FReflectTypeDesc& Existing)
			{
				return Existing.TypeId == Desc.TypeId || Existing.TypeName == Desc.TypeName;
			});
		if (bCollision)
		{
			// A duplicate is a caller bug (two plugins claiming one type), not an engine failure: the
			// boolean answer IS the diagnostic, exactly like `RegisterSystem`'s duplicate check.
			MAHO_LOG_WARN("Reflect", "RegisterType('{}') rejected: the id or the name is already registered",
				Desc.TypeName);
			return false;
		}

		Types.push_back(std::move(Desc));
		return true;
	}

	bool UnregisterType(const void* TypeId) override
	{
		if (TypeId == nullptr)
		{
			return false;
		}
		std::unique_lock Lock(Mutex);
		const auto       Existing = std::find_if(Types.begin(), Types.end(),
			[TypeId](const Maho::FReflectTypeDesc& Entry) { return Entry.TypeId == TypeId; });
		if (Existing == Types.end())
		{
			return false;
		}
		Types.erase(Existing);
		return true;
	}

	// ── IReflectRegistry: value-copy queries ────────────────────────────────────────────────

	[[nodiscard]] bool GetTypeDesc(const void* TypeId, Maho::FReflectTypeDesc& OutDesc) const override
	{
		if (TypeId == nullptr)
		{
			return false;
		}
		std::shared_lock Lock(Mutex);
		const auto       Existing = std::find_if(Types.begin(), Types.end(),
			[TypeId](const Maho::FReflectTypeDesc& Entry) { return Entry.TypeId == TypeId; });
		if (Existing == Types.end())
		{
			return false;
		}
		OutDesc = *Existing;
		return true;
	}

	[[nodiscard]] bool GetTypeDescByName(std::string_view TypeName,
		Maho::FReflectTypeDesc& OutDesc) const override
	{
		if (TypeName.empty())
		{
			return false;
		}
		std::shared_lock Lock(Mutex);
		const auto       Existing = std::find_if(Types.begin(), Types.end(),
			[TypeName](const Maho::FReflectTypeDesc& Entry) { return Entry.TypeName == TypeName; });
		if (Existing == Types.end())
		{
			return false;
		}
		OutDesc = *Existing;
		return true;
	}

	[[nodiscard]] bool HasType(const void* TypeId) const noexcept override
	{
		if (TypeId == nullptr)
		{
			return false;
		}
		std::shared_lock Lock(Mutex);
		return std::any_of(Types.begin(), Types.end(),
			[TypeId](const Maho::FReflectTypeDesc& Entry) { return Entry.TypeId == TypeId; });
	}

	[[nodiscard]] std::vector<Maho::FReflectTypeDesc> ListTypes() const override
	{
		std::shared_lock Lock(Mutex);
		return Types;
	}

	[[nodiscard]] std::size_t GetTypeCount() const noexcept override
	{
		std::shared_lock Lock(Mutex);
		return Types.size();
	}

private:
	mutable std::shared_mutex          Mutex;
	std::vector<Maho::FReflectTypeDesc> Types; ///< registration order, so `ListTypes` is reproducible
};

const char* const KReflectDependencies[] = { "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FReflectModule, "Reflect", KReflectDependencies)