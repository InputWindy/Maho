/// @file
/// @brief `Archive.dll` -- the versioned, two-backend serialization service (`IArchiveService`).
///
/// The plugin is a thin dispatcher: it resolves the reflected type through `GetReflectRegistry()` at
/// CALL time, then hands the work to one of two hand-written codecs that live in `Private/`:
///   - `BinaryCodec.h` -- the compact `"MARC"` stream: magic + format version + type name + schema
///     version + one `{name, type, byte-size, value}` record per field. Every record is self-describing,
///     which is what makes an unknown field O(1) to skip, a new field keep its C++ default, and a
///     reordered struct restore exactly;
///   - `JsonCodec.h` -- RFC-8259 JSON: 2-space indented output (diff-able / human / AI readable) and a
///     recursive-descent parser that tolerates a hand-edited file but never a malformed one.
///
/// Purity (verified with `dumpbin /DEPENDENTS Archive.dll`):
///   - `CMakeLists.txt` lists `Reflect.Interfaces` (include path only) and `Log.Interfaces` (include path
///     only), so the DLL sees `MahoCore.dll`, `KERNEL32.dll` and the CRT -- no `nlohmann/json`, no
///     `Reflect.dll` import library, no `Math`, no `Asset`;
///   - both codecs are header-only and compiled into this one TU, so the whole wire format is private:
///     it is not a second public ABI.
///
/// Failure policy: every entry point answers a `FArchiveResult` with `bSucceeded == false` and a
/// non-empty `ErrorMessage`. Nothing throws, nothing half-writes: `OutBytes` is cleared on failure and a
/// partially decoded instance is simply the caller's own (already valid) C++ object.
#include <Archive/IArchive.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Reflect/IReflect.h>

#include "BinaryCodec.h"
#include "JsonCodec.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

/// @brief How many fields a successful `SerializeRaw` wrote (a `bTransient` field is never written).
[[nodiscard]] std::uint32_t CountSerializedFields(const Maho::FReflectTypeDesc& Desc) noexcept
{
	std::uint32_t Count = 0;
	for (const Maho::FReflectFieldDesc& Field : Desc.Fields)
	{
		if (!Field.Meta.bTransient)
		{
			++Count;
		}
	}
	return Count;
}

/// @brief The anonymous `Archive` module: `IModule` + the one `IArchiveService` of the process.
class FArchiveModule final : public Maho::IModule, public Maho::IArchiveService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::IArchiveService>(
				static_cast<Maho::IArchiveService*>(this)))
		{
			MAHO_LOG_ERROR("Archive", "IArchiveService registration failed");
			return false;
		}

		const std::size_t TypeCount =
			(Maho::GetReflectRegistry() != nullptr) ? Maho::GetReflectRegistry()->GetTypeCount() : 0u;
		MAHO_LOG_INFO("Archive",
			"archive service ready (compact binary 'MARC' + RFC-8259 JSON; {} reflected types visible)",
			TypeCount);
		(void)TypeCount; // a Shipping build strips the log body, so the value must stay "used"
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::IArchiveService>(
			static_cast<Maho::IArchiveService*>(this));
		MAHO_LOG_INFO("Archive", "archive service shut down");
	}

	// ── IArchiveService ────────────────────────────────────────────────────────────────────

	[[nodiscard]] Maho::FArchiveResult SerializeRaw(const void* Instance, const void* TypeId,
		Maho::EArchiveFormatType Format, std::vector<std::byte>& OutBytes) const override
	{
		Maho::FArchiveResult Result;
		OutBytes.clear();

		Maho::IReflectRegistry* Reflect = Maho::GetReflectRegistry();
		if (Reflect == nullptr)
		{
			Result.ErrorMessage = "archive: Reflect.dll is not installed";
			return Result;
		}

		Maho::FReflectTypeDesc Desc;
		if (!Reflect->GetTypeDesc(TypeId, Desc))
		{
			Result.ErrorMessage = "archive: the type is not registered with the reflection registry";
			return Result;
		}
		if (Instance == nullptr)
		{
			Result.ErrorMessage = "archive: the instance pointer is null";
			return Result;
		}

		Result.SourceVersion = Desc.SchemaVersion;

		if (Format == Maho::EArchiveFormatType::Binary)
		{
			std::string Error;
			if (!Maho::ArchiveDetail::WriteBinaryDocument(Desc, Instance, Reflect, 0, OutBytes, Error))
			{
				OutBytes.clear();
				Result.ErrorMessage = Error;
				return Result;
			}
		}
		else if (Format == Maho::EArchiveFormatType::Json)
		{
			std::string Json;
			std::string Error;
			if (!Maho::ArchiveDetail::WriteJsonDocument(Desc, Instance, Reflect, Json, Error))
			{
				Result.ErrorMessage = Error;
				return Result;
			}
			const auto* Begin = reinterpret_cast<const std::byte*>(Json.data());
			OutBytes.assign(Begin, Begin + Json.size());
		}
		else
		{
			Result.ErrorMessage = "archive: unknown archive format";
			return Result;
		}

		Result.bSucceeded = true;
		Result.FieldsRead = CountSerializedFields(Desc);
		return Result;
	}

	[[nodiscard]] Maho::FArchiveResult DeserializeRaw(void* OutInstance, const void* TypeId,
		Maho::EArchiveFormatType Format, std::span<const std::byte> Bytes) const override
	{
		Maho::FArchiveResult Result;

		Maho::IReflectRegistry* Reflect = Maho::GetReflectRegistry();
		if (Reflect == nullptr)
		{
			Result.ErrorMessage = "archive: Reflect.dll is not installed";
			return Result;
		}

		Maho::FReflectTypeDesc Desc;
		if (!Reflect->GetTypeDesc(TypeId, Desc))
		{
			Result.ErrorMessage =
				"archive: the target type is not registered with the reflection registry";
			return Result;
		}
		if (OutInstance == nullptr)
		{
			Result.ErrorMessage = "archive: the destination instance pointer is null";
			return Result;
		}
		if (Bytes.empty())
		{
			Result.ErrorMessage = "archive: the input is empty";
			return Result;
		}

		if (Format == Maho::EArchiveFormatType::Binary)
		{
			std::string Error;
			if (!Maho::ArchiveDetail::ReadBinaryDocument(Desc, Reflect, OutInstance, Bytes, true, 0,
					Result, Error))
			{
				Result.ErrorMessage = Error.empty() ? "binary: the stream could not be decoded" : Error;
				return Result;
			}
		}
		else if (Format == Maho::EArchiveFormatType::Json)
		{
			const std::string_view JsonText(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
			std::string            Error;
			if (!Maho::ArchiveDetail::ReadJsonDocument(Desc, Reflect, OutInstance, JsonText, Result,
					Error))
			{
				Result.ErrorMessage = Error.empty() ? "json: the document could not be decoded" : Error;
				return Result;
			}
		}
		else
		{
			Result.ErrorMessage = "archive: unknown archive format";
			return Result;
		}

		Result.bSucceeded = true;
		return Result;
	}
};

const char* const KArchiveDependencies[] = { "Reflect", "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FArchiveModule, "Archive", KArchiveDependencies)