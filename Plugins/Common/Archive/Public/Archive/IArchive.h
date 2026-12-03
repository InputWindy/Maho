/// @file
/// @brief The versioned, two-backend serialization contract (`IArchiveService`): a compact self-describing
///        binary stream (`"MARC"`) and human/AI readable RFC-8259 JSON.
///
/// One call serializes ANY reflected type (`<Reflect/IReflect.h>`) into either backend, and one call
/// reads it back -- including the schema-evolution rules that make a format survive a shipping game:
///   - a field the TARGET type no longer has is skipped in O(1) (binary) / O(subtree) (JSON);
///   - a field the target type ADDED keeps its C++ default (it is simply absent from the source);
///   - fields may appear in ANY order (every record is self-describing, by name);
///   - `bTransient` fields are never written and never overwritten.
///
/// Purity: this header includes only `<Core/Base/TypeToken.h>` + `<Core/Module/ServiceRegistry.h>` and
/// the standard library. No third-party JSON library, no `Math`, no `Asset`, no platform header.
#pragma once

#include <Core/Base/TypeToken.h>
#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief Which physical encoding `IArchiveService` should emit / accept.
enum class EArchiveFormatType : std::uint8_t
{
	/// @brief Compact self-describing binary: magic `"MARC"` + format version + type name + schema
	///        version + one `{name, type, byte-size, value}` record per field. Unknown / retired fields
	///        are skipped by advancing the cursor, so a load never has to parse what it does not know.
	Binary = 0,

	/// @brief UTF-8 RFC-8259 JSON with `"$type"` / `"$version"` and 2-space indentation: diff-able in
	///        git, readable by a human, and directly consumable by an AI agent.
	Json = 1,
};

/// @brief The outcome of one serialize / deserialize call (never a throw, never a partial silent write).
struct FArchiveResult
{
	bool          bSucceeded    = false; ///< `true` only when the whole operation completed
	std::uint32_t SourceVersion = 0;     ///< the schema version READ from the payload (0 when unknown)
	std::uint32_t FieldsRead    = 0;     ///< TOP-LEVEL fields matched by name (written on serialize, applied on deserialize)
	std::uint32_t FieldsSkipped = 0;     ///< top-level fields in the payload that the type no longer has / marked `bTransient`
	std::string   ErrorMessage;          ///< non-empty exactly when `bSucceeded == false`
};

/// @brief The serialization service implemented by the anonymous `Archive.dll` plugin.
///
/// Every operation is `const` and reads the reflection table through `GetReflectRegistry()` at call
/// time, so installing / uninstalling `Reflect.dll` never has to be re-plumbed into this plugin.
class IArchiveService
{
public:
	virtual ~IArchiveService() = default;

	/// @brief Serializes `Instance` as the reflected type `TypeId`.
	/// @param OutBytes Replaced by the payload on success, cleared on failure.
	/// @return `SourceVersion` is the descriptor's schema version; `FieldsRead` counts the fields written.
	virtual FArchiveResult SerializeRaw(const void* Instance, const void* TypeId,
		EArchiveFormatType Format, std::vector<std::byte>& OutBytes) const = 0;

	/// @brief Deserializes `Bytes` into `OutInstance` (which keeps its current values for absent fields).
	/// @return `SourceVersion` comes from the payload, `FieldsSkipped` counts what the type no longer has.
	virtual FArchiveResult DeserializeRaw(void* OutInstance, const void* TypeId,
		EArchiveFormatType Format, std::span<const std::byte> Bytes) const = 0;

	/// @brief Typed sugar: `Serialize(Value, EArchiveFormatType::Binary, Bytes)`.
	template <typename T>
	FArchiveResult Serialize(const T& Value, EArchiveFormatType Format,
		std::vector<std::byte>& OutBytes) const
	{
		return SerializeRaw(std::addressof(Value), TypeToken<T>(), Format, OutBytes);
	}

	/// @brief Typed sugar: `Deserialize(Value, EArchiveFormatType::Json, Bytes)`.
	template <typename T>
	FArchiveResult Deserialize(T& OutValue, EArchiveFormatType Format,
		std::span<const std::byte> Bytes) const
	{
		return DeserializeRaw(std::addressof(OutValue), TypeToken<T>(), Format, Bytes);
	}

	/// @brief Serializes to a UTF-8 JSON string (the format a human / an AI agent reads).
	template <typename T>
	FArchiveResult SerializeJson(const T& Value, std::string& OutJson) const
	{
		std::vector<std::byte> Bytes;
		const FArchiveResult   Result = SerializeRaw(std::addressof(Value), TypeToken<T>(),
			  EArchiveFormatType::Json, Bytes);
		OutJson.clear();
		if (Result.bSucceeded && !Bytes.empty())
		{
			OutJson.assign(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
		}
		return Result;
	}

	/// @brief Deserializes a UTF-8 JSON string (a hand-edited file / an agent-authored one included).
	template <typename T>
	FArchiveResult DeserializeJson(T& OutValue, std::string_view JsonText) const
	{
		if (JsonText.empty())
		{
			FArchiveResult Result;
			Result.ErrorMessage = "json: the input is empty";
			return Result;
		}
		const auto* Begin = reinterpret_cast<const std::byte*>(JsonText.data());
		return DeserializeRaw(std::addressof(OutValue), TypeToken<T>(), EArchiveFormatType::Json,
			std::span<const std::byte>(Begin, JsonText.size()));
	}
};

/// @brief The archive service, or `nullptr` when `Archive.dll` is not installed (an optional plugin).
[[nodiscard]] inline IArchiveService* GetArchiveService() noexcept
{
	return GetService<IArchiveService>();
}

} // namespace Maho