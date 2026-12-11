/// @file
/// @brief Pure interface for the TYPED TABULAR DATA mechanism (`IDataTableService`): typed row tables,
///        deterministic row lookup, sampled curves and generic key/value data assets, all reachable
///        through a byte-exact JSON round trip.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party.** No CSV / SQLite / yaml-cpp / rapidjson: the JSON reader and writer are
///     implemented inside `DataTable.dll`, so `dumpbin /DEPENDENTS` stays at MahoCore + CRT.
///   - **ZERO unsafe union.** `FDataCellValue` keeps one plain member per payload and a `Type`
///     discriminator, so a copy / move / reset is always well defined and a cell can never be read
///     through the wrong member. It is a *value* with full value semantics, not a tagged byte blob.
///   - **ZERO app assumption.** A table is a name, a column schema, rows and cells. Nothing here names
///     a world, an actor or a renderer, so the service installs in a CLI / cook process exactly like it
///     does inside the game.
///   - **Determinism.** Rows are stored in a name-ordered map, curves are stored with keys sorted by
///     `Time`, asset fields are stored sorted by `FieldName`, and every exporter emits a canonical key
///     order -- `export -> import -> export` is byte-identical, and no iteration order ever depends on
///     a hash table.
///   - **Curve sampling is a closed-form contract.** `Constant` / `Linear` / `CubicHermite` inside the
///     key span and `Clamp` / `Cycle` / `Linear` outside it, with the exact formulas documented on
///     `IDataTableService::EvaluateCurve` -- no hidden smoothing, no key-frame guessing.
///
/// @note Every classification enum and every discriminator field in this header carries the `Type`
///       suffix, including the cell discriminator and the curve / extrapolation policies.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief A 128-bit GUID-shaped identity: two 64-bit halves, no byte-order dependence anywhere.
struct FDataGuid
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }

	[[nodiscard]] constexpr bool operator==(const FDataGuid&) const noexcept = default;
	[[nodiscard]] constexpr auto operator<=>(const FDataGuid&) const noexcept = default;
};

/// @brief The payload type of one column / one cell.
///
/// The ordinal order is FROZEN because a script binding may pack it into a number.
enum class EDataColumnType : std::uint8_t
{
	Int64  = 0,
	Float  = 1,
	Double = 2,
	Bool   = 3,
	String = 4,
	Vec3   = 5,
	TagId  = 6,
	Guid   = 7,
};

/// @brief One cell: a `Type` discriminator plus one plain member per payload (no union, no aliasing).
///
/// Only the member selected by `Type` is meaningful; every other member keeps its default. A copy or a
/// move therefore copies well-defined values, which is exactly what an ABI-crossing value type needs.
/// Use the `Make...` factories rather than filling the fields by hand: they keep `Type` and payload in
/// sync, which is the only invariant the service requires.
struct FDataCellValue
{
	EDataColumnType Type = EDataColumnType::Int64;

	std::int64_t  Int64Value  = 0;
	float         FloatValue  = 0.0f;
	double        DoubleValue = 0.0;
	bool          BoolValue   = false;
	std::string   StringValue;
	FVec3         VecValue{};
	std::uint64_t TagValue    = 0;
	FDataGuid     GuidValue{};

	[[nodiscard]] static FDataCellValue MakeInt64(std::int64_t Value)
	{
		FDataCellValue Cell;
		Cell.Type       = EDataColumnType::Int64;
		Cell.Int64Value = Value;
		return Cell;
	}

	[[nodiscard]] static FDataCellValue MakeFloat(float Value)
	{
		FDataCellValue Cell;
		Cell.Type       = EDataColumnType::Float;
		Cell.FloatValue = Value;
		return Cell;
	}

	[[nodiscard]] static FDataCellValue MakeDouble(double Value)
	{
		FDataCellValue Cell;
		Cell.Type        = EDataColumnType::Double;
		Cell.DoubleValue = Value;
		return Cell;
	}

	[[nodiscard]] static FDataCellValue MakeBool(bool Value)
	{
		FDataCellValue Cell;
		Cell.Type      = EDataColumnType::Bool;
		Cell.BoolValue = Value;
		return Cell;
	}

	[[nodiscard]] static FDataCellValue MakeString(std::string Value)
	{
		FDataCellValue Cell;
		Cell.Type        = EDataColumnType::String;
		Cell.StringValue = std::move(Value);
		return Cell;
	}

	[[nodiscard]] static FDataCellValue MakeVec3(const FVec3& Value)
	{
		FDataCellValue Cell;
		Cell.Type     = EDataColumnType::Vec3;
		Cell.VecValue = Value;
		return Cell;
	}

	[[nodiscard]] static FDataCellValue MakeTagId(std::uint64_t Value)
	{
		FDataCellValue Cell;
		Cell.Type     = EDataColumnType::TagId;
		Cell.TagValue = Value;
		return Cell;
	}

	[[nodiscard]] static FDataCellValue MakeGuid(const FDataGuid& Value)
	{
		FDataCellValue Cell;
		Cell.Type      = EDataColumnType::Guid;
		Cell.GuidValue = Value;
		return Cell;
	}

