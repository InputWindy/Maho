/// @file
/// @brief Pure interface for the VERSIONED SAVE CONTAINER mechanism (`IGameplaySaveService`): a
///        deterministic little-endian binary payload, a `MSAV` magic + format/schema header, a
///        SHA-256 integrity digest, tamper / truncation detection and a registered `From -> To`
///        migration pipeline.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party.** SHA-256 is implemented inside `GameplaySave.dll` (FIPS 180-4), so no
///     OpenSSL / BCrypt / libsodium include and no extra DLL in `dumpbin /DEPENDENTS`.
///   - **ZERO OS header.** The payload is written byte by byte, so it is byte-identical on every host --
///     the same document always produces the same file, and no platform type leaks into the ABI.
///   - **ZERO unsafe union.** Every value crosses the ABI as a plain member of a plain struct; a binary
///     blob is a `std::vector<std::byte>`, never a reinterpreted pointer.
///   - **ZERO app assumption.** The header never names a world type, an actor or a renderer: a section
///     is a name plus ordered string entries (plus an optional opaque blob), and a cell delta is a
///     2D grid coordinate plus an opaque payload. Whoever owns the world decides what goes inside.
///   - **Tamper detection is part of the contract, not a nice-to-have.** The stored digest covers the
///     schema word AND the payload, so a flipped byte anywhere -- including the schema version, which a
///     naive reader would trust -- fails the load with a precise error instead of a silent mis-migration.
///
/// File layout (every multi-byte field is LITTLE-ENDIAN; `KGameplaySaveHeaderBytes` is the header size):
/// @code
///   offset  size  field
///        0     4  magic 'M' 'S' 'A' 'V'
///        4     4  u32 FormatVersion            (KGameplaySaveFormatVersion)
///        8     4  u32 SchemaVersion            (document schema, hashed together with the payload)
///       12    32  SHA-256 digest of `u32 SchemaVersion || payload`
///       44     n  payload (canonical: sections sorted by name, entries sorted by key, deltas sorted by
///                 grid / X / Y, so two documents with the same content produce the same bytes)
/// @endcode
///
/// Payload fields, in order: `u32 WorldNameLength + bytes`, `f64 PlayTimeSeconds`, `u32 SectionCount`,
/// then per section `u32 name length + bytes`, `u32 entry count`, per entry `u32 key length + bytes`
/// and `u32 value length + bytes`, `u32 blob length + bytes`; then `u32 CellDeltaCount`, then per delta
/// `u32 grid name length + bytes`, `i32 CellX`, `i32 CellY`, `u32 Revision`, `u32 payload length +
/// bytes`.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Maho
{

/// @brief Format version of the byte container this build writes and the only one it accepts back.
inline constexpr std::uint32_t KGameplaySaveFormatVersion = 1;

/// @brief Size of the fixed header (magic + format + schema + digest) in bytes.
/// @note 外部格式/external byte format: the `.msav` FILE header as written (4 + 4 + 4 + 32), not a struct.
inline constexpr std::size_t KGameplaySaveHeaderBytes = 44;

/// @brief Size of the SHA-256 digest embedded in the header, in bytes.
/// @note 外部格式/external byte format: the SHA-256 (FIPS 180-4) digest width the header stores.
inline constexpr std::size_t KGameplaySaveDigestBytes = 32;

/// @brief One ordered string entry of a section.
struct FSaveEntry
{
	std::string Key;
	std::string Value;
};

/// @brief One named section: an ordered key/value table plus an optional opaque binary blob.
///
/// `Entries` is canonicalized by `Key` when the document is serialized or hashed, so the order a caller
/// happened to insert them in never reaches the file.
struct FSaveSection
{
	std::string             SectionName;
	std::vector<FSaveEntry> Entries;
	std::vector<std::byte>  RawBlob;
};

/// @brief One dirty world-partition cell: a grid coordinate, a monotonic revision and an opaque payload.
///
/// The service never interprets `Payload`; a streaming / world-partition owner decides its format. The
/// cell triple `(GridName, CellX, CellY)` is unique inside one document.
struct FSaveCellDelta
{
	std::int32_t           CellX    = 0;
	std::int32_t           CellY    = 0;
	std::string            GridName;
	std::uint32_t          Revision = 0;
	std::vector<std::byte> Payload;
};

/// @brief A complete save document.
///
/// `SchemaVersion` is the game-side schema of the content; the container header carries it and the
/// migration pipeline rewrites it as it walks `From -> To` edges.
struct FSaveDocument
{
	std::uint32_t               SchemaVersion   = 1;
	std::string                 WorldName;
	double                      PlayTimeSeconds = 0.0;
	std::vector<FSaveSection>   Sections;
	std::vector<FSaveCellDelta> CellDeltas;
};

/// @brief One migration step: rewrites `InOutDoc` from version `FromVersion` to `ToVersion`.
///
/// A plain C function pointer on purpose: it is trivially copyable, has no ownership question across a
/// DLL boundary and can be registered from a static initializer. Return `false` (and fill `OutError`)
/// to abort the load -- the service then reports that error and leaves `OutDoc` untouched.
using FSaveMigrationFn = bool (*)(FSaveDocument& InOutDoc, std::string& OutError);

/// @brief The versioned save container service (implemented by the anonymous `GameplaySave.dll`).
///
/// Thread model: the migration table is guarded by a shared mutex; a load COPIES the table before it runs
/// any migration step, so a migration function may freely call back into the service.
class IGameplaySaveService
{
public:
	virtual ~IGameplaySaveService() = default;

	// ── Migration pipeline ─────────────────────────────────────────────────────────────────────

	/// @brief Registers one ascending migration edge (`FromVersion < ToVersion`).
	///
	/// @return `false` for a null function pointer, a non-ascending edge, or a duplicate edge (the same
	///         `From -> To` pair may only be registered once).
	virtual bool RegisterMigration(std::uint32_t FromVersion, std::uint32_t ToVersion,
		FSaveMigrationFn Fn) = 0;

	/// @brief Drops every registered migration (the document format itself is unaffected).
	virtual void ClearMigrations() = 0;

	[[nodiscard]] virtual std::size_t GetMigrationCount() const = 0;

	// ── Encoding ───────────────────────────────────────────────────────────────────────────────

	/// @brief Encodes `Doc` into the `MSAV` container (magic + format + schema + SHA-256 + payload).
	///
	/// `OutBytes` is cleared first, so a caller may reuse the buffer.
	/// @return `false` (and an empty `OutBytes`) when the document cannot be represented exactly: a
	///         non-finite `PlayTimeSeconds`, a duplicate section name, a duplicate entry key inside one
	///         section, or a duplicate `(GridName, CellX, CellY)` cell triple.
	[[nodiscard]] virtual bool SerializeToBytes(const FSaveDocument& Doc,
		std::vector<std::byte>& OutBytes) const = 0;

	/// @brief Decodes a container, validating it and migrating it to `TargetSchemaVersion`.
	///
	/// Validation order: length, magic, format version, SHA-256 digest, payload structure, then the
	/// migration chain. Any failure answers `false` with a human-readable `OutError` and leaves `OutDoc`
	/// UNTOUCHED (the document is built aside and moved in only on success).
	///
	/// Migration: starting at the header schema version, the service repeatedly applies the registered
	/// edge with the SMALLEST `ToVersion` greater than the current one, so the chain is a pure function of
	/// the registered edges. A document already at `TargetSchemaVersion` is returned unchanged; a
	/// document ABOVE the target is refused (there is no downgrade path).
	virtual bool DeserializeFromBytes(std::span<const std::byte> Bytes, FSaveDocument& OutDoc,
		std::uint32_t TargetSchemaVersion, std::string& OutError) = 0;

	/// @brief Lower-case hex SHA-256 of the canonical payload, i.e. the exact digest stored in the header.
	///
	/// A caller can therefore verify "does this document still hash to what the file carries?" without
	/// re-reading the file. An empty string means the document cannot be serialized at all.
	[[nodiscard]] virtual std::string ComputeDocumentHash(const FSaveDocument& Doc) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the save service (`nullptr` when `GameplaySave` is absent).
[[nodiscard]] inline IGameplaySaveService* GetGameplaySaveService() noexcept
{
	return GetService<IGameplaySaveService>();
}

static_assert(KGameplaySaveHeaderBytes == 4 + 4 + 4 + KGameplaySaveDigestBytes,
	"The documented header layout must stay 4 magic + 4 format + 4 schema + 32 digest bytes");
static_assert(sizeof(std::byte) == 1,
	"The container is a byte stream: std::byte must stay exactly one octet");

} // namespace Maho