	/// @brief Type-directed equality: only the payload selected by `Type` is compared.
	[[nodiscard]] bool operator==(const FDataCellValue& Other) const
	{
		if (Type != Other.Type)
		{
			return false;
		}

		bool bEqual = false;
		switch (Type)
		{
		case EDataColumnType::Int64:
			bEqual = Int64Value == Other.Int64Value;
			break;
		case EDataColumnType::Float:
			bEqual = FloatValue == Other.FloatValue;
			break;
		case EDataColumnType::Double:
			bEqual = DoubleValue == Other.DoubleValue;
			break;
		case EDataColumnType::Bool:
			bEqual = BoolValue == Other.BoolValue;
			break;
		case EDataColumnType::String:
			bEqual = StringValue == Other.StringValue;
			break;
		case EDataColumnType::Vec3:
			bEqual = VecValue.X == Other.VecValue.X && VecValue.Y == Other.VecValue.Y
				&& VecValue.Z == Other.VecValue.Z;
			break;
		case EDataColumnType::TagId:
			bEqual = TagValue == Other.TagValue;
			break;
		case EDataColumnType::Guid:
			bEqual = GuidValue == Other.GuidValue;
			break;
		}
		return bEqual;
	}
};

/// @brief One column of a table: the name a row cell is addressed by plus the type it must carry.
struct FDataTableColumnDesc
{
	std::string     ColumnName;
	EDataColumnType Type = EDataColumnType::Int64;
};

/// @brief One row: its name (unique inside a table) and one cell per column, in column order.
struct FDataTableRow
{
	std::string                 RowName;
	std::vector<FDataCellValue> Cells;
};

/// @brief A complete table registration: name, column schema and the rows to insert.
struct FDataTableDesc
{
	std::string                       TableName;
	std::vector<FDataTableColumnDesc> Columns;
	std::vector<FDataTableRow>        Rows;
};

/// @brief How a curve interpolates INSIDE one key segment (the segment is governed by its LEFT key).
///
/// `CubicHermite` uses the standard two-point cubic Hermite form with the tangents scaled by the segment
/// duration, so a tangent is a true slope (per second), not an abstract weight.
enum class ECurveInterpType : std::uint8_t
{
	Constant     = 0,
	Linear       = 1,
	CubicHermite = 2,
};

/// @brief How a curve behaves OUTSIDE its key span.
enum class EExtrapolationType : std::uint8_t
{
	Clamp  = 0, ///< hold the first / last key value
	Cycle  = 1, ///< wrap the time back into the span (or into `CyclePeriod` when it is positive)
	Linear = 2, ///< continue with the boundary key's tangent
};

/// @brief One curve key: time, value and the two tangents a Hermite segment reads.
///
/// `ArriveTangent` is the slope arriving at this key from the left, `LeaveTangent` the slope leaving it
/// to the right. `InterpType` governs the segment that STARTS at this key.
struct FCurveKey
{
	double           Time          = 0.0;
	double           Value         = 0.0;
	double           ArriveTangent = 0.0;
	double           LeaveTangent  = 0.0;
	ECurveInterpType InterpType    = ECurveInterpType::Linear;
};

/// @brief One named curve: its keys (sorted by `Time` on registration) and its extrapolation policy.
struct FCurveDesc
{
	std::string            CurveName;
	EExtrapolationType     ExtrapolationType = EExtrapolationType::Clamp;
	double                 CyclePeriod       = 0.0; ///< `<= 0` means "the key span is the period"
	double                 DefaultValue      = 0.0; ///< answer for a curve with no keys
	std::vector<FCurveKey> Keys;
};

/// @brief One field of a data asset: a name plus a typed value.
struct FDataFieldEntry
{
	std::string    FieldName;
	FDataCellValue Value;
};

/// @brief A generic data asset record: a name, a classification string and an ordered field table.
///
/// `Fields` is stored sorted by `FieldName` on registration, so a lookup, an export and a hash are all
/// order-independent.
struct FDataAssetRecord
{
	std::string                  Name;
	std::string                  AssetType;
	std::vector<FDataFieldEntry> Fields;
};

/// @brief The typed tabular data service (implemented by the anonymous `DataTable.dll`).
///
/// Thread model: mutations take an exclusive lock, every query takes the shared lock exactly ONCE (no
/// helper ever re-acquires it), so concurrent sampling is safe while a table is hot-swapped.
///
/// Hot-swap contract: `RegisterTable` / `RegisterCurve` / `RegisterDataAsset` REPLACE an existing record
/// of the same name (that is what "hot reload a `.mtable`" means), and they are all-or-nothing: a
/// rejected registration leaves the previous record fully intact.
class IDataTableService
{
public:
	virtual ~IDataTableService() = default;

	// ── Row tables ─────────────────────────────────────────────────────────────────────────────

	/// @brief Registers (or hot-swaps) one table.
	/// @return `false` for an empty table name, an empty / duplicate column name, a duplicate row name,
	///         a cell count that does not match the column count, a cell whose `Type` disagrees with its
	///         column, or a non-finite numeric cell.
	[[nodiscard]] virtual bool RegisterTable(const FDataTableDesc& Desc) = 0;

	/// @brief Copies one row out by name. The copy is what crosses the ABI: no internal pointer escapes.
	[[nodiscard]] virtual bool FindRow(std::string_view TableName, std::string_view RowName,
		FDataTableRow& OutRow) const = 0;

	/// @brief Row count of a table (`0` for an unknown table).
	[[nodiscard]] virtual std::size_t GetRowCount(std::string_view TableName) const = 0;

	[[nodiscard]] virtual bool HasTable(std::string_view TableName) const = 0;

	/// @brief Removes one table. @return `true` when it existed.
	virtual bool RemoveTable(std::string_view TableName) = 0;

	/// @brief Deterministic JSON of one table (`.mtable` body), or an empty string for an unknown table.
	[[nodiscard]] virtual std::string ExportTableJson(std::string_view TableName) const = 0;

	/// @brief Parses one table document and registers it (replacing the table of the same name).
	[[nodiscard]] virtual bool ImportTableJson(std::string_view Json) = 0;

	// ── Curves ─────────────────────────────────────────────────────────────────────────────────

	/// @brief Registers (or hot-swaps) one curve.
	/// @return `false` for an empty name, a non-finite key / tangent / period, or two keys at the same
	///         `Time`. The stored key list is sorted by `Time`, so an unsorted registration is accepted.
	[[nodiscard]] virtual bool RegisterCurve(const FCurveDesc& Desc) = 0;

	/// @brief Samples a curve at `Time` (`0.0` for an unknown curve).
	///
	/// Inside the key span the segment `[A, B]` containing `Time` is evaluated per `A.InterpType`:
	///   - `Constant`: `A.Value`;
	///   - `Linear`: `A.Value + (B.Value - A.Value) * u` with `u = (Time - A.Time) / (B.Time - A.Time)`;
	///   - `CubicHermite`: `h00*A.Value + h10*Dt*A.LeaveTangent + h01*B.Value + h11*Dt*B.ArriveTangent`
	///     with `Dt = B.Time - A.Time` and the standard Hermite basis
	///     `h00 = 2u^3 - 3u^2 + 1`, `h10 = u^3 - 2u^2 + u`, `h01 = -2u^3 + 3u^2`, `h11 = u^3 - u^2`.
	/// Outside the span `ExtrapolationType` decides: `Clamp` holds the boundary value, `Linear` continues
	/// with the boundary key's outgoing / incoming tangent, and `Cycle` wraps the time into the period
	/// (`CyclePeriod` when it is positive, otherwise the key span) and samples the wrapped time.
	///
	/// A curve with no keys answers `DefaultValue`; a single-key curve answers that key's value under
	/// every extrapolation type (there is no slope to continue).
	[[nodiscard]] virtual double EvaluateCurve(std::string_view CurveName, double Time) const = 0;

	[[nodiscard]] virtual bool HasCurve(std::string_view CurveName) const = 0;

	/// @brief Removes one curve. @return `true` when it existed.
	virtual bool RemoveCurve(std::string_view CurveName) = 0;

	/// @brief Deterministic JSON of one curve (`.mcurve` body), or an empty string for an unknown curve.
	[[nodiscard]] virtual std::string ExportCurveJson(std::string_view CurveName) const = 0;

	/// @brief Parses one curve document and registers it (replacing the curve of the same name).
	[[nodiscard]] virtual bool ImportCurveJson(std::string_view Json) = 0;

	// ── Data assets ────────────────────────────────────────────────────────────────────────────

	/// @brief Registers (or hot-swaps) one data asset record (`.mdata` body).
	/// @return `false` for an empty / duplicate field name or a cell whose payload is non-finite.
	[[nodiscard]] virtual bool RegisterDataAsset(const FDataAssetRecord& Record) = 0;

	/// @brief Copies one data asset out by name.
	[[nodiscard]] virtual bool FindDataAsset(std::string_view AssetName,
		FDataAssetRecord& OutRecord) const = 0;

	/// @brief Removes one data asset. @return `true` when it existed.
	virtual bool RemoveDataAsset(std::string_view AssetName) = 0;

	// ── Lifecycle ──────────────────────────────────────────────────────────────────────────────

	/// @brief Drops every table, curve and data asset (the service stays installed).
	virtual void Clear() = 0;
};

/// @brief Anonymous cross-DLL lookup of the table service (`nullptr` when `DataTable` is absent).
[[nodiscard]] inline IDataTableService* GetDataTableService() noexcept
{
	return GetService<IDataTableService>();
}

static_assert(sizeof(FDataGuid) == 16,
	"FDataGuid must stay a 16-byte {High, Low} value (memcpy-safe across the ABI)");
static_assert(std::is_trivially_copyable_v<FDataGuid> && std::is_trivially_copyable_v<FCurveKey>,
	"Every fixed-layout data value that crosses the DLL boundary must stay trivially copyable");
static_assert(std::is_same_v<decltype(FDataGuid{} <=> FDataGuid{}), std::strong_ordering>,
	"FDataGuid must stay strongly ordered (a GUID column is sorted by it)");

} // namespace Maho
