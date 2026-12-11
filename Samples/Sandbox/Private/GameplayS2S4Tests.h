/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for the thirteen pure-mechanism gameplay runtime plugins
///        (`GameplayTags`, `DataTable`, `GameplaySave`, `Input`, `Camera`, `GameplayRuntime`, `Ability`,
///        `Navigation`, `AI`, `Animation`, `Audio`, `VFX`, `Sequencer`).
///
/// Contract of this file (identical for every one of the thirteen suites below):
///   1. **Install for real.** Each plugin is loaded by the anonymous `Maho::FModuleManager` from its
///      own `.dll` -- never linked, never stubbed -- and the suite asserts that its service resolves
///      across the DLL boundary while every *other* plugin service is still absent. That is what makes
///      "zero cross-plugin dependency" a measurable property instead of a comment.
///   2. **Grade the mechanism, not a smoke test.** Every solver / state machine / deterministic
///      algorithm the plugin's public header documents is driven with a value the test computes
///      independently (a closed form, an oracle loop, a round trip, a monotonicity property), and the
///      result is asserted with an explicit tolerance.
///   3. **Uninstall cleanly.** Every suite finishes with `Modules.Uninstall(...)` and asserts that the
///      service pointer is `nullptr` and that the module manager holds zero modules, so no service is
///      left dangling across the next suite.
///   4. **No `#pragma warning` and no helper that hides a failure.** `Expect(...)` from `Main.cpp` is
///      the only reporting primitive; a suite never swallows a `false` return silently.
///
/// The last suite -- `TestGameplayS2S4EndToEndSlice` -- installs ALL THIRTEEN plugins at once and runs
/// one complete miniature action slice (input -> ability -> cue -> VFX + audio -> AI chase -> navmesh
/// path -> animation + notify -> camera -> timeline -> save -> load -> verify) before unloading them.
#pragma once

#include <AI/IAI.h>
#include <Ability/IAbility.h>
#include <Animation/AnimationTypes.h>
#include <Animation/AnimGraphIR.h>
#include <Animation/IAnimation.h>
#include <Asset/IAsset.h>
#include <Audio/IAudio.h>
#include <Camera/ICamera.h>
#include <Core/MahoCore.h>
#include <DataTable/IDataTable.h>
#include <GameplayRuntime/IGameplayRuntime.h>
#include <GameplaySave/IGameplaySave.h>
#include <GameplayTags/IGameplayTags.h>
#include <Input/IInput.h>
#include <Math/IMath.h>
#include <Navigation/INavigation.h>
#include <Physics/IPhysics.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Sequencer/ISequencer.h>
#include <VFX/IVFX.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxGameplay
{

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Shared, dependency-free helpers. Everything here is deliberately small and explicit: a test that
// needs a tolerance says so, and a test that needs byte equality uses `GpSameBytes`.
// ═════════════════════════════════════════════════════════════════════════════════════════════════

namespace Detail
{

[[nodiscard]] inline bool GpNear(double Left, double Right, double Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool GpNear(float Left, float Right, float Tolerance) noexcept
{
	return std::fabs(Left - Right) <= Tolerance;
}

[[nodiscard]] inline bool GpFinite(const Maho::FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] inline bool GpNearVec(const Maho::FVec3& Left, const Maho::FVec3& Right,
	float Tolerance) noexcept
{
	return GpNear(Left.X, Right.X, Tolerance) && GpNear(Left.Y, Right.Y, Tolerance)
		&& GpNear(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] inline bool GpSameBytes(const void* Left, const void* Right, std::size_t Bytes) noexcept
{
	return Bytes == 0u || std::memcmp(Left, Right, Bytes) == 0;
}

/// @brief The 4-vector length of a quaternion (1.0 for a unit rotation).
[[nodiscard]] inline float GpQuatLength(const Maho::FQuat& Value) noexcept
{
	return std::sqrt(Maho::DotQuat(Value, Value));
}

/// @brief Angle of the rotation that takes `Left` to `Right` (radians, shortest path).
[[nodiscard]] inline float GpQuatAngle(const Maho::FQuat& Left, const Maho::FQuat& Right) noexcept
{
	const Maho::FQuat A = Left.Normalized();
	const Maho::FQuat B = Right.Normalized();
	float Dot = Maho::DotQuat(A, B);
	Dot       = std::clamp(Dot, -1.0f, 1.0f);
	return 2.0f * std::acos(std::fabs(Dot));
}

/// @brief Installs exactly one plugin and proves it came up.
[[nodiscard]] inline bool GpInstallOne(Maho::FModuleManager& Modules, std::string_view Name)
{
	const std::array<std::string_view, 1> Batch{ Name };
	return Modules.InstallBatch(Batch) && Modules.IsInstalled(Name);
}

/// @brief Uninstalls exactly one plugin and proves the whole manager is empty afterwards.
[[nodiscard]] inline bool GpUninstallOne(Maho::FModuleManager& Modules, std::string_view Name)
{
	return Modules.Uninstall(Name) && Modules.InstalledCount() == 0u;
}

/// @brief A deliberately non-trivial 64-bit mixer used to build reproducible pseudo-random inputs.
[[nodiscard]] inline std::uint32_t GpMix32(std::uint32_t Value) noexcept
{
	Value += 0x9E3779B9u;
	Value ^= Value >> 16u;
	Value *= 0x21F0AAADu;
	Value ^= Value >> 15u;
	Value *= 0x735A2D97u;
	Value ^= Value >> 15u;
	return Value;
}

[[nodiscard]] inline float GpUnitFloat(std::uint32_t Seed) noexcept
{
	return static_cast<float>(GpMix32(Seed) >> 8u) * (1.0f / 16777216.0f);
}

} // namespace Detail

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 1) GameplayTags -- recursive parent-chain registration, hierarchical matching, queries and a
//    byte-exact `.mtags` JSON round trip.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestGameplayTagsPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetGameplayTagService() == nullptr,
		"GameplayTags: no IGameplayTagService before the plugin is installed");
	Expect(Detail::GpInstallOne(Modules, "GameplayTags"),
		"GameplayTags: InstallBatch loaded GameplayTags.dll on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetDataTableService() == nullptr,
		"GameplayTags: zero window / GPU / sibling-plugin dependency");

	Maho::IGameplayTagService* Tags = Maho::GetGameplayTagService();
	Expect(Tags != nullptr, "GameplayTags: GetGameplayTagService() resolved across the DLL boundary");
	if (Tags == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── recursive parent-chain registration ──────────────────────────────────────────────────────
	const Maho::FGameplayTag Stunned = Tags->RegisterTag("State.Combat.Stunned");
	Expect(Stunned.IsValid() && Stunned.Id == Maho::MakeGameplayTagId("State.Combat.Stunned"),
		"GameplayTags: HARD: a registered tag carries the FNV-1a identity of its full dot path");
	Expect(Tags->GetRegisteredTagCount() == 3u,
		"GameplayTags: registering `State.Combat.Stunned` recursively registered `State` and "
		"`State.Combat` too (3 tags, not 1)");

	const Maho::FGameplayTag State       = Tags->FindTag("State");
	const Maho::FGameplayTag StateCombat = Tags->FindTag("State.Combat");
	Expect(State.IsValid() && StateCombat.IsValid(),
		"GameplayTags: every ancestor of a registered path is itself a registered tag");
	Expect(Tags->GetTagName(Stunned) == "State.Combat.Stunned"
			&& Tags->GetTagName(StateCombat) == "State.Combat",
		"GameplayTags: GetTagName() returns the exact dotted path of the tag");
	Expect(Tags->GetParentTag(Stunned) == StateCombat
			&& Tags->GetParentTag(StateCombat) == State,
		"GameplayTags: GetParentTag() walks up exactly one segment");
	Expect(!Tags->GetParentTag(State).IsValid(),
		"GameplayTags: a root tag has no parent (invalid tag, not a self reference)");
	Expect(Tags->FindTag("State.Combat") == StateCombat && !Tags->FindTag("State.Magic").IsValid(),
		"GameplayTags: FindTag() never registers anything and reports an unknown path as invalid");
	Expect(Tags->GetTagName(Maho::FGameplayTag{}) .empty() && !Tags->GetParentTag(Maho::FGameplayTag{}).IsValid(),
		"GameplayTags: the invalid tag answers an empty name / invalid parent");

	// Registering the same path twice must not grow the set.
	Expect(Tags->RegisterTag("State.Combat.Stunned") == Stunned && Tags->GetRegisteredTagCount() == 3u,
		"GameplayTags: re-registering an existing path is idempotent (the set does not grow)");

	// ── path validation (reject, never sanitize) ─────────────────────────────────────────────────
	const std::string TooDeep(300u, 'A');
	Expect(!Tags->RegisterTag("").IsValid() && !Tags->RegisterTag(".").IsValid()
			&& !Tags->RegisterTag("A..B").IsValid() && !Tags->RegisterTag(".A").IsValid()
			&& !Tags->RegisterTag("A.").IsValid() && !Tags->RegisterTag("A B").IsValid()
			&& !Tags->RegisterTag("A\"B").IsValid() && !Tags->RegisterTag("A\\B").IsValid()
			&& !Tags->RegisterTag(TooDeep).IsValid(),
		"GameplayTags: empty / doubled-dot / leading-dot / trailing-dot / space / quote / backslash / "
		">256 path is REJECTED instead of silently sanitized");
	Expect(Tags->GetRegisteredTagCount() == 3u,
		"GameplayTags: a rejected path mutated nothing");

	// ── hierarchical (parent-chain) matching ────────────────────────────────────────────────────
	Expect(Tags->MatchesTag(Stunned, Stunned) && Tags->MatchesTag(Stunned, StateCombat)
			&& Tags->MatchesTag(Stunned, State),
		"GameplayTags: MatchesTag() is true for the tag itself and for every ancestor");
	Expect(Tags->MatchesTag(State, Stunned) == false,
		"GameplayTags: matching is DIRECTIONAL -- a parent does not match its child");
	Expect(Tags->MatchesTag(Stunned, Maho::FGameplayTag{}) == false
			&& Tags->MatchesTag(Maho::FGameplayTag{}, State) == false,
		"GameplayTags: the invalid tag never matches anything");

	const Maho::FGameplayTag Ability = Tags->RegisterTag("Ability.Skill.Fireball");
	const Maho::FGameplayTag Root    = Tags->RegisterTag("Ability");
	Expect(Tags->MatchesTag(Ability, Root) && !Tags->MatchesTag(Ability, State),
		"GameplayTags: a second hierarchy (`Ability.Skill.Fireball`) matches only its own chain");

	// The prefix rule must NOT be a naive string prefix: `State` must not match `Statement`.
	const Maho::FGameplayTag Statement = Tags->RegisterTag("Statement");
	Expect(!Tags->MatchesTag(Statement, State),
		"GameplayTags: HARD: matching is a parent-chain walk, not a string prefix test "
		"(`Statement` does not match `State`)");

	// ── ordered, unique containers ──────────────────────────────────────────────────────────────
	Maho::FGameplayTagContainer Owned;
	Owned.AddTag(Stunned);
	Owned.AddTag(State);
	Owned.AddTag(Ability);
	Owned.AddTag(Stunned); // duplicate: ignored
	Expect(Owned.Count() == 3u, "GameplayTags: the container de-duplicates on insert");
	Expect(Owned.GetTags().size() == 3u
			&& std::is_sorted(Owned.GetTags().begin(), Owned.GetTags().end(),
				[](Maho::FGameplayTag Left, Maho::FGameplayTag Right) noexcept
				{ return Left.Id < Right.Id; })
			&& Owned.HasTagExact(State) && Owned.HasTagExact(Stunned) && Owned.HasTagExact(Ability),
		"GameplayTags: the container keeps its tags SORTED by identity (deterministic iteration)");
	Expect(Owned.HasTagExact(State) && !Owned.HasTagExact(StateCombat),
		"GameplayTags: HasTagExact() is exact membership, never hierarchical");
	Expect(Owned.RemoveTag(State) && !Owned.RemoveTag(State) && Owned.Count() == 2u,
		"GameplayTags: RemoveTag() reports whether the tag was actually there");

	Maho::FGameplayTagContainer Required;
	Required.AddTag(State);
	Expect(Tags->ContainerMatchesAny(Owned, Required),
		"GameplayTags: ContainerMatchesAny() is hierarchical on the required side "
		"(owned `State.Combat.Stunned` satisfies required `State`)");
	Required.AddTag(StateCombat);
	Expect(Tags->ContainerMatchesAll(Owned, Required),
		"GameplayTags: ContainerMatchesAll() is satisfied because one owned tag matches both "
		"requirements hierarchically");
	Required.AddTag(Maho::FGameplayTag{});
	Expect(Tags->ContainerMatchesAll(Owned, Required) && Required.Count() == 2u,
		"GameplayTags: an invalid tag never enters a container, so it cannot poison a query");
	Expect(Tags->ContainerMatchesAll(Owned, Maho::FGameplayTagContainer{}),
		"GameplayTags: an EMPTY requirement set is satisfied (the documented vacuous truth)");

	// ── declarative queries (three expression types) ────────────────────────────────────────────
	Maho::FGameplayTagQuery Query;
	Query.ExprType = Maho::EGameplayTagQueryExprType::AnyTagsMatch;
	Query.Tags.AddTag(Root);
	Expect(Tags->EvaluateQuery(Owned, Query),
		"GameplayTags: AnyTagsMatch fires on one hierarchical hit");
	Query.Tags.Clear();
	Query.Tags.AddTag(State);
	Query.Tags.AddTag(Root);
	Expect(Tags->EvaluateQuery(Owned, Query), "GameplayTags: AnyTagsMatch needs only one of two");
	Query.ExprType = Maho::EGameplayTagQueryExprType::AllTagsMatch;
	Expect(Tags->EvaluateQuery(Owned, Query), "GameplayTags: AllTagsMatch needs both");
	Query.Tags.AddTag(Tags->RegisterTag("Skill"));
	Expect(!Tags->EvaluateQuery(Owned, Query),
		"GameplayTags: AllTagsMatch is false as soon as one requirement is missing");
	Query.ExprType = Maho::EGameplayTagQueryExprType::NoTagsMatch;
	Expect(!Tags->EvaluateQuery(Owned, Query),
		"GameplayTags: HARD: NoTagsMatch is false while ANY requirement still matches (State and "
		"Ability are both satisfied)");
	Query.Tags.Clear();
	Query.Tags.AddTag(Tags->FindTag("Skill"));
	Expect(Tags->EvaluateQuery(Owned, Query),
		"GameplayTags: NoTagsMatch is the exact inverse once no requirement matches");

	Maho::FGameplayTagQuery EmptyQuery;
	EmptyQuery.ExprType = Maho::EGameplayTagQueryExprType::AnyTagsMatch;
	Expect(!Tags->EvaluateQuery(Owned, EmptyQuery),
		"GameplayTags: an empty AnyTagsMatch query matches nothing (no accidental always-true gate)");
	EmptyQuery.ExprType = Maho::EGameplayTagQueryExprType::AllTagsMatch;
	Expect(Tags->EvaluateQuery(Owned, EmptyQuery), "GameplayTags: an empty AllTagsMatch is true");

	// ── `.mtags` JSON round trip (byte-exact) ───────────────────────────────────────────────────
	const std::string FirstExport = Tags->ExportTagsJson();
	Expect(FirstExport.find("FormatVersion") != std::string::npos
			&& FirstExport.find("State.Combat.Stunned") != std::string::npos
			&& !FirstExport.empty() && FirstExport.back() == '\n',
		"GameplayTags: the exported document names its format version, its tags and ends in a newline");

	const std::string SecondExport = Tags->ExportTagsJson();
	Expect(FirstExport == SecondExport,
		"GameplayTags: HARD: two exports of the same set are BYTE-IDENTICAL");

	Tags->Clear();
	Expect(Tags->GetRegisteredTagCount() == 0u && Tags->ExportTagsJson().find("State") == std::string::npos,
		"GameplayTags: Clear() really empties the registered set");
	Expect(Tags->ImportTagsJson(FirstExport) && Tags->GetRegisteredTagCount() > 0u,
		"GameplayTags: the exported document imports back");
	Expect(Tags->ExportTagsJson() == FirstExport,
		"GameplayTags: HARD: export -> import -> export is BYTE-IDENTICAL (no key-order drift)");
	Expect(Tags->FindTag("State.Combat.Stunned") == Stunned,
		"GameplayTags: the re-imported tag has the same deterministic identity");

	// A malformed document must fail closed and leave the current set untouched.
	const std::size_t CountBefore = Tags->GetRegisteredTagCount();
	Expect(!Tags->ImportTagsJson("{ not json") && !Tags->ImportTagsJson("[]")
			&& !Tags->ImportTagsJson("{\"FormatVersion\": 99, \"Tags\": []}"),
		"GameplayTags: malformed / wrong-shape / future-version documents are rejected");
	Expect(Tags->GetRegisteredTagCount() == CountBefore,
		"GameplayTags: HARD: a rejected import leaves the live tag set completely untouched");
	Expect(!Tags->ImportTagsJson("{\"FormatVersion\": 1, \"Tags\": [\"Bad Path\"]}"),
		"GameplayTags: a document containing an illegal path is rejected as a whole");

	// A large set still exports deterministically (sorted, so insertion order cannot leak).
	for (std::uint32_t Slot = 0u; Slot < 200u; ++Slot)
	{
		const std::string Path = "Bulk.N" + std::to_string(Slot);
		(void)Tags->RegisterTag(Path);
	}
	const std::string BulkA = Tags->ExportTagsJson();
	const std::string BulkB = Tags->ExportTagsJson();
	Expect(BulkA == BulkB && BulkA.size() > FirstExport.size(),
		"GameplayTags: a 200-tag set exports deterministically and grows the document");

	Expect(Detail::GpUninstallOne(Modules, "GameplayTags") && Maho::GetGameplayTagService() == nullptr,
		"GameplayTags: the module uninstalled cleanly (service withdrawn, zero dangling pointer)");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 2) DataTable -- eight column types (Int64 precision included), three interpolations x three
//    extrapolations, dictionary-ordered data assets and a byte-exact JSON round trip.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestDataTablePlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "DataTable"),
		"DataTable: InstallBatch loaded DataTable.dll on its own");
	Maho::IDataTableService* Tables = Maho::GetDataTableService();
	Expect(Tables != nullptr && Maho::GetGameplayTagService() == nullptr,
		"DataTable: the service resolved and no sibling gameplay service exists");
	if (Tables == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── 8 column types, one row, with the Int64 and Double precision cases ─────────────────────
	constexpr std::int64_t KBigInt  = std::numeric_limits<std::int64_t>::max();
	constexpr std::int64_t KNegInt  = std::numeric_limits<std::int64_t>::min();
	const Maho::FDataGuid  Guid{ 0x1122334455667788ull, 0x99AABBCCDDEEFF00ull };
	const Maho::FVec3      Vec{ 1.5f, -2.25f, 3.75f };

	Maho::FDataTableDesc Table;
	Table.TableName = "Spells";
	Table.Columns   = {
		{ "Damage", Maho::EDataColumnType::Int64 },
		{ "Ratio", Maho::EDataColumnType::Float },
		{ "Precise", Maho::EDataColumnType::Double },
		{ "bFriendly", Maho::EDataColumnType::Bool },
		{ "DisplayName", Maho::EDataColumnType::String },
		{ "Offset", Maho::EDataColumnType::Vec3 },
		{ "TagId", Maho::EDataColumnType::TagId },
		{ "Guid", Maho::EDataColumnType::Guid },
	};

	Maho::FDataTableRow Fireball;
	Fireball.RowName = "Fireball";
	Fireball.Cells   = {
		Maho::FDataCellValue::MakeInt64(KBigInt),
		Maho::FDataCellValue::MakeFloat(1.5f),
		Maho::FDataCellValue::MakeDouble(2.25),
		Maho::FDataCellValue::MakeBool(true),
		Maho::FDataCellValue::MakeString("Fireball \"A\"\nline"),
		Maho::FDataCellValue::MakeVec3(Vec),
		Maho::FDataCellValue::MakeTagId(Maho::MakeGameplayTagId("Ability.Skill.Fireball")),
		Maho::FDataCellValue::MakeGuid(Guid),
	};

	Maho::FDataTableRow Frostbolt;
	Frostbolt.RowName = "Frostbolt";
	Frostbolt.Cells   = {
		Maho::FDataCellValue::MakeInt64(KNegInt),
		Maho::FDataCellValue::MakeFloat(-0.5f),
		Maho::FDataCellValue::MakeDouble(-1.0e-9),
		Maho::FDataCellValue::MakeBool(false),
		Maho::FDataCellValue::MakeString(""),
		Maho::FDataCellValue::MakeVec3(Maho::FVec3{ 0.0f, 0.0f, 0.0f }),
		Maho::FDataCellValue::MakeTagId(0ull),
		Maho::FDataCellValue::MakeGuid(Maho::FDataGuid{}),
	};

	// Rows are registered out of alphabetical order on purpose.
	Table.Rows = { Frostbolt, Fireball };
	Expect(Tables->RegisterTable(Table), "DataTable: an 8-column table with two rows registered");
	Expect(Tables->HasTable("Spells") && Tables->GetRowCount("Spells") == 2u,
		"DataTable: the table is queryable and holds both rows");

	Maho::FDataTableRow Found;
	Expect(Tables->FindRow("Spells", "Fireball", Found) && Found.RowName == "Fireball"
			&& Found.Cells.size() == 8u,
		"DataTable: FindRow copies a whole row out");
	Expect(Found.Cells[0].Int64Value == KBigInt && Found.Cells[0].Type == Maho::EDataColumnType::Int64,
		"DataTable: HARD: INT64_MAX survives registration with every digit intact");
	Expect(Found.Cells[4].StringValue == "Fireball \"A\"\nline",
		"DataTable: a string cell keeps its quotes and newline");
	Expect(Found.Cells[5].VecValue.X == Vec.X && Found.Cells[5].VecValue.Y == Vec.Y
			&& Found.Cells[5].VecValue.Z == Vec.Z,
		"DataTable: a Vec3 cell keeps all three components exactly");
	Expect(Found.Cells[7].GuidValue == Guid,
		"DataTable: a 128-bit Guid cell round trips through the value ABI");
	Expect(!Tables->FindRow("Spells", "Missing", Found) && !Tables->FindRow("Nope", "X", Found),
		"DataTable: an unknown row / table answers false and does not invent a row");

	// ── validation is all-or-nothing ───────────────────────────────────────────────────────────
	Maho::FDataTableDesc BadTable = Table;
	BadTable.TableName             = "Bad";
	BadTable.Rows[0].Cells[0]      = Maho::FDataCellValue::MakeFloat(1.0f); // type disagrees
	Expect(!Tables->RegisterTable(BadTable), "DataTable: a cell whose type disagrees is rejected");
	Maho::FDataTableDesc BadCount = Table;
	BadCount.TableName            = "Bad2";
	BadCount.Rows[0].Cells.pop_back();
	Expect(!Tables->RegisterTable(BadCount), "DataTable: a cell count that mismatches is rejected");
	Maho::FDataTableDesc BadRow = Table;
	BadRow.TableName            = "Bad3";
	BadRow.Rows.push_back(Fireball); // duplicate row name
	Expect(!Tables->RegisterTable(BadRow), "DataTable: a duplicate row name is rejected");
	Maho::FDataTableDesc BadFinite = Table;
	BadFinite.TableName            = "Bad4";
	BadFinite.Rows[0].Cells[2]     = Maho::FDataCellValue::MakeDouble(
		std::numeric_limits<double>::quiet_NaN());
	Expect(!Tables->RegisterTable(BadFinite), "DataTable: a non-finite numeric cell is rejected");
	Expect(Tables->GetRowCount("Bad") == 0u && Tables->GetRowCount("Bad4") == 0u,
		"DataTable: no rejected registration left a partial table behind");

	// ── table JSON round trip, byte-exact ──────────────────────────────────────────────────────
	const std::string TableJson = Tables->ExportTableJson("Spells");
	Expect(!TableJson.empty() && TableJson.find("Spells") != std::string::npos,
		"DataTable: ExportTableJson emits the table document");
	Expect(Tables->ExportTableJson("Nope").empty(),
		"DataTable: an unknown table exports an empty string");
	Expect(Tables->RemoveTable("Spells") && !Tables->HasTable("Spells"),
		"DataTable: RemoveTable really removes it");
	Expect(Tables->ImportTableJson(TableJson) && Tables->GetRowCount("Spells") == 2u,
		"DataTable: the exported document imports back");
	Expect(Tables->ExportTableJson("Spells") == TableJson,
		"DataTable: HARD: export -> import -> export is BYTE-IDENTICAL");
	Expect(Tables->FindRow("Spells", "Fireball", Found) && Found.Cells[0].Int64Value == KBigInt
			&& Found.Cells[7].GuidValue == Guid && Found.Cells[5].VecValue.Z == Vec.Z,
		"DataTable: HARD: INT64_MAX / Guid / Vec3 all survive the JSON round trip exactly");

	// A hot swap replaces the record, and a rejected hot swap keeps the previous one.
	Maho::FDataTableDesc Hot = Table;
	Hot.Rows.pop_back();
	Expect(Tables->RegisterTable(Hot) && Tables->GetRowCount("Spells") == 1u,
		"DataTable: RegisterTable hot-swaps an existing table");
	Expect(!Tables->RegisterTable(BadFinite) && Tables->GetRowCount("Bad4") == 0u,
		"DataTable: a rejected hot swap leaves the previous table fully intact");

	// ── curves: 3 interpolations x 3 extrapolation policies ───────────────────────────────────
	Maho::FCurveDesc LinearCurve;
	LinearCurve.CurveName         = "Ramp";
	LinearCurve.ExtrapolationType = Maho::EExtrapolationType::Clamp;
	LinearCurve.Keys              = {
		{ 0.0, 0.0, 0.0, 2.0, Maho::ECurveInterpType::Linear },
		{ 1.0, 10.0, 2.0, 0.0, Maho::ECurveInterpType::Linear },
		{ 2.0, 10.0, 0.0, 0.0, Maho::ECurveInterpType::Linear },
	};
	Expect(Tables->RegisterCurve(LinearCurve), "DataTable: a three-key curve registered");
	Expect(Tables->HasCurve("Ramp")
			&& Detail::GpNear(Tables->EvaluateCurve("Ramp", 0.5), 5.0, 1.0e-9),
		"DataTable: Linear sampling returns the exact midpoint (0.5 -> 5.0)");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Ramp", -1.0), 0.0, 1.0e-9)
			&& Detail::GpNear(Tables->EvaluateCurve("Ramp", 9.0), 10.0, 1.0e-9),
		"DataTable: Clamp extrapolation holds the boundary values on both sides");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Ramp", 0.0), 0.0, 1.0e-9)
			&& Detail::GpNear(Tables->EvaluateCurve("Ramp", 1.0), 10.0, 1.0e-9)
			&& Detail::GpNear(Tables->EvaluateCurve("Ramp", 2.0), 10.0, 1.0e-9),
		"DataTable: sampling exactly ON a key returns that key's value");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Unknown", 3.0), 0.0, 1.0e-12),
		"DataTable: an unknown curve answers 0.0 instead of throwing");

	Maho::FCurveDesc StepCurve = LinearCurve;
	StepCurve.CurveName        = "Steps";
	StepCurve.Keys[0].InterpType = Maho::ECurveInterpType::Constant;
	StepCurve.Keys[1].InterpType = Maho::ECurveInterpType::Constant;
	Expect(Tables->RegisterCurve(StepCurve)
			&& Detail::GpNear(Tables->EvaluateCurve("Steps", 0.99), 0.0, 1.0e-9)
			&& Detail::GpNear(Tables->EvaluateCurve("Steps", 1.0), 10.0, 1.0e-9),
		"DataTable: Constant holds the LEFT key value for the whole segment, switching exactly on it");

	Maho::FCurveDesc HermiteCurve = LinearCurve;
	HermiteCurve.CurveName        = "Smooth";
	HermiteCurve.Keys[0].LeaveTangent  = 0.0;
	HermiteCurve.Keys[0].InterpType    = Maho::ECurveInterpType::CubicHermite;
	HermiteCurve.Keys[0].Value         = 0.0;
	HermiteCurve.Keys[1].Value         = 1.0;
	HermiteCurve.Keys[1].ArriveTangent = 0.0;
	HermiteCurve.Keys[1].Time          = 1.0;
	HermiteCurve.Keys[2].Time          = 2.0;
	HermiteCurve.Keys[2].Value         = 1.0;
	Expect(Tables->RegisterCurve(HermiteCurve), "DataTable: the Hermite curve registered");

	// Independent closed form: the test recomputes the documented Hermite basis itself.
	const auto Hermite = [](double U) -> double
	{
		const double H00 = 2.0 * U * U * U - 3.0 * U * U + 1.0;
		const double H01 = -2.0 * U * U * U + 3.0 * U * U;
		return H00 * 0.0 + H01 * 1.0;
	};
	const double HermiteMid = Tables->EvaluateCurve("Smooth", 0.5);
	Expect(Detail::GpNear(HermiteMid, Hermite(0.5), 1.0e-9) && Detail::GpNear(HermiteMid, 0.5, 1.0e-9),
		"DataTable: CubicHermite at u = 0.5 equals the closed-form basis (both tangents 0 -> 0.5)");
	const double HermiteQuarter = Tables->EvaluateCurve("Smooth", 0.25);
	Expect(Detail::GpNear(HermiteQuarter, Hermite(0.25), 1.0e-9) && HermiteQuarter < HermiteMid,
		"DataTable: CubicHermite at u = 0.25 matches the basis and stays below the midpoint");
	double Previous = -1.0;
	bool   bMonotone = true;
	for (int Step = 0; Step <= 20; ++Step)
	{
		const double Value = Tables->EvaluateCurve("Smooth", static_cast<double>(Step) * 0.05);
		bMonotone          = bMonotone && Value >= Previous - 1.0e-12;
		Previous           = Value;
	}
	Expect(bMonotone, "DataTable: the Hermite segment is monotonically increasing over its span");

	Maho::FCurveDesc LinearExtrapolation = HermiteCurve;
	LinearExtrapolation.CurveName        = "Extend";
	LinearExtrapolation.ExtrapolationType = Maho::EExtrapolationType::Linear;
	Expect(Tables->RegisterCurve(LinearExtrapolation), "DataTable: the linear-extrapolation curve registered");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Extend", -1.0), 0.0,
			1.0e-9 * std::max(1.0, std::fabs(LinearExtrapolation.Keys[0].LeaveTangent))),
		"DataTable: Linear extrapolation continues with the first key's LEAVE tangent going left");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Extend", 3.0), 1.0,
			1.0e-9 * std::max(1.0, std::fabs(LinearExtrapolation.Keys[2].ArriveTangent))),
		"DataTable: Linear extrapolation continues with the last key's ARRIVE tangent going right");

	Maho::FCurveDesc CycleCurve = LinearCurve;
	CycleCurve.CurveName        = "Loop";
	CycleCurve.ExtrapolationType = Maho::EExtrapolationType::Cycle;
	CycleCurve.CyclePeriod       = 2.0;
	Expect(Tables->RegisterCurve(CycleCurve), "DataTable: the cycle curve registered");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Loop", 2.0), 10.0, 1.0e-9),
		"DataTable: a time still inside the key span is sampled directly, not wrapped");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Loop", 2.5), 5.0, 1.0e-9)
			&& Detail::GpNear(Tables->EvaluateCurve("Loop", 4.5), 5.0, 1.0e-9)
			&& Detail::GpNear(Tables->EvaluateCurve("Loop", -0.5), 10.0, 1.0e-9),
		"DataTable: HARD: Cycle wraps the time into CyclePeriod (2 s) -- 2.5 / 4.5 both land on 0.5, "
		"and a negative time wraps forward instead of clamping");

	Maho::FCurveDesc LongCycle = CycleCurve;
	LongCycle.CurveName        = "LongLoop";
	LongCycle.CyclePeriod      = 4.0;
	Expect(Tables->RegisterCurve(LongCycle), "DataTable: the long-period cycle curve registered");
	Expect(Detail::GpNear(Tables->EvaluateCurve("LongLoop", 2.5), 10.0, 1.0e-9)
			&& Detail::GpNear(Tables->EvaluateCurve("LongLoop", 4.5), 5.0, 1.0e-9),
		"DataTable: a period LONGER than the key span holds the last key in the gap and only wraps "
		"once the period is crossed (no invented slope)");

	Maho::FCurveDesc SingleKey;
	SingleKey.CurveName    = "OneKey";
	SingleKey.DefaultValue = -7.0;
	SingleKey.Keys         = { { 1.0, 42.0, 0.0, 5.0, Maho::ECurveInterpType::Linear } };
	Expect(Tables->RegisterCurve(SingleKey)
			&& Detail::GpNear(Tables->EvaluateCurve("OneKey", -100.0), 42.0, 1.0e-12)
			&& Detail::GpNear(Tables->EvaluateCurve("OneKey", 100.0), 42.0, 1.0e-12),
		"DataTable: a single-key curve answers that key under every time (no invented slope)");

	Maho::FCurveDesc NoKeys;
	NoKeys.CurveName    = "NoKeys";
	NoKeys.DefaultValue = -3.5;
	Expect(Tables->RegisterCurve(NoKeys)
			&& Detail::GpNear(Tables->EvaluateCurve("NoKeys", 1.0), -3.5, 1.0e-12),
		"DataTable: a key-less curve answers DefaultValue");

	// Curve validation: duplicate key time and non-finite values are rejected.
	Maho::FCurveDesc DuplicateTime = LinearCurve;
	DuplicateTime.CurveName        = "Dup";
	DuplicateTime.Keys.push_back({ 1.0, 3.0, 0.0, 0.0, Maho::ECurveInterpType::Linear });
	Expect(!Tables->RegisterCurve(DuplicateTime),
		"DataTable: two keys at the same Time are rejected");
	Maho::FCurveDesc NonFinite = LinearCurve;
	NonFinite.CurveName        = "NaN";
	NonFinite.Keys[0].Value    = std::numeric_limits<double>::infinity();
	Expect(!Tables->RegisterCurve(NonFinite), "DataTable: a non-finite key value is rejected");
	Maho::FCurveDesc Unsorted = LinearCurve;
	Unsorted.CurveName        = "Unsorted";
	Unsorted.Keys             = { LinearCurve.Keys[2], LinearCurve.Keys[0], LinearCurve.Keys[1] };
	Expect(Tables->RegisterCurve(Unsorted)
			&& Detail::GpNear(Tables->EvaluateCurve("Unsorted", 0.5), 5.0, 1.0e-9),
		"DataTable: an unsorted key list is accepted and stored sorted by Time");

	// Curve JSON round trip.
	const std::string CurveJson = Tables->ExportCurveJson("Ramp");
	Expect(!CurveJson.empty(), "DataTable: ExportCurveJson emits the curve document");
	Expect(Tables->RemoveCurve("Ramp") && !Tables->HasCurve("Ramp"), "DataTable: RemoveCurve removes it");
	Expect(Tables->ImportCurveJson(CurveJson) && Tables->HasCurve("Ramp"),
		"DataTable: the curve document imports back");
	Expect(Tables->ExportCurveJson("Ramp") == CurveJson,
		"DataTable: HARD: curve export -> import -> export is BYTE-IDENTICAL");
	Expect(Detail::GpNear(Tables->EvaluateCurve("Ramp", 0.25), 2.5, 1.0e-9),
		"DataTable: the re-imported curve still evaluates identically");

	// ── data assets are stored sorted by field name ────────────────────────────────────────────
	Maho::FDataAssetRecord Asset;
	Asset.Name      = "FireballData";
	Asset.AssetType = "Spell";
	Asset.Fields    = {
		{ "Zeta", Maho::FDataCellValue::MakeInt64(7) },
		{ "Alpha", Maho::FDataCellValue::MakeString("first") },
		{ "Mid", Maho::FDataCellValue::MakeBool(true) },
	};
	Expect(Tables->RegisterDataAsset(Asset), "DataTable: a data asset registered");
	Maho::FDataAssetRecord LoadedAsset;
	Expect(Tables->FindDataAsset("FireballData", LoadedAsset) && LoadedAsset.Fields.size() == 3u,
		"DataTable: the data asset is queryable");
	Expect(LoadedAsset.Fields[0].FieldName == "Alpha" && LoadedAsset.Fields[1].FieldName == "Mid"
			&& LoadedAsset.Fields[2].FieldName == "Zeta",
		"DataTable: HARD: data-asset fields come back in DICTIONARY (field-name) order");
	Maho::FDataAssetRecord DuplicateField = Asset;
	DuplicateField.Name                   = "BadAsset";
	DuplicateField.Fields.push_back({ "Alpha", Maho::FDataCellValue::MakeBool(false) });
	Expect(!Tables->RegisterDataAsset(DuplicateField),
		"DataTable: a duplicate field name is rejected");
	Expect(!Tables->FindDataAsset("BadAsset", LoadedAsset),
		"DataTable: the rejected asset was not stored");
	Expect(Tables->RemoveDataAsset("FireballData") && !Tables->FindDataAsset("FireballData", LoadedAsset),
		"DataTable: RemoveDataAsset removes it");

	Tables->Clear();
	Expect(!Tables->HasTable("Spells") && !Tables->HasCurve("Smooth") && !Tables->HasCurve("OneKey"),
		"DataTable: Clear() drops tables and curves while the service stays installed");

	Expect(Detail::GpUninstallOne(Modules, "DataTable") && Maho::GetDataTableService() == nullptr,
		"DataTable: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 3) GameplaySave -- SHA-256 integrity, byte-exact round trip, tamper detection (payload / schema /
//    truncation) and the `1 -> 2 -> 3` migration chain.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
namespace Detail
{

/// @brief The three migration edges the save suite registers (`1->2`, `2->3`, and a `1->3` shortcut
///        that must NEVER be taken, because the chain always picks the smallest `ToVersion`).
inline bool GpMigrateV1ToV2(Maho::FSaveDocument& Doc, std::string& OutError)
{
	(void)OutError;
	Maho::FSaveSection Section;
	Section.SectionName = "MigrationV2";
	Section.Entries.push_back(Maho::FSaveEntry{ "From", "1" });
	Doc.Sections.push_back(Section);
	return true;
}

inline bool GpMigrateV2ToV3(Maho::FSaveDocument& Doc, std::string& OutError)
{
	if (Doc.WorldName == "RejectMigration")
	{
		OutError = "the test migration refuses this document";
		return false;
	}
	for (Maho::FSaveSection& Section : Doc.Sections)
	{
		if (Section.SectionName == "MigrationV2")
		{
			Section.Entries.push_back(Maho::FSaveEntry{ "To", "3" });
		}
	}
	return true;
}

inline bool GpMigrateShortcutV1ToV3(Maho::FSaveDocument& Doc, std::string& OutError)
{
	(void)OutError;
	Doc.WorldName = "ShortcutTaken";
	return true;
}

/// @brief Full structural equality of two save documents (no `operator==` exists on purpose).
[[nodiscard]] inline bool GpSameSaveDocument(const Maho::FSaveDocument& Left,
	const Maho::FSaveDocument& Right)
{
	if (Left.SchemaVersion != Right.SchemaVersion || Left.WorldName != Right.WorldName
		|| Left.PlayTimeSeconds != Right.PlayTimeSeconds
		|| Left.Sections.size() != Right.Sections.size()
		|| Left.CellDeltas.size() != Right.CellDeltas.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.Sections.size(); ++Index)
	{
		const Maho::FSaveSection& A = Left.Sections[Index];
		const Maho::FSaveSection& B = Right.Sections[Index];
		if (A.SectionName != B.SectionName || A.Entries.size() != B.Entries.size()
			|| A.RawBlob.size() != B.RawBlob.size())
		{
			return false;
		}
		for (std::size_t Entry = 0; Entry < A.Entries.size(); ++Entry)
		{
			if (A.Entries[Entry].Key != B.Entries[Entry].Key
				|| A.Entries[Entry].Value != B.Entries[Entry].Value)
			{
				return false;
			}
		}
		if (!A.RawBlob.empty()
			&& !GpSameBytes(A.RawBlob.data(), B.RawBlob.data(), A.RawBlob.size()))
		{
			return false;
		}
	}
	for (std::size_t Index = 0; Index < Left.CellDeltas.size(); ++Index)
	{
		const Maho::FSaveCellDelta& A = Left.CellDeltas[Index];
		const Maho::FSaveCellDelta& B = Right.CellDeltas[Index];
		if (A.GridName != B.GridName || A.CellX != B.CellX || A.CellY != B.CellY
			|| A.Revision != B.Revision || A.Payload.size() != B.Payload.size())
		{
			return false;
		}
		if (!A.Payload.empty()
			&& !GpSameBytes(A.Payload.data(), B.Payload.data(), A.Payload.size()))
		{
			return false;
		}
	}
	return true;
}

/// @brief A canonical, non-trivial save document (sections / entries / deltas already in file order).
[[nodiscard]] inline Maho::FSaveDocument GpMakeSaveDocument()
{
	Maho::FSaveDocument Doc;
	Doc.SchemaVersion   = 1;
	Doc.WorldName       = "FireballArena";
	Doc.PlayTimeSeconds = 12.5;

	Maho::FSaveSection Player;
	Player.SectionName = "Player";
	Player.Entries     = {
		Maho::FSaveEntry{ "Class", "Mage" },
		Maho::FSaveEntry{ "Level", "7" },
		Maho::FSaveEntry{ "Name", "\xE7\x81\xAB\xE7\x90\x83" }, // UTF-8 bytes pass through unchanged
	};
	Player.RawBlob = { std::byte{ 0x01 }, std::byte{ 0x02 }, std::byte{ 0xFE }, std::byte{ 0xFF } };

	Maho::FSaveSection Progress;
	Progress.SectionName = "Progress";
	Progress.Entries     = { Maho::FSaveEntry{ "Quest", "Q3" } };

	Doc.Sections = { Player, Progress };

	Maho::FSaveCellDelta Cell;
	Cell.GridName = "Overworld";
	Cell.CellX    = -3;
	Cell.CellY    = 11;
	Cell.Revision = 42u;
	Cell.Payload  = { std::byte{ 0x10 }, std::byte{ 0x20 } };
	Doc.CellDeltas = { Cell };
	return Doc;
}

/// @brief Lower-case hex used to compare `ComputeDocumentHash` with the stored digest bytes.
[[nodiscard]] inline std::string GpHexLower(const std::byte* Bytes, std::size_t Count)
{
	static constexpr char KHex[] = "0123456789abcdef";
	std::string           Text;
	Text.reserve(Count * 2u);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const std::uint32_t Value = std::to_integer<std::uint32_t>(Bytes[Index]);
		Text.push_back(KHex[(Value >> 4u) & 0x0Fu]);
		Text.push_back(KHex[Value & 0x0Fu]);
	}
	return Text;
}

} // namespace Detail

inline void TestGameplaySavePlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "GameplaySave"),
		"GameplaySave: InstallBatch loaded GameplaySave.dll on its own");
	Maho::IGameplaySaveService* Save = Maho::GetGameplaySaveService();
	Expect(Save != nullptr && Maho::GetAssetService() == nullptr && Maho::GetRHI() == nullptr,
		"GameplaySave: the container service resolved with no asset / device dependency");
	if (Save == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	const Maho::FSaveDocument Document = Detail::GpMakeSaveDocument();
	std::vector<std::byte>      Bytes;
	Expect(Save->SerializeToBytes(Document, Bytes), "GameplaySave: the document serialized");
	Expect(Bytes.size() > Maho::KGameplaySaveHeaderBytes,
		"GameplaySave: the container is longer than its 44-byte header");
	Expect(std::to_integer<char>(Bytes[0]) == 'M' && std::to_integer<char>(Bytes[1]) == 'S'
			&& std::to_integer<char>(Bytes[2]) == 'A' && std::to_integer<char>(Bytes[3]) == 'V',
		"GameplaySave: the container starts with the `MSAV` magic");
	Expect(Bytes.size() >= 8u
			&& std::to_integer<std::uint32_t>(Bytes[4]) == Maho::KGameplaySaveFormatVersion,
		"GameplaySave: the header carries the current format version");

	// ── SHA-256 integrity digest ───────────────────────────────────────────────────────────────
	const std::string Hash = Save->ComputeDocumentHash(Document);
	Expect(Hash.size() == Maho::KGameplaySaveDigestBytes * 2u,
		"GameplaySave: the document hash is the 64-character hex SHA-256 digest");
	bool bLowerCaseHex = !Hash.empty();
	for (const char Character : Hash)
	{
		bLowerCaseHex = bLowerCaseHex
			&& ((Character >= '0' && Character <= '9') || (Character >= 'a' && Character <= 'f'));
	}
	Expect(bLowerCaseHex, "GameplaySave: the digest is lower-case hexadecimal");
	const std::string StoredDigest = Detail::GpHexLower(
		Bytes.data() + 12, Maho::KGameplaySaveDigestBytes);
	Expect(StoredDigest == Hash,
		"GameplaySave: HARD: ComputeDocumentHash equals the digest bytes the container stores "
		"(SHA-256 over `schema || payload`)");
	Expect(Save->ComputeDocumentHash(Document) == Hash,
		"GameplaySave: the digest is a pure function of the document (computed twice, same value)");

	// Any content change must change the digest (a digest that ignores a field is not an integrity
	// check at all).
	Maho::FSaveDocument Changed = Document;
	Changed.PlayTimeSeconds += 0.5;
	Expect(Save->ComputeDocumentHash(Changed) != Hash,
		"GameplaySave: changing the play time changes the digest");
	Maho::FSaveDocument SchemaBumped = Document;
	SchemaBumped.SchemaVersion       = 2;
	Expect(Save->ComputeDocumentHash(SchemaBumped) != Hash,
		"GameplaySave: HARD: the SCHEMA word is covered by the digest, so it cannot be edited silently");

	// ── byte-exact round trip ─────────────────────────────────────────────────────────────────
	std::vector<std::byte> BytesAgain;
	Expect(Save->SerializeToBytes(Document, BytesAgain) && BytesAgain.size() == Bytes.size()
			&& Detail::GpSameBytes(Bytes.data(), BytesAgain.data(), Bytes.size()),
		"GameplaySave: HARD: two serializations of one document are BYTE-IDENTICAL");

	Maho::FSaveDocument Loaded;
	std::string         Error = "stale";
	Expect(Save->DeserializeFromBytes(Bytes, Loaded, 1u, Error) && Error.empty(),
		"GameplaySave: the container deserialized with an empty error string");
	Expect(Detail::GpSameSaveDocument(Document, Loaded),
		"GameplaySave: HARD: the loaded document is structurally identical to the original "
		"(sections, sorted entries, UTF-8 bytes, raw blob, cell delta)");

	std::vector<std::byte> Reloaded;
	Expect(Save->SerializeToBytes(Loaded, Reloaded) && Reloaded.size() == Bytes.size()
			&& Detail::GpSameBytes(Bytes.data(), Reloaded.data(), Bytes.size()),
		"GameplaySave: HARD: serialize -> deserialize -> serialize is BYTE-IDENTICAL");

	// Canonical bytes: insertion order must not reach the file.
	Maho::FSaveDocument Shuffled = Document;
	std::reverse(Shuffled.Sections.begin(), Shuffled.Sections.end());
	for (Maho::FSaveSection& Section : Shuffled.Sections)
	{
		std::reverse(Section.Entries.begin(), Section.Entries.end());
	}
	std::vector<std::byte> ShuffledBytes;
	Expect(Save->SerializeToBytes(Shuffled, ShuffledBytes) && ShuffledBytes.size() == Bytes.size()
			&& Detail::GpSameBytes(Bytes.data(), ShuffledBytes.data(), Bytes.size()),
		"GameplaySave: HARD: a document authored in a different insertion order produces the SAME "
		"bytes (canonical section / entry / delta order)");

	// ── tamper detection: payload / schema / digest / truncation / magic / empty ───────────────
	const auto ExpectRejected = [&Save](const std::vector<std::byte>& Bad, const char* Label)
	{
		Maho::FSaveDocument Untouched;
		Untouched.SchemaVersion   = 7u;
		Untouched.WorldName       = "untouched";
		Untouched.PlayTimeSeconds = 99.0;
		std::string LocalError;
		const bool  bRejected = !Save->DeserializeFromBytes(Bad, Untouched, 1u, LocalError);
		Expect(bRejected && !LocalError.empty() && Untouched.SchemaVersion == 7u
				&& Untouched.WorldName == "untouched" && Untouched.PlayTimeSeconds == 99.0,
			Label);
	};

	std::vector<std::byte> FlippedPayload = Bytes;
	FlippedPayload.back() = static_cast<std::byte>(
		std::to_integer<std::uint8_t>(FlippedPayload.back()) ^ 0xFFu);
	ExpectRejected(FlippedPayload,
		"GameplaySave: HARD: a flipped payload byte fails the SHA-256 check and the out document is "
		"left untouched");

	std::vector<std::byte> FlippedSchema = Bytes;
	FlippedSchema[8] = static_cast<std::byte>(
		std::to_integer<std::uint8_t>(FlippedSchema[8]) ^ 0x01u);
	ExpectRejected(FlippedSchema,
		"GameplaySave: HARD: a flipped SCHEMA byte (the field a naive reader trusts) is detected");

	std::vector<std::byte> FlippedDigest = Bytes;
	FlippedDigest[20] = static_cast<std::byte>(
		std::to_integer<std::uint8_t>(FlippedDigest[20]) ^ 0x80u);
	ExpectRejected(FlippedDigest, "GameplaySave: a flipped digest byte is detected");

	std::vector<std::byte> Truncated(Bytes.begin(), Bytes.end() - 1);
	ExpectRejected(Truncated, "GameplaySave: HARD: a one-byte truncation is detected");

	std::vector<std::byte> Short(Bytes.begin(), Bytes.begin() + 12);
	ExpectRejected(Short, "GameplaySave: a buffer shorter than the header is rejected");

	std::vector<std::byte> BadMagic = Bytes;
	BadMagic[0] = static_cast<std::byte>('X');
	ExpectRejected(BadMagic, "GameplaySave: a wrong magic is rejected");

	std::vector<std::byte> Empty;
	ExpectRejected(Empty, "GameplaySave: an empty blob is rejected");

	std::vector<std::byte> FutureFormat = Bytes;
	FutureFormat[4] = static_cast<std::byte>(Maho::KGameplaySaveFormatVersion + 1u);
	ExpectRejected(FutureFormat, "GameplaySave: an unknown format version is rejected");

	// ── serialization rejects an unrepresentable document ─────────────────────────────────────
	std::vector<std::byte> Rejected;
	Maho::FSaveDocument DupSection = Document;
	DupSection.Sections.push_back(Document.Sections[0]);
	Expect(!Save->SerializeToBytes(DupSection, Rejected) && Rejected.empty(),
		"GameplaySave: a duplicate section name is refused (and the output buffer stays empty)");
	Maho::FSaveDocument DupEntry = Document;
	DupEntry.Sections[0].Entries.push_back(DupEntry.Sections[0].Entries[0]);
	Expect(!Save->SerializeToBytes(DupEntry, Rejected),
		"GameplaySave: a duplicate entry key inside one section is refused");
	Maho::FSaveDocument DupCell = Document;
	DupCell.CellDeltas.push_back(Document.CellDeltas[0]);
	Expect(!Save->SerializeToBytes(DupCell, Rejected),
		"GameplaySave: a duplicate (grid, X, Y) cell triple is refused");
	Maho::FSaveDocument NonFinite = Document;
	NonFinite.PlayTimeSeconds     = std::numeric_limits<double>::quiet_NaN();
	Expect(!Save->SerializeToBytes(NonFinite, Rejected),
		"GameplaySave: a non-finite play time is refused");
	Expect(Save->ComputeDocumentHash(NonFinite).empty(),
		"GameplaySave: an unrepresentable document has no digest");

	// ── the 1 -> 2 -> 3 migration chain ────────────────────────────────────────────────────────
	Expect(Save->GetMigrationCount() == 0u, "GameplaySave: no migration is registered yet");
	Expect(Save->RegisterMigration(1u, 2u, &Detail::GpMigrateV1ToV2)
			&& Save->RegisterMigration(2u, 3u, &Detail::GpMigrateV2ToV3)
			&& Save->RegisterMigration(1u, 3u, &Detail::GpMigrateShortcutV1ToV3),
		"GameplaySave: three ascending edges registered (including a 1 -> 3 shortcut)");
	Expect(Save->GetMigrationCount() == 3u, "GameplaySave: the migration table reports three edges");
	Expect(!Save->RegisterMigration(3u, 2u, &Detail::GpMigrateV1ToV2)
			&& !Save->RegisterMigration(1u, 2u, nullptr)
			&& !Save->RegisterMigration(1u, 2u, &Detail::GpMigrateV1ToV2),
		"GameplaySave: a descending edge, a null function and a duplicate edge are all refused");
	Expect(Save->GetMigrationCount() == 3u, "GameplaySave: the refused registrations changed nothing");

	Maho::FSaveDocument Migrated;
	Error = "stale";
	Expect(Save->DeserializeFromBytes(Bytes, Migrated, 3u, Error) && Migrated.SchemaVersion == 3u,
		"GameplaySave: HARD: a schema-1 document loads as schema 3 through the chain");
	Expect(Migrated.WorldName == Document.WorldName,
		"GameplaySave: HARD: the chain took 1 -> 2 -> 3, NOT the registered 1 -> 3 shortcut "
		"(the next edge is always the smallest ToVersion)");
	bool bHasV2Section = false;
	bool bHasV3Entry   = false;
	for (const Maho::FSaveSection& Section : Migrated.Sections)
	{
		if (Section.SectionName == "MigrationV2")
		{
			bHasV2Section = true;
			for (const Maho::FSaveEntry& Entry : Section.Entries)
			{
				bHasV3Entry = bHasV3Entry || (Entry.Key == "To" && Entry.Value == "3");
			}
		}
	}
	Expect(bHasV2Section && bHasV3Entry,
		"GameplaySave: both migration steps mutated the document (the 1->2 section and the 2->3 entry)");
	Expect(Migrated.SchemaVersion == 3u && Migrated.PlayTimeSeconds == Document.PlayTimeSeconds
			&& Migrated.Sections.size() == Document.Sections.size() + 1u,
		"GameplaySave: migration preserved every original field while adding the new section");

	// A document already at the target version is returned unchanged.
	Maho::FSaveDocument AtTarget;
	Expect(Save->DeserializeFromBytes(Bytes, AtTarget, 1u, Error)
			&& Detail::GpSameSaveDocument(Document, AtTarget),
		"GameplaySave: a document already at the requested schema version is returned unchanged");

	// A document ABOVE the target has no downgrade path.
	Maho::FSaveDocument Newer = Document;
	Newer.SchemaVersion       = 2u;
	std::vector<std::byte> NewerBytes;
	Expect(Save->SerializeToBytes(Newer, NewerBytes)
			&& !Save->DeserializeFromBytes(NewerBytes, Migrated, 1u, Error) && !Error.empty(),
		"GameplaySave: a newer document is REFUSED for an older target (no downgrade path)");

	// A migration that fails must abort the load and leave the out document untouched.
	Maho::FSaveDocument Refused = Document;
	Refused.WorldName            = "RejectMigration";
	std::vector<std::byte> RefusedBytes;
	Expect(Save->SerializeToBytes(Refused, RefusedBytes), "GameplaySave: the refusing document serialized");
	Maho::FSaveDocument Survivor;
	Survivor.SchemaVersion = 11u;
	Survivor.WorldName     = "survivor";
	Expect(!Save->DeserializeFromBytes(RefusedBytes, Survivor, 3u, Error) && !Error.empty()
			&& Survivor.SchemaVersion == 11u && Survivor.WorldName == "survivor",
		"GameplaySave: a failing migration aborts the load and the out document is untouched");

	Save->ClearMigrations();
	Expect(Save->GetMigrationCount() == 0u, "GameplaySave: ClearMigrations emptied the table");
	Maho::FSaveDocument Unmigratable;
	Unmigratable.SchemaVersion = 1u;
	Expect(!Save->DeserializeFromBytes(Bytes, Unmigratable, 3u, Error) && !Error.empty(),
		"GameplaySave: an unregistered edge turns the load into a precise error, not a silent success");

	// A save with an empty world name / no sections is still a legal document: the payload is
	// `u32 nameLength + 0 bytes + f64 playTime + u32 sectionCount + u32 deltaCount` == 20 bytes.
	Maho::FSaveDocument Minimal;
	std::vector<std::byte> MinimalBytes;
	Expect(Save->SerializeToBytes(Minimal, MinimalBytes)
			&& MinimalBytes.size() == Maho::KGameplaySaveHeaderBytes + 20u,
		"GameplaySave: the minimal document (no sections, no deltas) is exactly header + 20 bytes");
	Maho::FSaveDocument MinimalLoaded;
	Expect(Save->DeserializeFromBytes(MinimalBytes, MinimalLoaded, 1u, Error)
			&& MinimalLoaded.WorldName.empty() && MinimalLoaded.Sections.empty()
			&& MinimalLoaded.CellDeltas.empty(),
		"GameplaySave: the minimal document round trips");

	Expect(Detail::GpUninstallOne(Modules, "GameplaySave") && Maho::GetGameplaySaveService() == nullptr,
		"GameplaySave: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Input -- priority consumption blocking, the modifier chain (Negate / Swizzle / DeadZone / Scale)
//    and all six trigger state machines.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestInputPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "Input"),
		"Input: InstallBatch loaded Input.dll on its own (no window, no device)");
	Maho::IInputService* Input = Maho::GetInputService();
	Expect(Input != nullptr && Maho::GetPlatform() == nullptr && Maho::GetCameraService() == nullptr,
		"Input: the service resolved with no platform / camera dependency");
	if (Input == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	constexpr std::int32_t KKeyFire  = 0x45; // E
	constexpr std::int32_t KKeyHold  = 0x48;
	constexpr std::int32_t KKeyTap   = 0x54;
	constexpr std::int32_t KKeyPulse = 0x50;
	constexpr std::int32_t KKeyAxis  = 0x41;
	const std::span<const Maho::FRawKeySample> NoSamples{};

	Expect(Input->RegisterAction(Maho::FInputActionDesc{ 1u, "Move",
			   Maho::EInputValueType::Axis2D })
			&& Input->RegisterAction(Maho::FInputActionDesc{ 2u, "Fire",
				Maho::EInputValueType::Digital })
			&& Input->RegisterAction(Maho::FInputActionDesc{ 3u, "Hold",
				Maho::EInputValueType::Digital })
			&& Input->RegisterAction(Maho::FInputActionDesc{ 4u, "Tap",
				Maho::EInputValueType::Digital })
			&& Input->RegisterAction(Maho::FInputActionDesc{ 5u, "Pulse",
				Maho::EInputValueType::Digital })
			&& Input->RegisterAction(Maho::FInputActionDesc{ 6u, "Axis",
				Maho::EInputValueType::Axis1D }),
		"Input: six actions registered (Digital / Axis1D / Axis2D)");
	Expect(!Input->RegisterAction(Maho::FInputActionDesc{ 0u, "Bad",
			Maho::EInputValueType::Digital }),
		"Input: an action with id 0 is refused");

	// ── priority consumption blocking ─────────────────────────────────────────────────────────
	Maho::FInputMappingContextDesc GameplayContext;
	GameplayContext.ContextId     = 10u;
	GameplayContext.Name          = "Gameplay";
	GameplayContext.Priority      = 10;
	GameplayContext.bConsumeInput = true;
	GameplayContext.Mappings      = { Maho::FInputKeyMappingDesc{ 2u, KKeyFire,
		Maho::FVec3{ 1.0f, 1.0f, 1.0f }, {}, {} } };

	Maho::FInputMappingContextDesc MenuContext;
	MenuContext.ContextId = 20u;
	MenuContext.Name      = "Menu";
	MenuContext.Priority  = 1;
	MenuContext.Mappings  = { Maho::FInputKeyMappingDesc{ 2u, KKeyFire,
		Maho::FVec3{ 1.0f, 1.0f, 1.0f }, {}, {} } };

	Expect(Input->AddMappingContext(GameplayContext) && Input->AddMappingContext(MenuContext),
		"Input: a consuming gameplay context and a lower-priority menu context are both live");
	Expect(!Input->AddMappingContext(Maho::FInputMappingContextDesc{}),
		"Input: a context with id 0 is refused");

	const std::array<Maho::FRawKeySample, 1> FireDown{ Maho::FRawKeySample{ KKeyFire,
		Maho::FVec3{ 1.0f, 0.0f, 0.0f }, true } };
	Input->Tick(FireDown, 1.0f / 60.0f);
	const Maho::FInputActionState* FireState = Input->GetActionState(2u);
	Expect(FireState != nullptr && FireState->EventType == Maho::EInputTriggerEventType::Triggered
			&& FireState->Value.X == 1.0f && FireState->bActive,
		"Input: the highest-priority context fired (Triggered, value +1, active)");
	Expect(Input->GetFrameEvents().size() == 1u,
		"Input: HARD: the lower-priority consuming-context mapping was BLOCKED, so exactly one event "
		"reached the frame list (not two)");

	// The blocking context eats the key even while it is not down; a mapping that never saw the press
	// reports nothing on the release frame (its trigger runtime was deliberately not advanced).
	Expect(Input->RemoveMappingContext(10u), "Input: the blocking context popped");
	Input->Tick(NoSamples, 1.0f / 60.0f);
	const Maho::FInputActionState* MenuFire = Input->GetActionState(2u);
	Expect(MenuFire != nullptr && MenuFire->EventType == Maho::EInputTriggerEventType::None
			&& MenuFire->Value.X == 0.0f,
		"Input: HARD: a mapping that was blocked during the press never invented a release edge "
		"(its trigger runtime was not advanced while blocked)");
	Expect(!Input->RemoveMappingContext(10u), "Input: popping a stale context id answers false");

	// ── modifier chain: Negate / Swizzle / Scale / DeadZone / Clamp ───────────────────────────
	const auto EvaluateMappingValue = [Input](const Maho::FInputModifierDesc& Modifier,
		const Maho::FVec3& RawValue) -> Maho::FVec3
	{
		Input->Clear();
		(void)Input->RegisterAction(Maho::FInputActionDesc{ 1u, "Move",
			Maho::EInputValueType::Axis2D });

		Maho::FInputKeyMappingDesc Mapping;
		Mapping.ActionId  = 1u;
		Mapping.KeyCode   = KKeyAxis;
		Mapping.Modifiers = { Modifier };

		Maho::FInputMappingContextDesc Context;
		Context.ContextId = 1u;
		Context.Name      = "Modifier";
		Context.Mappings  = { Mapping };
		(void)Input->AddMappingContext(Context);

		const std::array<Maho::FRawKeySample, 1> Sample{
			Maho::FRawKeySample{ KKeyAxis, RawValue, true } };
		Input->Tick(Sample, 1.0f / 60.0f);
		const Maho::FInputActionState* State = Input->GetActionState(1u);
		return State != nullptr ? State->Value : Maho::FVec3{};
	};

	Maho::FInputModifierDesc Negate;
	Negate.ModifierType = Maho::EInputModifierType::Negate;
	Negate.bNegateX     = true;
	Negate.bNegateY     = true;
	const Maho::FVec3 Negated = EvaluateMappingValue(Negate, Maho::FVec3{ 0.6f, -0.8f, 0.0f });
	Expect(Detail::GpNearVec(Negated, Maho::FVec3{ -0.6f, 0.8f, 0.0f }, 1.0e-6f),
		"Input: the Negate modifier flips exactly the flagged axes");

	Maho::FInputModifierDesc Swizzle;
	Swizzle.ModifierType = Maho::EInputModifierType::SwizzleYXZ;
	const Maho::FVec3 Swizzled = EvaluateMappingValue(Swizzle, Maho::FVec3{ 0.6f, -0.8f, 0.0f });
	Expect(Detail::GpNearVec(Swizzled, Maho::FVec3{ -0.8f, 0.6f, 0.0f }, 1.0e-6f),
		"Input: the SwizzleYXZ modifier swaps X and Y and leaves Z alone");

	Maho::FInputModifierDesc Scale;
	Scale.ModifierType = Maho::EInputModifierType::Scale;
	Scale.Scale        = Maho::FVec3{ 2.0f, 0.5f, 1.0f };
	const Maho::FVec3 Scaled = EvaluateMappingValue(Scale, Maho::FVec3{ 0.6f, -0.8f, 0.0f });
	Expect(Detail::GpNearVec(Scaled, Maho::FVec3{ 1.2f, -0.4f, 0.0f }, 1.0e-6f),
		"Input: the Scale modifier multiplies component-wise");

	Maho::FInputModifierDesc DeadZone;
	DeadZone.ModifierType  = Maho::EInputModifierType::DeadZone;
	DeadZone.DeadZoneInner = 0.2f;
	DeadZone.DeadZoneOuter = 1.0f;
	const Maho::FVec3 InsideDeadZone = EvaluateMappingValue(DeadZone, Maho::FVec3{ 0.1f, 0.0f, 0.0f });
	Expect(Detail::GpNearVec(InsideDeadZone, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 1.0e-7f),
		"Input: a vector inside the radial dead zone reads exactly zero");
	const Maho::FVec3 AtOuterEdge = EvaluateMappingValue(DeadZone, Maho::FVec3{ 1.0f, 0.0f, 0.0f });
	Expect(Detail::GpNearVec(AtOuterEdge, Maho::FVec3{ 1.0f, 0.0f, 0.0f }, 1.0e-6f),
		"Input: a vector at the outer edge passes through unchanged");
	const Maho::FVec3 Remapped = EvaluateMappingValue(DeadZone, Maho::FVec3{ 0.6f, 0.0f, 0.0f });
	Expect(Detail::GpNear(Remapped.X, 0.5f, 1.0e-6f),
		"Input: a vector halfway through the band remaps to 0.5 (radial remap, not a hard cut)");

	Maho::FInputModifierDesc Clamp;
	Clamp.ModifierType = Maho::EInputModifierType::Clamp;
	Clamp.ClampMin     = Maho::FVec3{ -1.0f, -1.0f, -1.0f };
	Clamp.ClampMax     = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
	const Maho::FVec3 Clamped = EvaluateMappingValue(Clamp, Maho::FVec3{ 2.0f, -3.0f, 0.5f });
	Expect(Detail::GpNearVec(Clamped, Maho::FVec3{ 1.0f, -1.0f, 0.0f }, 1.0e-6f),
		"Input: the Clamp modifier clamps component-wise into [min, max] (and the Axis2D value type "
		"then drops Z)");

	// A full chain applies left to right: raw * base scale -> modify -> clamp to the value type.
	Input->Clear();
	Expect(Input->RegisterAction(Maho::FInputActionDesc{ 9u, "Chain",
			   Maho::EInputValueType::Axis2D }),
		"Input: the chain action registered");
	Maho::FInputKeyMappingDesc ChainMapping;
	ChainMapping.ActionId  = 9u;
	ChainMapping.KeyCode   = KKeyAxis;
	ChainMapping.Scale     = Maho::FVec3{ 2.0f, 2.0f, 1.0f };
	Maho::FInputModifierDesc ChainNegate;
	ChainNegate.ModifierType = Maho::EInputModifierType::Negate;
	ChainNegate.bNegateX     = true;
	Maho::FInputModifierDesc ChainHalf;
	ChainHalf.ModifierType = Maho::EInputModifierType::Scale;
	ChainHalf.Scale        = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
	ChainMapping.Modifiers = { ChainNegate, ChainHalf };
	Maho::FInputMappingContextDesc ChainContext;
	ChainContext.ContextId = 5u;
	ChainContext.Name      = "Chain";
	ChainContext.Mappings  = { ChainMapping };
	Expect(Input->AddMappingContext(ChainContext), "Input: the chain context registered");
	const std::array<Maho::FRawKeySample, 1> ChainSample{
		Maho::FRawKeySample{ KKeyAxis, Maho::FVec3{ 0.6f, -0.8f, 0.0f }, true } };
	Input->Tick(ChainSample, 1.0f / 60.0f);
	const Maho::FInputActionState* ChainState = Input->GetActionState(9u);
	Expect(ChainState != nullptr
			&& Detail::GpNearVec(ChainState->Value, Maho::FVec3{ -0.6f, -0.8f, 0.0f }, 1.0e-6f),
		"Input: HARD: base scale (x2) -> Negate(X) -> Scale(x0.5) applies in declared order");

	// ── trigger state machines ────────────────────────────────────────────────────────────────
	// Down: Triggered on press, Ongoing while held, Completed on release.
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 2u, "Fire", Maho::EInputValueType::Digital });
	Maho::FInputMappingContextDesc DownContext;
	DownContext.ContextId = 1u;
	DownContext.Name      = "Down";
	Maho::FInputKeyMappingDesc DownMapping;
	DownMapping.ActionId = 2u;
	DownMapping.KeyCode  = KKeyFire;
	Maho::FInputTriggerDesc DownTrigger;
	DownTrigger.TriggerType = Maho::EInputTriggerType::Down;
	DownMapping.Triggers    = { DownTrigger };
	DownContext.Mappings    = { DownMapping };
	Expect(Input->AddMappingContext(DownContext), "Input: the Down-trigger context registered");
	Input->Tick(FireDown, 1.0f / 60.0f);
	Expect(Input->GetActionState(2u) != nullptr
			&& Input->GetActionState(2u)->EventType == Maho::EInputTriggerEventType::Triggered,
		"Input: Down fires `Triggered` on the press frame");
	Input->Tick(FireDown, 1.0f / 60.0f);
	Expect(Input->GetActionState(2u) != nullptr
			&& Input->GetActionState(2u)->EventType == Maho::EInputTriggerEventType::Ongoing,
		"Input: Down reports `Ongoing` while the key stays held");
	Input->Tick(NoSamples, 1.0f / 60.0f);
	Expect(Input->GetActionState(2u) != nullptr
			&& Input->GetActionState(2u)->EventType == Maho::EInputTriggerEventType::Completed
			&& Input->GetActionState(2u)->Value.X == 0.0f,
		"Input: Down reports `Completed` on release and the value drops to zero");

	// Pressed: edge-triggered exactly once per press (and it is the trigger that reads
	// ActuationThreshold, which the axis check further down proves).
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 2u, "Fire", Maho::EInputValueType::Digital });
	Maho::FInputMappingContextDesc PressedContext = DownContext;
	PressedContext.ContextId                      = 2u;
	PressedContext.Mappings[0].Triggers[0].TriggerType = Maho::EInputTriggerType::Pressed;
	Expect(Input->AddMappingContext(PressedContext), "Input: the Pressed-trigger context registered");
	std::size_t PressedFires = 0u;
	for (int Frame = 0; Frame < 5; ++Frame)
	{
		Input->Tick(FireDown, 1.0f / 60.0f);
		const Maho::FInputActionState* State = Input->GetActionState(2u);
		PressedFires += (State != nullptr
				&& State->EventType == Maho::EInputTriggerEventType::Triggered)
			? 1u
			: 0u;
	}
	Expect(PressedFires == 1u,
		"Input: HARD: Pressed fires exactly ONCE across five held frames (edge-triggered)");

	// Released: fires on the release frame only.
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 2u, "Fire", Maho::EInputValueType::Digital });
	Maho::FInputMappingContextDesc ReleasedContext = DownContext;
	ReleasedContext.ContextId                      = 3u;
	ReleasedContext.Mappings[0].Triggers[0].TriggerType = Maho::EInputTriggerType::Released;
	Expect(Input->AddMappingContext(ReleasedContext), "Input: the Released-trigger context registered");
	Input->Tick(FireDown, 1.0f / 60.0f);
	Expect(Input->GetActionState(2u) != nullptr
			&& Input->GetActionState(2u)->EventType == Maho::EInputTriggerEventType::None,
		"Input: Released stays silent on the press frame");
	Input->Tick(NoSamples, 1.0f / 60.0f);
	Expect(Input->GetActionState(2u) != nullptr
			&& Input->GetActionState(2u)->EventType == Maho::EInputTriggerEventType::Triggered,
		"Input: Released fires `Triggered` on the release frame");

	// Hold: Started -> Ongoing -> Triggered at the threshold -> Completed on release; a short press
	// cancels instead.
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 3u, "Hold", Maho::EInputValueType::Digital });
	Maho::FInputMappingContextDesc HoldContext;
	HoldContext.ContextId = 4u;
	HoldContext.Name      = "Hold";
	Maho::FInputKeyMappingDesc HoldMapping;
	HoldMapping.ActionId = 3u;
	HoldMapping.KeyCode  = KKeyHold;
	Maho::FInputTriggerDesc HoldTrigger;
	HoldTrigger.TriggerType     = Maho::EInputTriggerType::Hold;
	HoldTrigger.HoldTimeSeconds = 0.2f;
	HoldMapping.Triggers        = { HoldTrigger };
	HoldContext.Mappings        = { HoldMapping };
	Expect(Input->AddMappingContext(HoldContext), "Input: the Hold-trigger context registered");
	const std::array<Maho::FRawKeySample, 1> HoldDown{ Maho::FRawKeySample{ KKeyHold,
		Maho::FVec3{ 1.0f, 0.0f, 0.0f }, true } };
	Input->Tick(HoldDown, 0.05f);
	Expect(Input->GetActionState(3u) != nullptr
			&& Input->GetActionState(3u)->EventType == Maho::EInputTriggerEventType::Started,
		"Input: Hold reports `Started` on the press frame");
	Input->Tick(HoldDown, 0.1f);
	Expect(Input->GetActionState(3u) != nullptr
			&& Input->GetActionState(3u)->EventType == Maho::EInputTriggerEventType::Ongoing,
		"Input: Hold reports `Ongoing` before the threshold");
	Input->Tick(HoldDown, 0.1f);
	Expect(Input->GetActionState(3u) != nullptr
			&& Input->GetActionState(3u)->EventType == Maho::EInputTriggerEventType::Triggered,
		"Input: Hold fires `Triggered` once the hold time (0.2 s) has accumulated");
	Input->Tick(NoSamples, 0.05f);
	Expect(Input->GetActionState(3u) != nullptr
			&& Input->GetActionState(3u)->EventType == Maho::EInputTriggerEventType::Completed,
		"Input: Hold reports `Completed` when released after the fire");

	Input->Tick(HoldDown, 0.05f);
	Input->Tick(NoSamples, 0.05f);
	Expect(Input->GetActionState(3u) != nullptr
			&& Input->GetActionState(3u)->EventType == Maho::EInputTriggerEventType::Canceled,
		"Input: HARD: a Hold released BEFORE the threshold reports `Canceled`");

	// Tap: Started -> Triggered on a short release; a long hold cancels once and then stays silent.
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 4u, "Tap", Maho::EInputValueType::Digital });
	Maho::FInputMappingContextDesc TapContext;
	TapContext.ContextId = 5u;
	TapContext.Name      = "Tap";
	Maho::FInputKeyMappingDesc TapMapping;
	TapMapping.ActionId = 4u;
	TapMapping.KeyCode  = KKeyTap;
	Maho::FInputTriggerDesc TapTrigger;
	TapTrigger.TriggerType       = Maho::EInputTriggerType::Tap;
	TapTrigger.TapMaxTimeSeconds = 0.2f;
	TapMapping.Triggers          = { TapTrigger };
	TapContext.Mappings          = { TapMapping };
	Expect(Input->AddMappingContext(TapContext), "Input: the Tap-trigger context registered");
	const std::array<Maho::FRawKeySample, 1> TapDown{ Maho::FRawKeySample{ KKeyTap,
		Maho::FVec3{ 1.0f, 0.0f, 0.0f }, true } };
	Input->Tick(TapDown, 0.05f);
	Expect(Input->GetActionState(4u) != nullptr
			&& Input->GetActionState(4u)->EventType == Maho::EInputTriggerEventType::Started,
		"Input: Tap reports `Started` on the press frame");
	Input->Tick(NoSamples, 0.05f);
	Expect(Input->GetActionState(4u) != nullptr
			&& Input->GetActionState(4u)->EventType == Maho::EInputTriggerEventType::Triggered,
		"Input: a short Tap fires `Triggered` on release");

	Input->Tick(TapDown, 0.1f);
	Input->Tick(TapDown, 0.2f);
	Expect(Input->GetActionState(4u) != nullptr
			&& Input->GetActionState(4u)->EventType == Maho::EInputTriggerEventType::Canceled,
		"Input: a Tap held past TapMaxTime reports `Canceled` when the window closes");
	Input->Tick(TapDown, 0.1f);
	Expect(Input->GetActionState(4u) != nullptr
			&& Input->GetActionState(4u)->EventType != Maho::EInputTriggerEventType::Canceled,
		"Input: HARD: the Tap cancellation is reported exactly ONCE, not every frame");
	Input->Tick(NoSamples, 0.05f);
	Expect(Input->GetActionState(4u) != nullptr
			&& Input->GetActionState(4u)->EventType == Maho::EInputTriggerEventType::Canceled,
		"Input: releasing after the window closed still reports `Canceled` (never a late Triggered)");

	// Pulse: Triggered on press, then once per interval, Completed on release.
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 5u, "Pulse", Maho::EInputValueType::Digital });
	Maho::FInputMappingContextDesc PulseContext;
	PulseContext.ContextId = 6u;
	PulseContext.Name      = "Pulse";
	Maho::FInputKeyMappingDesc PulseMapping;
	PulseMapping.ActionId = 5u;
	PulseMapping.KeyCode  = KKeyPulse;
	Maho::FInputTriggerDesc PulseTrigger;
	PulseTrigger.TriggerType          = Maho::EInputTriggerType::Pulse;
	PulseTrigger.PulseIntervalSeconds = 0.1f;
	PulseMapping.Triggers             = { PulseTrigger };
	PulseContext.Mappings             = { PulseMapping };
	Expect(Input->AddMappingContext(PulseContext), "Input: the Pulse-trigger context registered");
	const std::array<Maho::FRawKeySample, 1> PulseDown{ Maho::FRawKeySample{ KKeyPulse,
		Maho::FVec3{ 1.0f, 0.0f, 0.0f }, true } };
	Input->Tick(PulseDown, 0.0f);
	Expect(Input->GetActionState(5u) != nullptr
			&& Input->GetActionState(5u)->EventType == Maho::EInputTriggerEventType::Triggered,
		"Input: Pulse fires immediately on the press frame");
	std::size_t PulseFires = 0u;
	for (int Frame = 0; Frame < 10; ++Frame)
	{
		Input->Tick(PulseDown, 0.05f);
		const Maho::FInputActionState* State = Input->GetActionState(5u);
		PulseFires += (State != nullptr
				&& State->EventType == Maho::EInputTriggerEventType::Triggered)
			? 1u
			: 0u;
	}
	Expect(PulseFires == 5u,
		"Input: HARD: 0.5 s of holding a 0.1 s Pulse fires exactly five times (no flood, no skip)");
	Input->Tick(NoSamples, 0.05f);
	Expect(Input->GetActionState(5u) != nullptr
			&& Input->GetActionState(5u)->EventType == Maho::EInputTriggerEventType::Completed,
		"Input: Pulse reports `Completed` on release");

	// ── time / edge contract, and ActuationThreshold on the axis path ─────────────────────────
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 6u, "Axis", Maho::EInputValueType::Axis1D });
	Maho::FInputMappingContextDesc AxisContext;
	AxisContext.ContextId = 7u;
	AxisContext.Name      = "Axis";
	Maho::FInputKeyMappingDesc AxisMapping;
	AxisMapping.ActionId = 6u;
	AxisMapping.KeyCode  = KKeyAxis;
	Maho::FInputTriggerDesc AxisHold;
	AxisHold.TriggerType     = Maho::EInputTriggerType::Hold;
	AxisHold.HoldTimeSeconds = 0.1f;
	AxisMapping.Triggers     = { AxisHold };
	AxisContext.Mappings     = { AxisMapping };
	Expect(Input->AddMappingContext(AxisContext), "Input: the axis Hold context registered");
	const std::array<Maho::FRawKeySample, 1> AxisDown{ Maho::FRawKeySample{ KKeyAxis,
		Maho::FVec3{ 0.4f, 0.0f, 0.0f }, true } };
	Input->Tick(AxisDown, 0.0f);
	Expect(Input->GetActionState(6u) != nullptr
			&& Input->GetActionState(6u)->EventType == Maho::EInputTriggerEventType::Started
			&& Input->GetActionState(6u)->ElapsedSeconds == 0.0f,
		"Input: a zero delta still fires the press EDGE but advances no time");
	Input->Tick(AxisDown, 0.05f);
	Expect(Input->GetActionState(6u) != nullptr
			&& Detail::GpNear(Input->GetActionState(6u)->ElapsedSeconds, 0.05f, 1.0e-6f)
			&& Input->GetActionState(6u)->Value.X == 0.4f,
		"Input: ElapsedSeconds accumulates the held time and the axis value is preserved exactly");
	Input->Tick(AxisDown, -1.0f);
	Expect(Input->GetActionState(6u) != nullptr
			&& Input->GetActionState(6u)->EventType == Maho::EInputTriggerEventType::Ongoing
			&& Detail::GpNear(Input->GetActionState(6u)->ElapsedSeconds, 0.05f, 1.0e-6f),
		"Input: a negative delta is treated as zero (the key is still down, so it stays Ongoing)");

	// Pressed is the rule that reads ActuationThreshold: an axis below it never triggers.
	Input->Clear();
	(void)Input->RegisterAction(Maho::FInputActionDesc{ 7u, "AxisPressed",
		Maho::EInputValueType::Axis1D });
	Maho::FInputMappingContextDesc ThresholdContext;
	ThresholdContext.ContextId = 8u;
	ThresholdContext.Name      = "Threshold";
	Maho::FInputKeyMappingDesc ThresholdMapping;
	ThresholdMapping.ActionId = 7u;
	ThresholdMapping.KeyCode  = KKeyAxis;
	Maho::FInputTriggerDesc ThresholdTrigger;
	ThresholdTrigger.TriggerType        = Maho::EInputTriggerType::Pressed;
	ThresholdTrigger.ActuationThreshold = 0.5f;
	ThresholdMapping.Triggers           = { ThresholdTrigger };
	ThresholdContext.Mappings           = { ThresholdMapping };
	Expect(Input->AddMappingContext(ThresholdContext),
		"Input: the axis ActuationThreshold context registered");
	const std::array<Maho::FRawKeySample, 1> WeakAxis{ Maho::FRawKeySample{ KKeyAxis,
		Maho::FVec3{ 0.4f, 0.0f, 0.0f }, true } };
	const std::array<Maho::FRawKeySample, 1> StrongAxis{ Maho::FRawKeySample{ KKeyAxis,
		Maho::FVec3{ 0.9f, 0.0f, 0.0f }, true } };
	Input->Tick(WeakAxis, 1.0f / 60.0f);
	Expect(Input->GetActionState(7u) != nullptr
			&& Input->GetActionState(7u)->EventType == Maho::EInputTriggerEventType::None,
		"Input: an axis under ActuationThreshold (0.4 < 0.5) does NOT actuate");
	Input->Tick(StrongAxis, 1.0f / 60.0f);
	Expect(Input->GetActionState(7u) != nullptr
			&& Input->GetActionState(7u)->EventType == Maho::EInputTriggerEventType::Triggered,
		"Input: crossing ActuationThreshold on a still-held axis fires exactly once");

	// Determinism: one identical sample sequence produces identical states twice.
	const auto RunSequence = [Input]() -> Maho::FInputActionState
	{
		Input->Clear();
		(void)Input->RegisterAction(Maho::FInputActionDesc{ 8u, "Det",
			Maho::EInputValueType::Axis2D });
		Maho::FInputMappingContextDesc Context;
		Context.ContextId = 9u;
		Context.Name      = "Det";
		Maho::FInputKeyMappingDesc Mapping;
		Mapping.ActionId = 8u;
		Mapping.KeyCode  = KKeyAxis;
		Context.Mappings = { Mapping };
		(void)Input->AddMappingContext(Context);
		for (std::uint32_t Frame = 0u; Frame < 60u; ++Frame)
		{
			const float AxisValue = Detail::GpUnitFloat(Frame + 1u) * 2.0f - 1.0f;
			const std::array<Maho::FRawKeySample, 1> Sample{ Maho::FRawKeySample{ KKeyAxis,
				Maho::FVec3{ AxisValue, -AxisValue, 0.0f }, (Frame % 3u) != 0u } };
			Input->Tick(Sample, 1.0f / 60.0f);
		}
		const Maho::FInputActionState* State = Input->GetActionState(8u);
		return State != nullptr ? *State : Maho::FInputActionState{};
	};
	const Maho::FInputActionState FirstRun  = RunSequence();
	const Maho::FInputActionState SecondRun = RunSequence();
	Expect(FirstRun.ActionId == SecondRun.ActionId && FirstRun.ValueType == SecondRun.ValueType
			&& FirstRun.EventType == SecondRun.EventType
			&& FirstRun.ElapsedSeconds == SecondRun.ElapsedSeconds
			&& FirstRun.bActive == SecondRun.bActive
			&& Detail::GpNearVec(FirstRun.Value, SecondRun.Value, 0.0f)
			&& FirstRun.EventType != Maho::EInputTriggerEventType::None,
		"Input: HARD: the same 60-frame sample sequence produces an IDENTICAL action state (the "
		"structure is compared field by field, so no padding byte can mask a difference)");

	Input->Clear();
	Expect(Input->GetActionState(1u) == nullptr && Input->GetFrameEvents().empty(),
		"Input: Clear() drops every action, context and frame event");

	Expect(Detail::GpUninstallOne(Modules, "Input") && Maho::GetInputService() == nullptr,
		"Input: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 5) Camera -- rig-stack blending, Cubic / ExpDecay transitions, the collision-aware spring arm's
//    instant shorten vs smooth extension, and same-seed shake determinism.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
namespace Detail
{

/// @brief A probe stub: a plane at `Distance` metres along the arm, or nothing when `Distance < 0`.
struct FProbeStub
{
	float Distance = -1.0f;
	int   Calls    = 0;
};

inline bool GpProbePlane(void* UserData, const Maho::FVec3& Origin, const Maho::FVec3& Dir,
	float MaxDist, float& OutHitDist)
{
	FProbeStub* Stub = static_cast<FProbeStub*>(UserData);
	++Stub->Calls;
	(void)Origin;
	(void)Dir;
	if (Stub->Distance < 0.0f)
	{
		return false;
	}
	OutHitDist = std::min(Stub->Distance, MaxDist);
	return true;
}

} // namespace Detail

inline void TestCameraPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "Camera"),
		"Camera: InstallBatch loaded Camera.dll on its own");
	Maho::ICameraService* Camera = Maho::GetCameraService();
	Expect(Camera != nullptr && Maho::GetPhysicsService() == nullptr
			&& Maho::GetRenderService() == nullptr,
		"Camera: the service resolved with ZERO physics and ZERO renderer dependency");
	if (Camera == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── rig stack: priority ascending, weight-lerped ──────────────────────────────────────────
	Maho::FCameraRigDesc BaseRig;
	BaseRig.RigId         = 1u;
	BaseRig.Priority      = 0;
	BaseRig.Weight        = 1.0f;
	BaseRig.Pose.Position = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	BaseRig.Pose.Target   = Maho::FVec3{ 0.0f, 0.0f, -1.0f };

	Maho::FCameraRigDesc HalfRig = BaseRig;
	HalfRig.RigId         = 2u;
	HalfRig.Priority      = 5;
	HalfRig.Weight        = 0.5f;
	HalfRig.Pose.Position = Maho::FVec3{ 10.0f, 0.0f, 0.0f };

	Expect(Camera->PushOrUpdateRig(BaseRig) && Camera->PushOrUpdateRig(HalfRig),
		"Camera: two rigs pushed");
	Expect(!Camera->PushOrUpdateRig(Maho::FCameraRigDesc{}),
		"Camera: a rig with id 0 is refused");
	Camera->Tick(1.0f / 60.0f);
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.X, 5.0f, 1.0e-5f),
		"Camera: HARD: a weight-0.5 rig at +10 over a base at 0 blends to exactly +5");

	Maho::FCameraRigDesc ZeroRig = BaseRig;
	ZeroRig.RigId         = 3u;
	ZeroRig.Priority      = 100;
	ZeroRig.Weight        = 0.0f;
	ZeroRig.Pose.Position = Maho::FVec3{ 1000.0f, 0.0f, 0.0f };
	Expect(Camera->PushOrUpdateRig(ZeroRig), "Camera: a zero-weight rig pushed");
	Camera->Tick(1.0f / 60.0f);
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.X, 5.0f, 1.0e-5f),
		"Camera: a zero-weight rig contributes NOTHING, even at the highest priority");

	// Updating a rig in place keeps its place (and therefore the blend tie-break).
	HalfRig.Weight = 1.0f;
	Expect(Camera->PushOrUpdateRig(HalfRig), "Camera: the rig updated in place");
	Camera->Tick(1.0f / 60.0f);
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.X, 10.0f, 1.0e-5f),
		"Camera: raising a rig's weight to 1 makes it win the stack");
	Expect(Camera->RemoveRig(3u) && !Camera->RemoveRig(3u),
		"Camera: RemoveRig reports the first removal and then a stale id");
	Expect(Camera->RemoveRig(2u), "Camera: the top rig removed");

	// ── transitions: Linear / CubicEaseInOut / ExpDecay ───────────────────────────────────────
	// ONE rig drives the stack, so "blend to rig 4" means "ease into whatever pose rig 4 holds".
	Maho::FCameraRigDesc MotionRig = BaseRig;
	MotionRig.RigId         = 4u;
	MotionRig.Priority      = 50;
	MotionRig.Weight        = 1.0f;
	MotionRig.Pose.Position = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Expect(Camera->PushOrUpdateRig(MotionRig), "Camera: the transition rig pushed at the origin");

	const auto BlendZeroToEight = [Camera](Maho::ECameraBlendType BlendType, float Dt) -> float
	{
		(void)Camera->BeginBlendToRig(4u, 1.0f, BlendType); // captures the live pose (0)
		Maho::FCameraRigDesc Rig;
		Rig.RigId             = 4u;
		Rig.Priority          = 50;
		Rig.Weight            = 1.0f;
		Rig.Pose.Position     = Maho::FVec3{ 8.0f, 0.0f, 0.0f };
		Rig.Pose.Target       = Maho::FVec3{ 8.0f, 0.0f, -1.0f };
		(void)Camera->PushOrUpdateRig(Rig);
		Camera->Tick(Dt);
		return Camera->GetBlendedPose().Position.X;
	};
	const auto ParkAtOrigin = [Camera]()
	{
		Maho::FCameraRigDesc Rig;
		Rig.RigId         = 4u;
		Rig.Priority      = 50;
		Rig.Weight        = 1.0f;
		Rig.Pose.Position = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Rig.Pose.Target   = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
		(void)Camera->PushOrUpdateRig(Rig);
		Camera->Tick(1.0f / 60.0f);
	};

	Camera->Tick(1.0f / 60.0f);
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.X, 0.0f, 1.0e-5f),
		"Camera: the rig stack settled on the origin rig");
	const float LinearQuarter = BlendZeroToEight(Maho::ECameraBlendType::Linear, 0.25f);
	Expect(Detail::GpNear(LinearQuarter, 2.0f, 1.0e-4f),
		"Camera: Linear easing at 25% of the transition is exactly 25% of the 8 m gap");

	Camera->Tick(1.0f);
	ParkAtOrigin();
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.X, 0.0f, 1.0e-5f),
		"Camera: the stack is back at the origin before the next easing check");
	const float CubicQuarter = BlendZeroToEight(Maho::ECameraBlendType::CubicEaseInOut, 0.25f);
	// cubic ease-in: f(0.25) = 4 * 0.25^3 = 0.0625 -> 0.5 of the 8 m gap.
	Expect(Detail::GpNear(CubicQuarter, 0.5f, 1.0e-4f) && CubicQuarter < LinearQuarter,
		"Camera: HARD: CubicEaseInOut really eases IN (f(0.25) == 4 * 0.25^3) and is slower than linear");

	Camera->Tick(1.0f);
	ParkAtOrigin();
	const float ExpDecayQuarter = BlendZeroToEight(Maho::ECameraBlendType::ExpDecay, 0.25f);
	Expect(ExpDecayQuarter > CubicQuarter && ExpDecayQuarter < 8.0f,
		"Camera: ExpDecay is front-loaded (faster than the cubic at 25%) but has not arrived yet");
	(void)Camera->BeginBlendToRig(4u, 1.0f, Maho::ECameraBlendType::ExpDecay);
	Camera->Tick(1.0f);
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.X, 8.0f, 1.0e-4f),
		"Camera: every easing curve lands EXACTLY on the target at t == duration");

	Expect(!Camera->BeginBlendToRig(999u, 1.0f, Maho::ECameraBlendType::Linear),
		"Camera: beginning a blend toward an unknown rig answers false");
	Expect(Camera->BeginBlendToRig(4u, 0.0f, Maho::ECameraBlendType::Linear),
		"Camera: a zero-length transition is accepted as an instant cut");
	Camera->Tick(1.0f / 60.0f);
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.X, 8.0f, 1.0e-4f),
		"Camera: a zero-length transition arrives immediately");

	// ── spring arm: instant shorten, rate-limited extension ───────────────────────────────────
	Maho::FSpringArmDesc Arm;
	Arm.PivotWorld    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Arm.DesiredOffset = Maho::FVec3{ 0.0f, 0.0f, -4.0f };
	Arm.ArmLength     = 4.0f;
	Arm.ProbeRadius   = 0.2f;
	Arm.LagSpeed      = 0.0f; // snap the socket, so the test measures the boom only
	Arm.RecoverySpeed = 2.0f;

	Detail::FProbeStub    Stub;
	Maho::FSpringArmState ArmState;
	Stub.Distance = 1.0f;
	Camera->EvaluateSpringArm(Arm, ArmState, 1.0f / 60.0f, &Detail::GpProbePlane, &Stub);
	Expect(ArmState.bInitialized && ArmState.bBlocked
			&& Detail::GpNear(ArmState.CurrentArmLength, 0.8f, 1.0e-5f)
			&& Detail::GpNear(ArmState.HitDistance, 1.0f, 1.0e-5f),
		"Camera: HARD: a hit at 1.0 m with a 0.2 m probe radius allows exactly 0.8 m of boom");
	Expect(Detail::GpNear(ArmState.CameraPosition.Z, -0.8f, 1.0e-5f)
			&& Detail::GpNear(ArmState.CameraPosition.X, 0.0f, 1.0e-5f),
		"Camera: the eye sits at `socket + direction * current length`");

	// The blocker clears: the boom may only re-extend at RecoverySpeed metres/second.
	Stub.Distance = -1.0f;
	Camera->EvaluateSpringArm(Arm, ArmState, 0.1f, &Detail::GpProbePlane, &Stub);
	Expect(!ArmState.bBlocked && Detail::GpNear(ArmState.CurrentArmLength, 1.0f, 1.0e-5f),
		"Camera: with the blocker gone the boom re-extends by RecoverySpeed * Dt (0.8 + 2 * 0.1)");
	Camera->EvaluateSpringArm(Arm, ArmState, 10.0f, &Detail::GpProbePlane, &Stub);
	Expect(Detail::GpNear(ArmState.CurrentArmLength, 4.0f, 1.0e-5f),
		"Camera: a long frame re-extends all the way to the authored arm length");

	// A new blocker must shorten INSTANTLY (a wall is never entered, not even for one frame).
	Stub.Distance = 0.5f;
	Camera->EvaluateSpringArm(Arm, ArmState, 1.0f / 60.0f, &Detail::GpProbePlane, &Stub);
	Expect(ArmState.bBlocked && Detail::GpNear(ArmState.CurrentArmLength, 0.3f, 1.0e-5f),
		"Camera: HARD: a blocker appearing at 0.5 m shortens the boom to 0.3 m in ONE frame");

	// A null probe means "nothing blocks": the arm stays at its authored length.
	Camera->EvaluateSpringArm(Arm, ArmState, 10.0f, nullptr, nullptr);
	Expect(!ArmState.bBlocked && Detail::GpNear(ArmState.CurrentArmLength, 4.0f, 1.0e-5f),
		"Camera: a null probe callback means the boom stays fully extended (zero physics coupling)");

	// Socket lag: with LagSpeed > 0 the socket approaches a moved pivot exponentially.
	Maho::FSpringArmDesc LaggedArm = Arm;
	LaggedArm.LagSpeed             = 8.0f;
	LaggedArm.PivotWorld           = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Maho::FSpringArmState LaggedState;
	Camera->EvaluateSpringArm(LaggedArm, LaggedState, 1.0f / 60.0f, nullptr, nullptr);
	LaggedArm.PivotWorld = Maho::FVec3{ 10.0f, 0.0f, 0.0f };
	Camera->EvaluateSpringArm(LaggedArm, LaggedState, 0.1f, nullptr, nullptr);
	Expect(LaggedState.SocketWorld.X > 0.0f && LaggedState.SocketWorld.X < 10.0f
			&& Detail::GpNear(LaggedState.SocketWorld.X, 10.0f * (1.0f - std::exp(-0.8f)), 1.0e-4f),
		"Camera: HARD: the socket lags toward a moved pivot by `1 - exp(-LagSpeed * Dt)`");

	// ── deterministic shake ──────────────────────────────────────────────────────────────────
	const auto RunShake = [Camera](std::uint32_t Seed, std::vector<float>& OutSamples)
	{
		Camera->Clear();
		Maho::FCameraRigDesc Rig;
		Rig.RigId             = 1u;
		Rig.Weight            = 1.0f;
		Rig.Pose.Position     = Maho::FVec3{ 0.0f, 2.0f, 0.0f };
		Rig.Pose.Target       = Maho::FVec3{ 0.0f, 2.0f, -10.0f };
		(void)Camera->PushOrUpdateRig(Rig);

		Maho::FCameraShakeDesc Shake;
		Shake.DurationSeconds   = 0.5f;
		Shake.BlendInSeconds    = 0.05f;
		Shake.BlendOutSeconds   = 0.2f;
		Shake.AmplitudePos      = 0.05f;
		Shake.AmplitudePitchYaw = 0.02f;
		Shake.FrequencyHz       = 12.0f;
		Shake.Seed              = Seed;
		(void)Camera->StartShake(Shake);

		OutSamples.clear();
		for (int Frame = 0; Frame < 31; ++Frame)
		{
			Camera->Tick(1.0f / 60.0f);
			const Maho::FCameraPose Pose = Camera->GetBlendedPose();
			OutSamples.push_back(Pose.Position.X);
			OutSamples.push_back(Pose.Position.Y);
			OutSamples.push_back(Pose.Position.Z);
			OutSamples.push_back(Pose.Target.X);
			OutSamples.push_back(Pose.Target.Y);
			OutSamples.push_back(Pose.Target.Z);
		}
	};

	std::vector<float> ShakeA;
	std::vector<float> ShakeB;
	std::vector<float> ShakeC;
	RunShake(1234u, ShakeA);
	RunShake(1234u, ShakeB);
	RunShake(4321u, ShakeC);
	Expect(ShakeA.size() == 31u * 6u && ShakeA.size() == ShakeB.size(),
		"Camera: the shake trace holds one pose per frame");
	Expect(Detail::GpSameBytes(ShakeA.data(), ShakeB.data(), ShakeA.size() * sizeof(float)),
		"Camera: HARD: the SAME seed produces a BYTE-IDENTICAL shake trace (no global RNG)");
	Expect(!Detail::GpSameBytes(ShakeA.data(), ShakeC.data(), ShakeA.size() * sizeof(float)),
		"Camera: a different seed decorrelates the shake (the seed is really used)");

	// The amplitude envelope bounds every sample, and the shake ends on time.
	bool bWithinAmplitude = true;
	for (std::size_t Index = 0; Index < ShakeA.size(); Index += 6u)
	{
		bWithinAmplitude = bWithinAmplitude && std::fabs(ShakeA[Index + 0u]) <= 0.0501f
			&& std::fabs(ShakeA[Index + 1u] - 2.0f) <= 0.0501f
			&& std::fabs(ShakeA[Index + 2u]) <= 0.0501f;
	}
	Expect(bWithinAmplitude,
		"Camera: every positional shake sample stays inside AmplitudePos of the rig pose");
	Camera->Tick(1.0f);
	Expect(Detail::GpNear(Camera->GetBlendedPose().Position.Y, 2.0f, 1.0e-4f),
		"Camera: HARD: once the shake duration elapses the pose returns exactly to the rig");

	// ── soft look-at tracking ────────────────────────────────────────────────────────────────
	Maho::FCameraPose LookPose;
	LookPose.Position = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	LookPose.Target   = Maho::FVec3{ 0.0f, 0.0f, -10.0f };
	const Maho::FCameraPose Tracked = Camera->EvaluateLookAtTarget(LookPose,
		Maho::FVec3{ 10.0f, 0.0f, -10.0f }, 4.0f, 0.1f);
	Expect(Detail::GpNear(Tracked.Target.X, 10.0f * (1.0f - std::exp(-0.4f)), 1.0e-4f),
		"Camera: HARD: the soft look-at moves by `1 - exp(-Softness * Dt)`, frame-rate independent");
	const Maho::FCameraPose Snapped = Camera->EvaluateLookAtTarget(LookPose,
		Maho::FVec3{ 10.0f, 0.0f, -10.0f }, 0.0f, 0.1f);
	Expect(Detail::GpNear(Snapped.Target.X, 10.0f, 1.0e-5f),
		"Camera: Softness <= 0 snaps straight onto the target");
	const Maho::FCameraPose UpNormalized = Camera->EvaluateLookAtTarget(LookPose,
		Maho::FVec3{ 0.0f, 0.0f, -10.0f }, 1.0f, 0.1f);
	Expect(Detail::GpNear(UpNormalized.Up.Length(), 1.0f, 1.0e-5f),
		"Camera: the returned pose always carries a normalized Up vector");

	Maho::FCameraShakeDesc ZeroShake;
	ZeroShake.DurationSeconds = 0.0f;
	Expect(!Camera->StartShake(ZeroShake),
		"Camera: a zero-length shake is refused");

	Camera->Clear();
	Expect(!Camera->RemoveRig(1u),
		"Camera: Clear() dropped every rig (the old id is now stale)");

	Expect(Detail::GpUninstallOne(Modules, "Camera") && Maho::GetCameraService() == nullptr,
		"Camera: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 6) GameplayRuntime -- behaviour lifecycle (OnSpawn / OnTick / OnEvent / OnDestroy), tick-group
//    ordering, the frame-safe message queue, one-shot vs looping timers and the fixed-step
//    accumulator.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestGameplayRuntimePlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "GameplayRuntime"),
		"GameplayRuntime: InstallBatch loaded GameplayRuntime.dll on its own");
	Maho::IGameplayRuntimeService* Runtime = Maho::GetGameplayRuntimeService();
	Expect(Runtime != nullptr && Maho::GetECSService() == nullptr
			&& Maho::GetGameWorld() == nullptr,
		"GameplayRuntime: the service resolved with NO ECS and NO world dependency");
	if (Runtime == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	std::vector<std::string> Order;

	// ── behaviour lifecycle + tick-group ordering ─────────────────────────────────────────────
	Maho::FEntityBehaviorCallbacks LateCallbacks;
	LateCallbacks.TickGroup = Maho::EBehaviorTickGroupType::PostUpdate;
	LateCallbacks.OnSpawn   = [&Order](std::uint64_t EntityKey)
	{ Order.push_back("spawn:" + std::to_string(EntityKey)); };
	LateCallbacks.OnTick = [&Order](std::uint64_t EntityKey, float StepSeconds)
	{
		Order.push_back("tickLate:" + std::to_string(EntityKey) + ":"
			+ std::to_string(static_cast<double>(StepSeconds)));
	};
	LateCallbacks.OnEvent = [&Order](std::uint64_t EntityKey,
		const Maho::FGameplayMessage& Message)
	{
		Order.push_back("event:" + std::to_string(EntityKey) + ":"
			+ std::to_string(Message.PayloadNumber));
	};
	LateCallbacks.OnDestroy = [&Order](std::uint64_t EntityKey)
	{ Order.push_back("destroy:" + std::to_string(EntityKey)); };

	Maho::FEntityBehaviorCallbacks EarlyCallbacks;
	EarlyCallbacks.TickGroup = Maho::EBehaviorTickGroupType::PrePhysics;
	EarlyCallbacks.OnTick    = [&Order](std::uint64_t EntityKey, float StepSeconds)
	{
		Order.push_back("tickEarly:" + std::to_string(EntityKey) + ":"
			+ std::to_string(static_cast<double>(StepSeconds)));
	};

	const Maho::FBehaviorHandle LateHandle =
		Runtime->AttachBehavior(100ull, "Late", std::move(LateCallbacks));
	const Maho::FBehaviorHandle EarlyHandle =
		Runtime->AttachBehavior(100ull, "Early", std::move(EarlyCallbacks));
	Expect(LateHandle.IsValid() && EarlyHandle.IsValid() && LateHandle != EarlyHandle,
		"GameplayRuntime: two behaviours attached with distinct generational handles");
	Expect(Order.size() == 1u && Order[0] == "spawn:100",
		"GameplayRuntime: OnSpawn runs IMMEDIATELY inside AttachBehavior");
	Expect(Runtime->GetActiveBehaviorCount() == 2u,
		"GameplayRuntime: the host reports both live behaviours");

	Order.clear();
	Runtime->SetFixedTimeStep(0.05);
	Runtime->TickFrame(0.05);
	Expect(Runtime->GetFixedStepCount() == 1u,
		"GameplayRuntime: 0.05 s of frame time at a 0.05 s fixed step is exactly one step");
	Expect(Order.size() == 2u && Order[0].rfind("tickEarly:100", 0u) == 0u
			&& Order[1].rfind("tickLate:100", 0u) == 0u,
		"GameplayRuntime: HARD: PrePhysics ticks BEFORE PostUpdate regardless of attach order");
	Expect(Order[0] == "tickEarly:100:0.050000" && Order[1] == "tickLate:100:0.050000",
		"GameplayRuntime: every behaviour receives the configured fixed step, not the frame delta");
	Expect(Detail::GpNear(Runtime->GetWorldTimeSeconds(), 0.05, 1.0e-9),
		"GameplayRuntime: the world clock accumulates the executed fixed steps");

	// ── fixed-step accumulator ────────────────────────────────────────────────────────────────
	Runtime->SetFixedTimeStep(0.1);
	Runtime->TickFrame(0.35);
	Expect(Runtime->GetFixedStepCount() == 3u,
		"GameplayRuntime: HARD: a 0.35 s frame is clamped to 0.25 s, so it runs 2 more steps "
		"(3 total, 0.05 carried)");
	Order.clear();
	Runtime->TickFrame(0.1);
	Expect(Runtime->GetFixedStepCount() == 4u && Order.size() == 2u,
		"GameplayRuntime: the carried remainder plus a longer frame completes exactly one more step");
	Order.clear();
	Runtime->TickFrame(0.0);
	Expect(Runtime->GetFixedStepCount() == 4u && Order.empty(),
		"GameplayRuntime: a zero-length frame executes no step");

	// ── frame-safe message bus ────────────────────────────────────────────────────────────────
	std::vector<std::string> Deliveries;
	int                      CallbackPublishes = 0;
	const Maho::FMessageSubscriptionHandle ChannelSub = Runtime->SubscribeMessage(777ull,
		[&Deliveries](const Maho::FGameplayMessage& Message)
		{ Deliveries.push_back("channel777:" + std::to_string(Message.PayloadNumber)); });
	const Maho::FMessageSubscriptionHandle WildcardSub = Runtime->SubscribeMessage(0ull,
		[&Deliveries, &Runtime, &CallbackPublishes](const Maho::FGameplayMessage& Message)
		{
			Deliveries.push_back("any:" + std::to_string(Message.ChannelTagId));
			if (Message.ChannelTagId == 9ull && CallbackPublishes < 1)
			{
				++CallbackPublishes;
				Maho::FGameplayMessage Nested;
				Nested.ChannelTagId  = 10ull;
				Nested.PayloadNumber = 3.0;
				Runtime->PublishMessage(Nested);
			}
		});
	Expect(ChannelSub.IsValid() && WildcardSub.IsValid(),
		"GameplayRuntime: a channel subscription and a wildcard subscription are both live");
	Expect(!Runtime->SubscribeMessage(1ull, Maho::IGameplayRuntimeService::FMessageCallback{}).IsValid(),
		"GameplayRuntime: an empty subscription callback is refused");

	Maho::FGameplayMessage Broadcast;
	Broadcast.ChannelTagId  = 777ull;
	Broadcast.SenderEntityKey = 42ull;
	Broadcast.PayloadNumber = 1.0;
	Runtime->PublishMessage(Broadcast);
	Expect(Runtime->GetPendingMessageCount() == 1u && Deliveries.empty(),
		"GameplayRuntime: PublishMessage only ENQUEUES (nothing is delivered re-entrantly)");
	Expect(Runtime->PumpMessages() == 1u && Deliveries.size() == 2u,
		"GameplayRuntime: one pump delivered the message to both matching subscriptions");
	Expect(Deliveries[0] == "channel777:1.000000" && Deliveries[1] == "any:777",
		"GameplayRuntime: delivery order is subscription REGISTRATION order (channel, then wildcard)");

	// A targeted message reaches the subscriptions AND the behaviours of that entity.
	Deliveries.clear();
	Order.clear();
	Maho::FGameplayMessage Targeted;
	Targeted.ChannelTagId    = 555ull;
	Targeted.TargetEntityKey = 100ull;
	Targeted.PayloadNumber   = 2.0;
	Runtime->PublishMessage(Targeted);
	(void)Runtime->PumpMessages();
	Expect(Deliveries.size() == 1u && Deliveries[0] == "any:555" && Order.size() == 1u
			&& Order[0] == "event:100:2.000000",
		"GameplayRuntime: a targeted message reaches the wildcard subscription FIRST and then the "
		"entity's behaviours (subscriptions before behaviours)");

	// A message published DURING a pump is delivered by the NEXT pump, never recursively.
	Deliveries.clear();
	Maho::FGameplayMessage Trigger;
	Trigger.ChannelTagId  = 9ull;
	Trigger.PayloadNumber = 1.0;
	Runtime->PublishMessage(Trigger);
	(void)Runtime->PumpMessages();
	Expect(Runtime->GetPendingMessageCount() == 1u && CallbackPublishes == 1,
		"GameplayRuntime: HARD: a message published from inside a handler stays QUEUED");
	Deliveries.clear();
	(void)Runtime->PumpMessages();
	Expect(Deliveries.size() == 1u && Deliveries[0] == "any:10"
			&& Runtime->GetPendingMessageCount() == 0u,
		"GameplayRuntime: the nested message is delivered by the NEXT pump (no recursion, no loss)");

	// A publish inside a fixed step is seen by the behaviours of the SAME step (safe step order).
	Order.clear();
	Runtime->PublishMessage(Targeted);
	Runtime->TickFrame(0.1);
	Expect(Order.size() == 3u && Order[0] == "event:100:2.000000"
			&& Order[1].rfind("tickEarly", 0u) == 0u,
		"GameplayRuntime: HARD: inside one fixed step the order is pump -> behaviours, so a message "
		"published by the caller is visible to the same step");

	// ── timers: one-shot, looping, pause ──────────────────────────────────────────────────────
	Runtime->SetFixedTimeStep(0.05);
	int OneShotFires = 0;
	int LoopFires    = 0;
	const Maho::FTimerHandle OneShot = Runtime->SetTimer(0.1, false,
		[&OneShotFires]() { ++OneShotFires; });
	const Maho::FTimerHandle Loop = Runtime->SetTimer(0.1, true, [&LoopFires]() { ++LoopFires; });
	Expect(OneShot.IsValid() && Loop.IsValid() && Runtime->GetActiveTimerCount() == 2u,
		"GameplayRuntime: one one-shot timer and one looping timer are live");
	Expect(!Runtime->SetTimer(0.0, false, []() {}).IsValid()
			&& !Runtime->SetTimer(-1.0, false, []() {}).IsValid()
			&& !Runtime->SetTimer(std::numeric_limits<double>::quiet_NaN(), false, []() {}).IsValid()
			&& !Runtime->SetTimer(0.5, false, Maho::IGameplayRuntimeService::FTimerCallback{}).IsValid(),
		"GameplayRuntime: a non-positive / non-finite delay or an empty body is refused");

	Runtime->TickFrame(0.1);
	Expect(OneShotFires == 1 && LoopFires == 1,
		"GameplayRuntime: after 0.1 s the one-shot fired once and the looping timer fired once");
	Expect(Runtime->GetActiveTimerCount() == 1u,
		"GameplayRuntime: a fired one-shot releases its slot immediately");
	Runtime->TickFrame(0.15);
	Runtime->TickFrame(0.15);
	Expect(OneShotFires == 1 && LoopFires == 4,
		"GameplayRuntime: HARD: the one-shot never fires again while the loop fires three more times "
		"(0.3 s / 0.1 s)");
	Expect(Runtime->PauseTimer(Loop, true), "GameplayRuntime: the looping timer paused");
	Runtime->TickFrame(0.15);
	Expect(LoopFires == 4,
		"GameplayRuntime: a paused timer does not accumulate while the fixed steps run");
	Expect(Runtime->PauseTimer(Loop, false), "GameplayRuntime: the looping timer resumed");
	Runtime->TickFrame(0.1);
	Expect(LoopFires == 5, "GameplayRuntime: the resumed timer keeps its phase and fires again");
	Expect(Runtime->ClearTimer(Loop) && !Runtime->ClearTimer(Loop)
			&& Runtime->GetActiveTimerCount() == 0u,
		"GameplayRuntime: ClearTimer removes it and a stale handle answers false");

	// ── pause phase ───────────────────────────────────────────────────────────────────────────
	Order.clear();
	const std::uint64_t StepsBeforePause = Runtime->GetFixedStepCount();
	Runtime->SetGamePhase(Maho::EGamePhaseType::Paused);
	Runtime->TickFrame(0.5);
	Expect(Runtime->GetFixedStepCount() == StepsBeforePause && Order.empty(),
		"GameplayRuntime: HARD: a paused session executes no fixed step and ticks no behaviour");
	Runtime->SetGamePhase(Maho::EGamePhaseType::Playing);
	Runtime->TickFrame(0.05);
	Expect(Runtime->GetFixedStepCount() == StepsBeforePause + 1u,
		"GameplayRuntime: leaving Paused resumes with no catch-up burst");

	// ── detach / stale handles / entity teardown ──────────────────────────────────────────────
	Order.clear();
	Expect(Runtime->DetachBehavior(LateHandle) && Order.size() == 1u
			&& Order[0] == "destroy:100",
		"GameplayRuntime: DetachBehavior runs OnDestroy exactly once");
	Expect(!Runtime->DetachBehavior(LateHandle) && Runtime->GetActiveBehaviorCount() == 1u,
		"GameplayRuntime: HARD: a stale handle is REJECTED (no use-after-free, no double destroy)");
	Expect(Runtime->DestroyEntityBehaviors(100ull) == 1u
			&& Runtime->GetActiveBehaviorCount() == 0u,
		"GameplayRuntime: DestroyEntityBehaviors tears down every behaviour of one entity");

	// A behaviour attached to entity 0 is a legal "world" behaviour.
	Maho::FEntityBehaviorCallbacks WorldCallbacks;
	WorldCallbacks.OnTick = [](std::uint64_t, float) {};
	const Maho::FBehaviorHandle WorldHandle =
		Runtime->AttachBehavior(0ull, "World", std::move(WorldCallbacks));
	Expect(WorldHandle.IsValid(), "GameplayRuntime: entity key 0 is a legal world behaviour");

	Runtime->Clear();
	Expect(Runtime->GetActiveBehaviorCount() == 0u && Runtime->GetActiveTimerCount() == 0u
			&& Runtime->GetPendingMessageCount() == 0u && Runtime->GetFixedStepCount() == 0u
			&& Detail::GpNear(Runtime->GetWorldTimeSeconds(), 0.0, 1.0e-12)
			&& Detail::GpNear(Runtime->GetFixedTimeStep(), 1.0 / 60.0, 1.0e-12)
			&& Runtime->GetGamePhase() == Maho::EGamePhaseType::Playing,
		"GameplayRuntime: Clear() restores the CONSTRUCTION state (60 Hz, Playing, empty tables)");
	Expect(!Runtime->DetachBehavior(WorldHandle),
		"GameplayRuntime: every handle is stale after Clear()");
	Expect(Runtime->SubscribeMessage(1ull, [](const Maho::FGameplayMessage&) {}) .IsValid(),
		"GameplayRuntime: the service is still fully usable after Clear()");

	Expect(Detail::GpUninstallOne(Modules, "GameplayRuntime")
			&& Maho::GetGameplayRuntimeService() == nullptr,
		"GameplayRuntime: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 7) Ability -- attribute Base / Current / clamp, the four effect shapes, tag grant / expiry,
//    ability cooldown / cost / tag gating and the drained cue queue.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestAbilityPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "Ability"),
		"Ability: InstallBatch loaded Ability.dll on its own");
	Maho::IAbilityService* Abilities = Maho::GetAbilityService();
	Expect(Abilities != nullptr && Maho::GetGameplayTagService() == nullptr
			&& Maho::GetGameplayRuntimeService() == nullptr,
		"Ability: the service resolved with NO tag provider and NO runtime host (tags are plain ids)");
	if (Abilities == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	constexpr std::uint64_t KPlayer = 1001ull;
	constexpr std::uint64_t KTarget = 3003ull;

	// ── attribute set: Base / Current / clamp / unbounded side ────────────────────────────────
	Expect(Abilities->SetEntityAttribute(KPlayer,
			   Maho::FAttributeDesc{ "Health", 100.0f, 0.0f, 150.0f })
			&& Abilities->SetEntityAttribute(KPlayer,
				Maho::FAttributeDesc{ "Mana", 50.0f, 0.0f, 100.0f })
			&& Abilities->SetEntityAttribute(KPlayer,
				Maho::FAttributeDesc{ "Armor", 10.0f, 0.0f, 0.0f }),
		"Ability: three attributes authored (two bounded, one unbounded)");
	Expect(!Abilities->SetEntityAttribute(KPlayer, Maho::FAttributeDesc{ "", 1.0f, 0.0f, 0.0f })
			&& !Abilities->SetEntityAttribute(KPlayer,
				Maho::FAttributeDesc{ "NaN", std::numeric_limits<float>::quiet_NaN(), 0.0f, 1.0f }),
		"Ability: an empty name and a non-finite value are refused");
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Health"), 100.0f, 1.0e-6f)
			&& Detail::GpNear(Abilities->GetAttributeCurrent(KPlayer, "Health"), 100.0f, 1.0e-6f),
		"Ability: a fresh attribute reports Base == Current == the authored value");

	// The base is clamped into [Min, Max] on write.
	Expect(Detail::GpNear(Abilities->ModifyAttributeBase(KPlayer, "Health", 500.0f), 150.0f, 1.0e-6f)
			&& Detail::GpNear(Abilities->ModifyAttributeBase(KPlayer, "Health", -1000.0f), 0.0f, 1.0e-6f),
		"Ability: HARD: ModifyAttributeBase clamps into [Min, Max] (150 then 0)");
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Unknown"), 0.0f, 1.0e-12f),
		"Ability: an unknown attribute reads 0 instead of dereferencing nothing");
	(void)Abilities->ModifyAttributeBase(KPlayer, "Health", 120.0f);

	// The base-attribute primitives above emit their own cue when a live effect re-shapes the value,
	// so the queue is drained here and the next assertion measures the instant effect alone.
	std::vector<Maho::FGameplayCueEvent> SetupCues;
	(void)Abilities->DrainCueEvents(SetupCues);

	// ── Instant effect: pulses into the BASE and expires on the next tick ────────────────────
	Maho::FGameplayEffectDesc InstantEffect;
	InstantEffect.EffectId     = 1u;
	InstantEffect.DurationType = Maho::EAbilityEffectDurationType::Instant;
	InstantEffect.CueTagId     = 900u;
	InstantEffect.Modifiers    = { Maho::FGameplayEffectModifier{ "Health",
		Maho::EAbilityModifierOpType::Add, 20.0f } };
	Expect(Abilities->RegisterEffect(InstantEffect), "Ability: the Instant effect registered");
	const Maho::FActiveEffectHandle InstantHandle =
		Abilities->ApplyEffect(KPlayer, KPlayer, 1u);
	Expect(InstantHandle.IsValid(), "Ability: the Instant effect produced a live instance handle");
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Health"), 140.0f, 1.0e-5f)
			&& Detail::GpNear(Abilities->GetAttributeCurrent(KPlayer, "Health"), 140.0f, 1.0e-5f),
		"Ability: HARD: an Instant Add modifier pulsed +20 into the BASE (120 -> 140)");
	Expect(Abilities->GetActiveEffectCount(KPlayer) == 1u,
		"Ability: an Instant instance stays inspectable until the next tick");
	Abilities->Tick(1.0f / 60.0f);
	Expect(Abilities->GetActiveEffectCount(KPlayer) == 0u
			&& Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Health"), 140.0f, 1.0e-5f),
		"Ability: the Instant instance expired on the tick but its +20 stayed in the base");

	std::vector<Maho::FGameplayCueEvent> Cues;
	const std::size_t ImmediateCues = Abilities->DrainCueEvents(Cues);
	Expect(ImmediateCues == 1u && Cues.back().CueTagId == 900u
			&& Detail::GpNear(Cues.back().Magnitude, 20.0f, 1.0e-5f),
		"Ability: the instant pulse emitted exactly one cue carrying its magnitude");
	Expect(Abilities->DrainCueEvents(Cues) == 0u,
		"Ability: the cue queue is drained, not copied (a second drain adds nothing)");

	// Clamping applies to the pulsed base as well.
	Maho::FGameplayEffectDesc HealEffect = InstantEffect;
	HealEffect.EffectId                  = 2u;
	HealEffect.Modifiers[0].Magnitude     = 100.0f;
	Expect(Abilities->RegisterEffect(HealEffect)
			&& Abilities->ApplyEffect(KPlayer, KPlayer, 2u).IsValid()
			&& Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Health"), 150.0f, 1.0e-5f),
		"Ability: HARD: an over-heal is clamped to MaxValue (140 + 100 -> 150)");
	Abilities->Tick(1.0f / 60.0f);
	Cues.clear();
	(void)Abilities->DrainCueEvents(Cues);

	// ── Duration effect: Add + Multiply + Override on the unbounded attribute ────────────────
	Maho::FGameplayEffectDesc DurationEffect;
	DurationEffect.EffectId        = 10u;
	DurationEffect.DurationType    = Maho::EAbilityEffectDurationType::HasDuration;
	DurationEffect.DurationSeconds = 1.0f;
	DurationEffect.CueTagId        = 901u;
	DurationEffect.Modifiers       = {
		Maho::FGameplayEffectModifier{ "Armor", Maho::EAbilityModifierOpType::Add, 5.0f },
		Maho::FGameplayEffectModifier{ "Armor", Maho::EAbilityModifierOpType::Multiply, 1.0f },
	};
	Expect(Abilities->RegisterEffect(DurationEffect), "Ability: the duration effect registered");
	const Maho::FActiveEffectHandle DurationHandle =
		Abilities->ApplyEffect(KPlayer, KPlayer, 10u);
	Expect(DurationHandle.IsValid() && Abilities->GetActiveEffectCount(KPlayer) == 1u,
		"Ability: the duration effect is a live instance");
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Armor"), 10.0f, 1.0e-5f)
			&& Detail::GpNear(Abilities->GetAttributeCurrent(KPlayer, "Armor"), 30.0f, 1.0e-5f),
		"Ability: HARD: the documented fold order is (Base + Add) * (1 + Multiply) = (10 + 5) * 2 = 30, "
		"and the BASE is untouched by a durational modifier");

	// A second, Override effect wins over the base value but still folds through Add / Multiply.
	Maho::FGameplayEffectDesc OverrideEffect;
	OverrideEffect.EffectId        = 11u;
	OverrideEffect.DurationType    = Maho::EAbilityEffectDurationType::HasDuration;
	OverrideEffect.DurationSeconds = 0.5f;
	OverrideEffect.Modifiers       = { Maho::FGameplayEffectModifier{ "Armor",
		Maho::EAbilityModifierOpType::Override, 7.0f } };
	Expect(Abilities->RegisterEffect(OverrideEffect), "Ability: the Override effect registered");
	Expect(Abilities->ApplyEffect(KPlayer, KPlayer, 11u).IsValid()
			&& Detail::GpNear(Abilities->GetAttributeCurrent(KPlayer, "Armor"), 24.0f, 1.0e-5f),
		"Ability: HARD: an Override replaces the base term only -- (7 + 5) * 2 == 24, so Add and "
		"Multiply still apply on top of it");

	// Expiry: after the override elapses the other effect still shapes the value.
	Abilities->Tick(0.6f);
	Expect(Abilities->GetActiveEffectCount(KPlayer) == 1u
			&& Detail::GpNear(Abilities->GetAttributeCurrent(KPlayer, "Armor"), 30.0f, 1.0e-4f),
		"Ability: the 0.5 s Override expired while the 1.0 s effect is still live");
	Abilities->Tick(0.5f);
	Expect(Abilities->GetActiveEffectCount(KPlayer) == 0u
			&& Detail::GpNear(Abilities->GetAttributeCurrent(KPlayer, "Armor"), 10.0f, 1.0e-4f),
		"Ability: HARD: when the last effect expires the current value returns to the authored base");
	Cues.clear();
	(void)Abilities->DrainCueEvents(Cues);

	// ── periodic effect: one pulse on application, then one per period ───────────────────────
	Maho::FGameplayEffectDesc PeriodicEffect;
	PeriodicEffect.EffectId        = 20u;
	PeriodicEffect.DurationType    = Maho::EAbilityEffectDurationType::HasDuration;
	PeriodicEffect.DurationSeconds = 2.0f;
	PeriodicEffect.PeriodSeconds   = 0.5f;
	PeriodicEffect.Modifiers       = { Maho::FGameplayEffectModifier{ "Mana",
		Maho::EAbilityModifierOpType::Add, 5.0f } };
	Expect(Abilities->RegisterEffect(PeriodicEffect), "Ability: the periodic effect registered");
	(void)Abilities->ModifyAttributeBase(KPlayer, "Mana", -10.0f); // Mana: 40
	Expect(Abilities->ApplyEffect(KPlayer, KPlayer, 20u).IsValid()
			&& Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Mana"), 45.0f, 1.0e-5f),
		"Ability: a periodic effect pulses once on application (+5 Mana)");
	Abilities->Tick(0.5f);
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Mana"), 50.0f, 1.0e-5f),
		"Ability: the periodic effect pulsed again after one period (+5 Mana)");
	Abilities->Tick(1.0f);
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Mana"), 60.0f, 1.0e-5f),
		"Ability: two more periods produced two more pulses (a long tick does not drop them)");
	Abilities->Tick(0.6f);
	Expect(Abilities->GetActiveEffectCount(KPlayer) == 0u
			&& Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Mana"), 60.0f, 1.0e-5f),
		"Ability: the periodic effect expired on schedule and stopped pulsing");
	Cues.clear();
	(void)Abilities->DrainCueEvents(Cues);

	// ── stacking: AggregateBySource keeps ONE instance and caps the stack count ──────────────
	Expect(Abilities->SetEntityAttribute(KTarget,
			   Maho::FAttributeDesc{ "Armor", 10.0f, 0.0f, 0.0f }),
		"Ability: the second entity's Armor authored");
	Maho::FGameplayEffectDesc StackEffect;
	StackEffect.EffectId        = 30u;
	StackEffect.DurationType    = Maho::EAbilityEffectDurationType::HasDuration;
	StackEffect.DurationSeconds = 5.0f;
	StackEffect.StackingType    = Maho::EAbilityStackingType::AggregateBySource;
	StackEffect.MaxStacks       = 2u;
	StackEffect.Modifiers       = { Maho::FGameplayEffectModifier{ "Armor",
		Maho::EAbilityModifierOpType::Add, 3.0f } };
	Expect(Abilities->RegisterEffect(StackEffect), "Ability: the stacking effect registered");
	const Maho::FActiveEffectHandle StackOne = Abilities->ApplyEffect(KPlayer, KTarget, 30u);
	const Maho::FActiveEffectHandle StackTwo = Abilities->ApplyEffect(KPlayer, KTarget, 30u);
	Expect(StackOne.IsValid() && StackTwo.IsValid() && StackOne == StackTwo
			&& Abilities->GetActiveEffectCount(KTarget) == 1u,
		"Ability: HARD: AggregateBySource stacks onto ONE instance (the same handle twice)");
	Expect(Detail::GpNear(Abilities->GetAttributeCurrent(KTarget, "Armor"), 16.0f, 1.0e-5f),
		"Ability: HARD: two stacks scale the +3 by 2 (10 + 3 * 2 == 16)");
	(void)Abilities->ApplyEffect(KPlayer, KTarget, 30u);
	Expect(Detail::GpNear(Abilities->GetAttributeCurrent(KTarget, "Armor"), 16.0f, 1.0e-5f),
		"Ability: the third application is capped by MaxStacks (still +6, never +9)");
	Cues.clear();
	(void)Abilities->DrainCueEvents(Cues);

	// ── owned tags: explicit grant, effect grant, effect expiry ──────────────────────────────
	Maho::FGameplayEffectDesc TagEffect;
	TagEffect.EffectId        = 40u;
	TagEffect.DurationType    = Maho::EAbilityEffectDurationType::HasDuration;
	TagEffect.DurationSeconds = 0.5f;
	TagEffect.GrantedTags     = { 55u, 56u };
	TagEffect.CueTagId        = 66u;
	Expect(Abilities->RegisterEffect(TagEffect), "Ability: the tag-granting effect registered");
	Abilities->AddOwnedTag(KPlayer, 42u);
	Abilities->AddOwnedTag(KPlayer, 42u);
	Expect(Abilities->HasOwnedTag(KPlayer, 42u),
		"Ability: an explicit tag grant is idempotent");
	const std::vector<std::uint64_t> TagsBefore = Abilities->GetOwnedTags(KPlayer);
	Expect(std::is_sorted(TagsBefore.begin(), TagsBefore.end())
			&& std::adjacent_find(TagsBefore.begin(), TagsBefore.end()) == TagsBefore.end(),
		"Ability: GetOwnedTags is ASCENDING and de-duplicated");
	Expect(Abilities->ApplyEffect(KPlayer, KPlayer, 40u).IsValid()
			&& Abilities->HasOwnedTag(KPlayer, 55u) && Abilities->HasOwnedTag(KPlayer, 56u),
		"Ability: a live effect grants its tags to the target");
	Expect(!Abilities->RemoveOwnedTag(KPlayer, 55u),
		"Ability: HARD: RemoveOwnedTag cannot delete a tag another live effect granted");
	Expect(Abilities->RemoveOwnedTag(KPlayer, 42u) && !Abilities->HasOwnedTag(KPlayer, 42u),
		"Ability: an explicit tag can be removed again");
	Abilities->Tick(0.6f);
	Expect(!Abilities->HasOwnedTag(KPlayer, 55u) && !Abilities->HasOwnedTag(KPlayer, 56u),
		"Ability: HARD: expiring the effect reclaimed BOTH of its granted tags");
	Cues.clear();
	(void)Abilities->DrainCueEvents(Cues);

	// ── GameplayAbility: cooldown / cost / tag gating / cancel / block ────────────────────────
	Maho::FAbilityDesc Fireball;
	Fireball.AbilityId            = 500u;
	Fireball.Name                 = "Fireball";
	Fireball.AbilityTagId         = 5000u;
	Fireball.CooldownSeconds      = 2.0f;
	Fireball.CostAttributeName    = "Mana";
	Fireball.CostAmount           = 10.0f;
	Fireball.ActivationRequiredTags = { 77u };
	Fireball.ActivationBlockedTags  = { 88u };
	Fireball.CancelAbilitiesWithTags = { 99u };
	Fireball.BlockAbilitiesWithTags  = { 98u };
	Fireball.EffectToApplyOnCommit   = 40u;
	Expect(Abilities->RegisterAbility(Fireball) && !Abilities->RegisterAbility(Maho::FAbilityDesc{}),
		"Ability: the Fireball ability registered and an id-0 ability is refused");
	Expect(Abilities->GrantAbility(KPlayer, 500u) && !Abilities->GrantAbility(KPlayer, 999u),
		"Ability: granting a known ability succeeds, an unknown one does not");

	Abilities->AddOwnedTag(KPlayer, 77u);
	Expect(Abilities->CanActivateAbility(KPlayer, 500u) == Maho::EAbilityActivationResultType::Succeeded,
		"Ability: with the required tag and enough mana the gate opens");
	Abilities->AddOwnedTag(KPlayer, 88u);
	Expect(Abilities->CanActivateAbility(KPlayer, 500u) == Maho::EAbilityActivationResultType::BlockedByTag,
		"Ability: HARD: a blocking tag closes the gate with BlockedByTag");
	Expect(Abilities->RemoveOwnedTag(KPlayer, 88u),
		"Ability: the blocking tag removed again");

	// A second ability (tag 99) whose durational effect keeps it active, plus a third one (tag 98)
	// that exists purely to prove `BlockAbilitiesWithTags` blocks a live ability.
	Maho::FGameplayEffectDesc ChannelEffect;
	ChannelEffect.EffectId        = 41u;
	ChannelEffect.DurationType    = Maho::EAbilityEffectDurationType::HasDuration;
	ChannelEffect.DurationSeconds = 5.0f;
	Maho::FGameplayEffectDesc BlockerEffect = ChannelEffect;
	BlockerEffect.EffectId                   = 42u;
	Expect(Abilities->RegisterEffect(ChannelEffect) && Abilities->RegisterEffect(BlockerEffect),
		"Ability: the channel and blocker effects registered");
	Maho::FAbilityDesc Channel;
	Channel.AbilityId             = 501u;
	Channel.Name                  = "Channel";
	Channel.AbilityTagId          = 99u;
	Channel.EffectToApplyOnCommit = 41u;
	Maho::FAbilityDesc Blocker;
	Blocker.AbilityId             = 504u;
	Blocker.Name                  = "Blocker";
	Blocker.AbilityTagId          = 98u;
	Blocker.EffectToApplyOnCommit = 42u;
	Expect(Abilities->RegisterAbility(Channel) && Abilities->GrantAbility(KPlayer, 501u)
			&& Abilities->RegisterAbility(Blocker) && Abilities->GrantAbility(KPlayer, 504u),
		"Ability: the channeling and blocking abilities registered and granted");
	Expect(Abilities->TryActivateAbility(KPlayer, 501u, 0ull)
			== Maho::EAbilityActivationResultType::Succeeded,
		"Ability: the channeling ability activated");
	Expect(Abilities->TryActivateAbility(KPlayer, 504u, 0ull)
			== Maho::EAbilityActivationResultType::Succeeded,
		"Ability: the blocking ability activated (both durational effects keep them live)");
	Expect(Abilities->CanActivateAbility(KPlayer, 500u)
			== Maho::EAbilityActivationResultType::BlockedByTag,
		"Ability: HARD: while the tag-98 ability is ACTIVE its tag blocks the Fireball "
		"(BlockAbilitiesWithTags is observable)");
	Expect(Abilities->CancelAbilitiesByTag(KPlayer, 98u) == 1u,
		"Ability: the blocker was cancelled explicitly");
	Expect(Abilities->CanActivateAbility(KPlayer, 500u)
			== Maho::EAbilityActivationResultType::Succeeded,
		"Ability: with the blocker gone the Fireball gate is open again");

	// The Fireball activation cancels the channel, pays the cost, starts the cooldown and commits.
	// The cancellation above already queued its own cue, so the queue is flushed first and the next
	// drain measures the activation alone.
	std::vector<Maho::FGameplayCueEvent> StaleCues;
	(void)Abilities->DrainCueEvents(StaleCues);
	const float ManaBefore = Abilities->GetAttributeBase(KPlayer, "Mana");
	Expect(Abilities->TryActivateAbility(KPlayer, 500u, 0ull)
			== Maho::EAbilityActivationResultType::Succeeded,
		"Ability: the Fireball activated through the whole lifecycle");
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Mana"), ManaBefore - 10.0f, 1.0e-5f),
		"Ability: HARD: the cost was paid from the BASE attribute (-10 Mana)");
	Expect(Detail::GpNear(Abilities->GetCooldownRemaining(KPlayer, 500u), 2.0f, 1.0e-5f),
		"Ability: the cooldown started at exactly the authored 2 s");
	Expect(Abilities->CanActivateAbility(KPlayer, 500u)
			== Maho::EAbilityActivationResultType::OnCooldown,
		"Ability: a second request is refused with OnCooldown");
	Expect(Abilities->CancelAbilitiesByTag(KPlayer, 99u) == 0u,
		"Ability: HARD: the channel was already cancelled by CancelAbilitiesWithTags");
	Expect(Abilities->HasOwnedTag(KPlayer, 55u),
		"Ability: the committed effect granted its tag on the committing entity");

	std::vector<Maho::FGameplayCueEvent> ActivationCues;
	const std::size_t DrainedCues = Abilities->DrainCueEvents(ActivationCues);
	std::size_t ActivationCueIndex = ActivationCues.size();
	std::size_t CommitCueIndex     = ActivationCues.size();
	for (std::size_t Index = 0; Index < ActivationCues.size(); ++Index)
	{
		if (ActivationCues[Index].CueTagId == 5000u)
		{
			ActivationCueIndex = Index;
		}
		if (ActivationCues[Index].CueTagId == 66u)
		{
			CommitCueIndex = Index;
		}
	}
	Expect(DrainedCues >= 2u && ActivationCueIndex < ActivationCues.size()
			&& CommitCueIndex > ActivationCueIndex,
		"Ability: HARD: the activation cue precedes the committed effect's cue in the drained queue");

	Abilities->Tick(2.1f);
	Expect(Detail::GpNear(Abilities->GetCooldownRemaining(KPlayer, 500u), 0.0f, 1.0e-6f),
		"Ability: the cooldown drained to zero over 2.1 s");

	// Cost / required-tag / unknown gates, each with its own result value.
	Maho::FAbilityDesc Expensive;
	Expensive.AbilityId         = 502u;
	Expensive.Name              = "Expensive";
	Expensive.CostAttributeName = "Mana";
	Expensive.CostAmount        = 9999.0f;
	Maho::FAbilityDesc NeedsTag;
	NeedsTag.AbilityId             = 503u;
	NeedsTag.Name                  = "NeedsTag";
	NeedsTag.ActivationRequiredTags = { 1234u };
	Expect(Abilities->RegisterAbility(Expensive) && Abilities->RegisterAbility(NeedsTag)
			&& Abilities->GrantAbility(KPlayer, 502u) && Abilities->GrantAbility(KPlayer, 503u),
		"Ability: the cost-gated and tag-gated abilities registered and granted");
	Expect(Abilities->CanActivateAbility(KPlayer, 502u)
			== Maho::EAbilityActivationResultType::InsufficientCost,
		"Ability: HARD: an unaffordable ability answers InsufficientCost");
	Expect(Abilities->CanActivateAbility(KPlayer, 503u)
			== Maho::EAbilityActivationResultType::MissingRequiredTag,
		"Ability: HARD: a missing required tag answers MissingRequiredTag");
	Expect(Abilities->CanActivateAbility(KPlayer, 9999u)
			== Maho::EAbilityActivationResultType::UnknownAbility,
		"Ability: an unknown ability id answers UnknownAbility");
	Expect(Abilities->TryActivateAbility(KPlayer, 9999u, 0ull)
			== Maho::EAbilityActivationResultType::UnknownAbility,
		"Ability: an unknown id cannot activate, and nothing was mutated");

	// RemoveActiveEffect only accepts the owning entity's handle.
	const Maho::FActiveEffectHandle Removable = Abilities->ApplyEffect(KPlayer, KTarget, 30u);
	Expect(Removable.IsValid() && !Abilities->RemoveActiveEffect(KPlayer, Removable),
		"Ability: a foreign-entity handle is rejected by RemoveActiveEffect");
	Expect(Abilities->RemoveActiveEffect(KTarget, Removable),
		"Ability: the owning entity removed the effect");
	Expect(!Abilities->RemoveActiveEffect(KTarget, Removable),
		"Ability: HARD: the removed handle is stale and cannot remove a recycled slot");

	Abilities->Clear();
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayer, "Health"), 0.0f, 1.0e-6f)
			&& Abilities->GetActiveEffectCount(KTarget) == 0u
			&& Abilities->GetOwnedTags(KPlayer).empty(),
		"Ability: Clear() drops every entity, effect, ability and cue");

	Expect(Detail::GpUninstallOne(Modules, "Ability") && Maho::GetAbilityService() == nullptr,
		"Ability: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 8) Navigation -- 2.5D tiled triangle rasterization, slope / step filtering, incremental dirty-tile
//    rebuild, cross-tile A* + string pulling (byte-identical twice) and 2D reciprocal avoidance.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
namespace Detail
{

/// @brief Two triangles covering `[-2, 66] x [-2, 66]` at `y == 0` (a flat four-tile floor).
[[nodiscard]] inline std::array<Maho::FNavInputTriangle, 2> GpMakeFloorTriangles()
{
	std::array<Maho::FNavInputTriangle, 2> Triangles{};
	Triangles[0].A = Maho::FVec3{ -2.0f, 0.0f, -2.0f };
	Triangles[0].B = Maho::FVec3{ 66.0f, 0.0f, -2.0f };
	Triangles[0].C = Maho::FVec3{ 66.0f, 0.0f, 66.0f };
	Triangles[1].A = Maho::FVec3{ -2.0f, 0.0f, -2.0f };
	Triangles[1].B = Maho::FVec3{ 66.0f, 0.0f, 66.0f };
	Triangles[1].C = Maho::FVec3{ -2.0f, 0.0f, 66.0f };
	return Triangles;
}

} // namespace Detail

inline void TestNavigationPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "Navigation"),
		"Navigation: InstallBatch loaded Navigation.dll on its own");
	Maho::INavigationService* Nav = Maho::GetNavigationService();
	Expect(Nav != nullptr && Maho::GetPhysicsService() == nullptr && Maho::GetAIService() == nullptr,
		"Navigation: the service resolved with NO physics / NO AI dependency");
	if (Nav == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FNavTileConfig Config;
	Config.TileSizeMeters      = 32.0f;
	Config.CellSizeMeters      = 0.5f;
	Config.AgentRadius         = 0.4f;
	Config.AgentHeight         = 1.8f;
	Config.MaxStepHeight       = 0.35f;
	Config.MaxWalkableSlopeDeg = 45.0f;
	Expect(Nav->Configure(Config), "Navigation: a 32 m / 0.5 m tile configuration applied");
	Maho::FNavTileConfig BadConfig = Config;
	BadConfig.CellSizeMeters       = 0.0f;
	Expect(!Nav->Configure(BadConfig), "Navigation: a zero cell size is refused");
	BadConfig = Config;
	BadConfig.MaxWalkableSlopeDeg = std::numeric_limits<float>::quiet_NaN();
	Expect(!Nav->Configure(BadConfig), "Navigation: a non-finite slope limit is refused");
	Expect(Nav->GetDirtyTileCount() == 0u,
		"Navigation: a freshly configured service holds no dirty tile");

	// ── 2.5D rasterization of four tiles from two big triangles ───────────────────────────────
	const std::array<Maho::FNavInputTriangle, 2> Floor = Detail::GpMakeFloorTriangles();
	std::uint32_t AuthoredTiles = 0u;
	for (std::int32_t TileZ = 0; TileZ < 2; ++TileZ)
	{
		for (std::int32_t TileX = 0; TileX < 2; ++TileX)
		{
			AuthoredTiles += Nav->BuildTileFromTriangles(TileX, TileZ, Floor) ? 1u : 0u;
		}
	}
	Expect(AuthoredTiles == 4u && Nav->GetTileCount() == 4u,
		"Navigation: all four 64 x 64-cell tiles rasterized from the shared floor triangles");
	Expect(Nav->GetDirtyTileCount() == 0u,
		"Navigation: an explicit BuildTileFromTriangles clears that tile's dirty flag");

	Expect(Nav->IsPointWalkable(Maho::FVec3{ 5.0f, 0.0f, 5.0f })
			&& Nav->IsPointWalkable(Maho::FVec3{ 31.0f, 0.2f, 31.0f })
			&& Nav->IsPointWalkable(Maho::FVec3{ 60.0f, 0.0f, 60.0f }),
		"Navigation: points on the baked floor are walkable (including a point inside the "
		"MaxStepHeight band)");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 5.0f, 2.0f, 5.0f }),
		"Navigation: HARD: a point floating 2 m above the surface is NOT on the navmesh");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ -50.0f, 0.0f, -50.0f }),
		"Navigation: a point over an unauthored tile is not walkable");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f }),
		"Navigation: a non-finite query point is not walkable");

	// A steep triangle bakes nothing (the slope filter runs on the triangle normal).
	std::array<Maho::FNavInputTriangle, 1> Wall{};
	Wall[0].A = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Wall[0].B = Maho::FVec3{ 0.0f, 10.0f, 0.0f };
	Wall[0].C = Maho::FVec3{ 10.0f, 0.0f, 0.0f };
	Expect(!Nav->BuildTileFromTriangles(4, 0, Wall),
		"Navigation: HARD: a vertical triangle is rejected by the 45-degree slope filter");
	Expect(Nav->GetTileCount() == 5u,
		"Navigation: the empty tile is still authored (a rebuild cannot resurrect stale surface)");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 130.0f, 0.0f, 5.0f }),
		"Navigation: the empty tile answers not-walkable everywhere");

	// ── cross-tile A* + string pulling ────────────────────────────────────────────────────────
	Maho::FNavPathResult FirstPath;
	Maho::FNavPathResult SecondPath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   FirstPath)
			&& FirstPath.bFound && FirstPath.Waypoints.size() >= 2u,
		"Navigation: a cross-tile path from (2,0,2) to (60,0,60) was found");
	Expect(FirstPath.VisitedNodes > 0u, "Navigation: the A* run reports the nodes it explored");
	Expect(FirstPath.Waypoints.front().X > 1.0f && FirstPath.Waypoints.front().X < 3.0f
			&& FirstPath.Waypoints.front().Z > 1.0f && FirstPath.Waypoints.front().Z < 3.0f,
		"Navigation: the first waypoint is the SNAPPED start cell centre");
	Expect(std::fabs(FirstPath.Waypoints.back().X - 60.0f) < 1.0f
			&& std::fabs(FirstPath.Waypoints.back().Z - 60.0f) < 1.0f,
		"Navigation: the last waypoint is the snapped goal cell centre");
	const float DirectDistance = std::sqrt((60.0f - 2.0f) * (60.0f - 2.0f)
		+ (60.0f - 2.0f) * (60.0f - 2.0f));
	Expect(FirstPath.Waypoints.size() == 2u
			&& FirstPath.TotalLength >= DirectDistance - 2.0f
			&& FirstPath.TotalLength <= DirectDistance + 4.0f,
		"Navigation: HARD: on open floor string pulling collapses the cell chain to a straight "
		"two-point path whose length matches the direct distance");

	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   SecondPath)
			&& SecondPath.Waypoints.size() == FirstPath.Waypoints.size()
			&& SecondPath.TotalLength == FirstPath.TotalLength
			&& SecondPath.VisitedNodes == FirstPath.VisitedNodes
			&& Detail::GpSameBytes(FirstPath.Waypoints.data(), SecondPath.Waypoints.data(),
				FirstPath.Waypoints.size() * sizeof(Maho::FVec3)),
		"Navigation: HARD: two identical FindPath calls are BYTE-IDENTICAL (waypoints, length, "
		"visited count)");

	// An unreachable goal reports bFound == false but still reports the explored work.
	Maho::FNavPathResult Unreachable;
	Expect(!Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ -50.0f, 0.0f, -50.0f },
			   Unreachable)
			&& Unreachable.Waypoints.empty(),
		"Navigation: a goal outside every authored tile is unreachable (empty path)");

	// ── dynamic obstacle: only the overlapped tiles rebuild ──────────────────────────────────
	Maho::FNavObstacleBox WallBox;
	WallBox.ObstacleId = 7u;
	WallBox.Min        = Maho::FVec3{ -10.0f, -1.0f, 20.0f };
	WallBox.Max        = Maho::FVec3{ 40.0f, 3.0f, 22.0f };
	Expect(Nav->AddDynamicObstacle(WallBox), "Navigation: a dynamic obstacle box added");
	Expect(!Nav->AddDynamicObstacle(Maho::FNavObstacleBox{}),
		"Navigation: an obstacle with id 0 is refused");
	const std::size_t DirtyAfterAdd = Nav->GetDirtyTileCount();
	Expect(DirtyAfterAdd == 2u,
		"Navigation: HARD: the obstacle marked exactly the TWO tiles it overlaps dirty "
		"(the rebuilt set is local, not the whole grid)");
	Expect(Nav->RebuildDirtyTiles() == DirtyAfterAdd && Nav->GetDirtyTileCount() == 0u,
		"Navigation: RebuildDirtyTiles rebuilt exactly the dirty tiles and cleared the flags");
	Expect(!Nav->IsPointWalkable(Maho::FVec3{ 5.0f, 0.0f, 21.0f }),
		"Navigation: the wall really blocked the cells it covers");
	Expect(Nav->IsPointWalkable(Maho::FVec3{ 5.0f, 0.0f, 5.0f }),
		"Navigation: cells outside the wall stay walkable");

	Maho::FNavPathResult DetourPath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   DetourPath)
			&& DetourPath.bFound && DetourPath.Waypoints.size() > 2u,
		"Navigation: with the wall in place the path is still found but needs a real detour");
	Expect(DetourPath.TotalLength > DirectDistance + 2.0f,
		"Navigation: HARD: the detour is strictly longer than the straight path");

	Expect(Nav->RemoveDynamicObstacle(7u) && !Nav->RemoveDynamicObstacle(7u),
		"Navigation: the obstacle removed and a second removal answers false");
	Expect(Nav->RebuildDirtyTiles() == 2u, "Navigation: removing it marked the same two tiles dirty");
	Expect(Nav->IsPointWalkable(Maho::FVec3{ 5.0f, 0.0f, 21.0f }),
		"Navigation: the cells became walkable again after the rebuild");
	Maho::FNavPathResult RestoredPath;
	Expect(Nav->FindPath(Maho::FVec3{ 2.0f, 0.0f, 2.0f }, Maho::FVec3{ 60.0f, 0.0f, 60.0f },
			   RestoredPath)
			&& RestoredPath.Waypoints.size() == FirstPath.Waypoints.size()
			&& RestoredPath.TotalLength == FirstPath.TotalLength,
		"Navigation: HARD: after removing the obstacle the path is bit-for-bit the original one");

	// ── reciprocal 2D avoidance ──────────────────────────────────────────────────────────────
	std::vector<Maho::FRvoAgentDesc> Solo;
	Maho::FRvoAgentDesc Walker;
	Walker.Position          = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Walker.PreferredVelocity = Maho::FVec3{ 2.0f, 0.0f, 0.0f };
	Walker.MaxSpeed          = 5.0f;
	Walker.NeighborDist      = 5.0f;
	Solo.push_back(Walker);
	std::vector<Maho::FVec3> SoloSolved;
	Nav->ComputeAvoidanceVelocities(Solo, SoloSolved);
	Expect(SoloSolved.size() == 1u
			&& Detail::GpNearVec(SoloSolved[0], Maho::FVec3{ 2.0f, 0.0f, 0.0f }, 1.0e-4f),
		"Navigation: a lone agent keeps its preferred velocity untouched");

	std::vector<Maho::FRvoAgentDesc> HeadOn;
	Maho::FRvoAgentDesc Left;
	Left.Position          = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Left.PreferredVelocity = Maho::FVec3{ 2.0f, 0.0f, 0.0f };
	Left.Radius            = 0.5f;
	Left.MaxSpeed          = 5.0f;
	Left.NeighborDist      = 5.0f;
	Maho::FRvoAgentDesc Right;
	Right.Position          = Maho::FVec3{ 2.0f, 0.0f, 0.0f };
	Right.PreferredVelocity = Maho::FVec3{ -2.0f, 0.0f, 0.0f };
	Right.Radius            = 0.5f;
	Right.MaxSpeed          = 5.0f;
	Right.NeighborDist      = 5.0f;
	HeadOn.push_back(Left);
	HeadOn.push_back(Right);
	std::vector<Maho::FVec3> Solved;
	Nav->ComputeAvoidanceVelocities(HeadOn, Solved);
	Expect(Solved.size() == 2u, "Navigation: the avoidance solver returned one velocity per agent");
	bool bWithinSpeed = true;
	for (const Maho::FVec3& Velocity : Solved)
	{
		bWithinSpeed = bWithinSpeed && Velocity.Length() <= 5.0f + 1.0e-4f;
	}
	Expect(bWithinSpeed, "Navigation: every solved velocity is clamped to MaxSpeed");
	const Maho::FVec3 Relative = Solved[0] - Solved[1];
	const float       Closing  = Relative.Dot(Maho::FVec3{ 1.0f, 0.0f, 0.0f });
	const float       Lateral  = std::fabs(Solved[0].Z - Solved[1].Z);
	Expect(Closing < 1.9f || Lateral > 0.05f,
		"Navigation: HARD: two head-on agents no longer close at the full relative speed "
		"(they separate laterally instead of overlapping)");

	std::vector<Maho::FVec3> SolvedAgain;
	Nav->ComputeAvoidanceVelocities(HeadOn, SolvedAgain);
	Expect(SolvedAgain.size() == Solved.size()
			&& Detail::GpSameBytes(Solved.data(), SolvedAgain.data(),
				Solved.size() * sizeof(Maho::FVec3)),
		"Navigation: HARD: the avoidance solve is BYTE-IDENTICAL when repeated");

	// Two agents at the same spot must be pushed apart, not left overlapping.
	std::vector<Maho::FRvoAgentDesc> Overlap;
	Maho::FRvoAgentDesc TwinA = Left;
	Maho::FRvoAgentDesc TwinB = Right;
	TwinA.Position            = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	TwinB.Position            = Maho::FVec3{ 0.1f, 0.0f, 0.0f };
	TwinA.PreferredVelocity   = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	TwinB.PreferredVelocity   = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Overlap.push_back(TwinA);
	Overlap.push_back(TwinB);
	std::vector<Maho::FVec3> OverlapSolved;
	Nav->ComputeAvoidanceVelocities(Overlap, OverlapSolved);
	Expect(OverlapSolved.size() == 2u && Detail::GpFinite(OverlapSolved[0])
			&& Detail::GpFinite(OverlapSolved[1])
			&& OverlapSolved[0].Length() <= Overlap[0].MaxSpeed + 1.0e-4f
			&& OverlapSolved[1].Length() <= Overlap[1].MaxSpeed + 1.0e-4f,
		"Navigation: two exactly overlapping agents still yield finite, speed-clamped velocities");
	std::vector<Maho::FVec3> OverlapAgain;
	Nav->ComputeAvoidanceVelocities(Overlap, OverlapAgain);
	Expect(OverlapAgain.size() == OverlapSolved.size()
			&& Detail::GpSameBytes(OverlapSolved.data(), OverlapAgain.data(),
				OverlapSolved.size() * sizeof(Maho::FVec3)),
		"Navigation: HARD: the degenerate overlap case is still deterministic");

	Expect(Nav->GetTileCount() == 5u, "Navigation: the tile table survived every obstacle rebuild");
	Nav->Clear();
	Expect(Nav->GetTileCount() == 0u && Nav->GetDirtyTileCount() == 0u,
		"Navigation: Clear() drops every tile and dirty flag");

	Expect(Detail::GpUninstallOne(Modules, "Navigation") && Maho::GetNavigationService() == nullptr,
		"Navigation: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 9) AI -- flat StateTree IR (conditions / events / completion transitions), the BehaviorTree runner
//    (Selector + Blackboard + Cooldown), perception (frustum / occlusion / hearing / memory expiry)
//    and deterministic EQS scoring.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestAIPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "AI"),
		"AI: InstallBatch loaded AI.dll on its own");
	Maho::IAIService* Ai = Maho::GetAIService();
	Expect(Ai != nullptr && Maho::GetNavigationService() == nullptr
			&& Maho::GetGameplayRuntimeService() == nullptr,
		"AI: the service resolved with NO navigation / NO runtime dependency");
	if (Ai == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── flat StateTree IR ─────────────────────────────────────────────────────────────────────
	Maho::FStateTreeAssetDesc Tree;
	Tree.AssetId        = 1u;
	Tree.Name           = "Guard";
	Tree.RootStateIndex = 0u;

	Maho::FStateTreeStateDesc Idle;
	Idle.StateId             = 10u;
	Idle.Name                = "Idle";
	Idle.TaskDurationSeconds = 0.1f;
	Maho::FStateTreeTransitionDesc IdleDone;
	IdleDone.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnStateCompleted;
	IdleDone.TargetStateIndex = 1u;
	Idle.Transitions.push_back(IdleDone);

	Maho::FStateTreeStateDesc Chase;
	Chase.StateId = 20u;
	Chase.Name    = "Chase";
	Maho::FStateTreeTransitionDesc Alerted;
	Alerted.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnEvent;
	Alerted.EventTag         = "Alert";
	Alerted.TargetStateIndex = 2u;
	Alerted.Priority         = 5u;
	Maho::FStateTreeTransitionDesc ThreatHigh;
	ThreatHigh.TriggerType        = Maho::EStateTreeTransitionTriggerType::OnTick;
	ThreatHigh.TargetStateIndex   = 2u;
	ThreatHigh.Priority           = 1u;
	Maho::FStateTreeConditionDesc ThreatCondition;
	ThreatCondition.BlackboardKey         = "Threat";
	ThreatCondition.ComparisonType        = Maho::EStateTreeComparisonOpType::Gt;
	ThreatCondition.Operand.ValueType     = Maho::EAIBlackboardValueType::Float;
	ThreatCondition.Operand.FloatValue    = 5.0f;
	ThreatHigh.Conditions.push_back(ThreatCondition);
	Chase.Transitions = { Alerted, ThreatHigh };

	Maho::FStateTreeStateDesc Attack;
	Attack.StateId             = 30u;
	Attack.Name                = "Attack";
	Attack.TaskDurationSeconds = 0.1f;
	Maho::FStateTreeTransitionDesc AttackDone;
	AttackDone.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnStateCompleted;
	AttackDone.TargetStateIndex = Maho::KAIInvalidStateIndex;
	Attack.Transitions.push_back(AttackDone);

	Tree.States = { Idle, Chase, Attack };
	Expect(Ai->RegisterAsset(Tree), "AI: the three-state asset registered");
	Expect(!Ai->RegisterAsset(Maho::FStateTreeAssetDesc{}),
		"AI: an asset with id 0 / no states is refused");
	Maho::FStateTreeAssetDesc BadTarget = Tree;
	BadTarget.States[0].Transitions[0].TargetStateIndex = 99u;
	Expect(!Ai->RegisterAsset(BadTarget),
		"AI: a transition targeting a state that does not exist is refused");
	Maho::FStateTreeAssetDesc BadRoot = Tree;
	BadRoot.RootStateIndex            = 42u;
	Expect(!Ai->RegisterAsset(BadRoot), "AI: an out-of-range root state is refused");

	const Maho::FStateTreeInstanceHandle Guard = Ai->CreateInstance(1u, 100ull);
	Expect(Guard.IsValid() && Ai->GetActiveStateId(Guard) == 10u,
		"AI: the instance starts in the authored root state (StateId 10)");
	Expect(!Ai->CreateInstance(777u, 100ull).IsValid(),
		"AI: an unknown asset id creates no instance");
	Expect(Ai->TickInstance(Guard, 0.05f) == Maho::EStateTreeStatusType::Running
			&& Ai->GetActiveStateId(Guard) == 10u,
		"AI: the wait state reports Running before its task duration elapses");
	Expect(Ai->TickInstance(Guard, 0.05f) == Maho::EStateTreeStatusType::Running
			&& Ai->GetActiveStateId(Guard) == 20u,
		"AI: HARD: completing the state took the OnStateCompleted transition to StateId 20");
	Expect(Ai->TickInstance(Guard, 0.01f) == Maho::EStateTreeStatusType::Running
			&& Ai->GetActiveStateId(Guard) == 20u,
		"AI: the Chase OnTick transition stays blocked while its condition is false");

	Maho::FAIBlackboard* GuardBoard = Ai->GetBlackboard(Guard);
	Expect(GuardBoard != nullptr, "AI: the instance blackboard is reachable");
	if (GuardBoard != nullptr)
	{
		GuardBoard->SetFloat("Threat", 9.0f);
	}
	Expect(Ai->TickInstance(Guard, 0.01f) == Maho::EStateTreeStatusType::Running
			&& Ai->GetActiveStateId(Guard) == 30u,
		"AI: HARD: setting `Threat` above the condition operand let the OnTick transition fire");
	Expect(Ai->TickInstance(Guard, 0.05f) == Maho::EStateTreeStatusType::Running,
		"AI: the attack state is still running before its duration");
	Expect(Ai->TickInstance(Guard, 0.05f) == Maho::EStateTreeStatusType::Succeeded
			&& Ai->GetActiveStateId(Guard) == 30u,
		"AI: a terminal transition reports Succeeded and keeps the last state");

	// Event transitions consume the queued event.
	const Maho::FStateTreeInstanceHandle Guard2 = Ai->CreateInstance(1u, 101ull);
	(void)Ai->TickInstance(Guard2, 0.05f);
	(void)Ai->TickInstance(Guard2, 0.05f);
	Expect(Ai->GetActiveStateId(Guard2) == 20u, "AI: the second instance reached the Chase state");
	Expect(!Ai->SendEvent(Guard2, ""), "AI: an empty event tag is refused");
	Expect(Ai->SendEvent(Guard2, "Alert"), "AI: the `Alert` event was queued");
	Expect(Ai->TickInstance(Guard2, 0.01f) == Maho::EStateTreeStatusType::Running
			&& Ai->GetActiveStateId(Guard2) == 30u,
		"AI: HARD: the queued OnEvent transition fired on the next tick");
	Expect(!Ai->SendEvent(Maho::FStateTreeInstanceHandle{}, "Alert"),
		"AI: an invalid instance handle refuses the event");
	Expect(!Ai->GetBlackboard(Maho::FStateTreeInstanceHandle{})
			&& Ai->GetActiveStateId(Maho::FStateTreeInstanceHandle{}) == 0u
			&& Ai->TickInstance(Maho::FStateTreeInstanceHandle{}, 0.1f)
				== Maho::EStateTreeStatusType::Failed,
		"AI: every query on an invalid handle answers safely");

	// ── blackboard: typed, ordered and never silently coerced ────────────────────────────────
	// Re-resolve the pointer: creating further instances may have moved the instance table.
	GuardBoard = Ai->GetBlackboard(Guard);
	Expect(GuardBoard != nullptr, "AI: the first instance blackboard is still reachable");
	if (GuardBoard != nullptr)
	{
		GuardBoard->SetInt64("Ammo", 30);
		GuardBoard->SetBool("bReady", true);
		GuardBoard->SetString("Mood", "calm");
		GuardBoard->SetVec3("LastSeen", Maho::FVec3{ 1.0f, 2.0f, 3.0f });
		GuardBoard->SetEntityKey("Target", 777ull);
		Expect(Detail::GpNear(GuardBoard->GetFloat("Threat"), 9.0f, 1.0e-6f)
				&& GuardBoard->GetInt64("Ammo") == 30 && GuardBoard->GetBool("bReady")
				&& GuardBoard->GetString("Mood") == "calm"
				&& GuardBoard->GetVec3("LastSeen").Z == 3.0f
				&& GuardBoard->GetEntityKey("Target") == 777ull,
			"AI: all six blackboard value types round trip");
		Expect(Detail::GpNear(GuardBoard->GetFloat("Ammo", -1.0f), -1.0f, 1.0e-6f)
				&& GuardBoard->GetBool("Missing", false) == false,
			"AI: HARD: a type mismatch answers the DEFAULT instead of coercing (no silent cast)");
		const std::vector<std::string> Keys = GuardBoard->GetKeys();
		Expect(std::is_sorted(Keys.begin(), Keys.end()) && Keys.size() == 6u,
			"AI: GetKeys is lexicographically ascending (a reproducible observation log)");
		Expect(GuardBoard->Remove("Ammo") && !GuardBoard->Remove("Ammo")
				&& GuardBoard->GetNum() == 5u,
			"AI: Remove reports whether the key existed");
	}

	// ── BehaviorTree runner ─────────────────────────────────────────────────────────────────
	std::vector<std::string> TaskLog;
	int                      SucceedCalls = 0;
	Expect(Ai->BindTask("Succeed", Maho::FStateTreeTaskFn(
			   [&TaskLog, &SucceedCalls](Maho::FAIBlackboard&, float)
			   {
				   ++SucceedCalls;
				   TaskLog.push_back("Succeed");
				   return Maho::EStateTreeStatusType::Succeeded;
			   })),
		"AI: the `Succeed` task bound");
	Expect(Ai->BindTask("Fail", Maho::FStateTreeTaskFn(
			   [&TaskLog](Maho::FAIBlackboard&, float)
			   {
				   TaskLog.push_back("Fail");
				   return Maho::EStateTreeStatusType::Failed;
			   })),
		"AI: the `Fail` task bound");
	Expect(!Ai->BindTask("", Maho::FStateTreeTaskFn(
			   [](Maho::FAIBlackboard&, float) { return Maho::EStateTreeStatusType::Running; }))
			&& !Ai->BindTask("Empty", Maho::FStateTreeTaskFn{}),
		"AI: an empty task name and an empty callable are both refused");

	Maho::FBTTreeDesc SelectorTree;
	SelectorTree.TreeId        = 1u;
	SelectorTree.Name          = "Select";
	SelectorTree.RootNodeIndex = 0u;
	Maho::FBTNodeDesc SelectorNode;
	SelectorNode.NodeType = Maho::EBTNodeType::Selector;
	SelectorNode.Children = { 1u, 2u };
	Maho::FBTNodeDesc FailNode;
	FailNode.NodeType = Maho::EBTNodeType::Task;
	FailNode.Name     = "Fail";
	Maho::FBTNodeDesc SucceedNode;
	SucceedNode.NodeType = Maho::EBTNodeType::Task;
	SucceedNode.Name     = "Succeed";
	SelectorTree.Nodes   = { SelectorNode, FailNode, SucceedNode };
	Expect(Ai->RegisterTree(SelectorTree), "AI: the Selector tree registered");
	Expect(!Ai->RegisterTree(Maho::FBTTreeDesc{}), "AI: a tree with id 0 / no nodes is refused");
	Maho::FBTTreeDesc BadChild     = SelectorTree;
	BadChild.Nodes[0].Children     = { 1u, 9u };
	Expect(!Ai->RegisterTree(BadChild), "AI: a child index that addresses nothing is refused");

	const Maho::FBTInstanceHandle SelectorInstance = Ai->CreateBTInstance(1u, 200ull);
	Expect(SelectorInstance.IsValid(), "AI: the tree instance created");
	TaskLog.clear();
	Expect(Ai->TickBTInstance(SelectorInstance, 0.05f) == Maho::EStateTreeStatusType::Succeeded,
		"AI: HARD: a Selector skips its Failed first child and takes the Succeeded second one");
	Expect(TaskLog.size() == 2u && TaskLog[0] == "Fail" && TaskLog[1] == "Succeed",
		"AI: the Selector evaluated its children left to right and stopped at the first success");

	// Cooldown decorator.
	Maho::FBTTreeDesc CooldownTree;
	CooldownTree.TreeId        = 2u;
	CooldownTree.RootNodeIndex = 0u;
	Maho::FBTNodeDesc CooldownNode;
	CooldownNode.NodeType        = Maho::EBTNodeType::Cooldown;
	CooldownNode.Children        = { 1u };
	CooldownNode.CooldownSeconds = 0.5f;
	CooldownTree.Nodes           = { CooldownNode, SucceedNode };
	Expect(Ai->RegisterTree(CooldownTree), "AI: the Cooldown tree registered");
	const Maho::FBTInstanceHandle CooldownInstance = Ai->CreateBTInstance(2u, 200ull);
	SucceedCalls                                   = 0;
	Expect(Ai->TickBTInstance(CooldownInstance, 0.05f) == Maho::EStateTreeStatusType::Succeeded
			&& SucceedCalls == 1,
		"AI: the first Cooldown tick runs the child and arms the cooldown");
	Expect(Ai->TickBTInstance(CooldownInstance, 0.1f) == Maho::EStateTreeStatusType::Failed
			&& SucceedCalls == 1,
		"AI: HARD: while cooling down the decorator returns Failed WITHOUT ticking the child");
	Expect(Ai->TickBTInstance(CooldownInstance, 0.5f) == Maho::EStateTreeStatusType::Succeeded
			&& SucceedCalls == 2,
		"AI: once the cooldown elapses the child ticks again");

	// Sequence / Parallel / Inverter / BlackboardCheck.
	Maho::FBTTreeDesc SequenceTree;
	SequenceTree.TreeId        = 3u;
	SequenceTree.RootNodeIndex = 0u;
	Maho::FBTNodeDesc SequenceNode;
	SequenceNode.NodeType = Maho::EBTNodeType::Sequence;
	SequenceNode.Children = { 1u, 2u };
	SequenceTree.Nodes    = { SequenceNode, SucceedNode, FailNode };
	Expect(Ai->RegisterTree(SequenceTree)
			&& Ai->TickBTInstance(Ai->CreateBTInstance(3u, 200ull), 0.05f)
				== Maho::EStateTreeStatusType::Failed,
		"AI: a Sequence fails when one of its children fails");

	Maho::FBTTreeDesc ParallelTree;
	ParallelTree.TreeId        = 4u;
	ParallelTree.RootNodeIndex = 0u;
	Maho::FBTNodeDesc ParallelNode;
	ParallelNode.NodeType         = Maho::EBTNodeType::Parallel;
	ParallelNode.Children         = { 1u, 2u };
	ParallelNode.SuccessThreshold = 1;
	ParallelTree.Nodes            = { ParallelNode, FailNode, SucceedNode };
	Expect(Ai->RegisterTree(ParallelTree)
			&& Ai->TickBTInstance(Ai->CreateBTInstance(4u, 200ull), 0.05f)
				== Maho::EStateTreeStatusType::Succeeded,
		"AI: a Parallel node with SuccessThreshold 1 succeeds when one child does");

	Maho::FBTTreeDesc InverterTree;
	InverterTree.TreeId        = 5u;
	InverterTree.RootNodeIndex = 0u;
	Maho::FBTNodeDesc InverterNode;
	InverterNode.NodeType = Maho::EBTNodeType::Inverter;
	InverterNode.Children = { 1u };
	InverterTree.Nodes    = { InverterNode, SucceedNode };
	Expect(Ai->RegisterTree(InverterTree)
			&& Ai->TickBTInstance(Ai->CreateBTInstance(5u, 200ull), 0.05f)
				== Maho::EStateTreeStatusType::Failed,
		"AI: an Inverter flips its child's Succeeded into Failed");

	Maho::FBTTreeDesc CheckTree;
	CheckTree.TreeId        = 6u;
	CheckTree.RootNodeIndex = 0u;
	Maho::FBTNodeDesc CheckNode;
	CheckNode.NodeType                    = Maho::EBTNodeType::BlackboardCheck;
	CheckNode.Condition.BlackboardKey     = "bReady";
	CheckNode.Condition.ComparisonType    = Maho::EStateTreeComparisonOpType::Eq;
	CheckNode.Condition.Operand.ValueType = Maho::EAIBlackboardValueType::Bool;
	CheckNode.Condition.Operand.BoolValue = true;
	CheckTree.Nodes                       = { CheckNode };
	Expect(Ai->RegisterTree(CheckTree), "AI: the BlackboardCheck tree registered");
	const Maho::FBTInstanceHandle CheckInstance = Ai->CreateBTInstance(6u, 200ull);
	Expect(Ai->TickBTInstance(CheckInstance, 0.05f) == Maho::EStateTreeStatusType::Failed,
		"AI: a missing blackboard key makes the check fail (an unauthored guard never fires)");
	Maho::FAIBlackboard* CheckBoard = Ai->GetBTBlackboard(CheckInstance);
	Expect(CheckBoard != nullptr, "AI: the behavior-tree blackboard is reachable");
	if (CheckBoard != nullptr)
	{
		CheckBoard->SetBool("bReady", true);
	}
	Expect(Ai->TickBTInstance(CheckInstance, 0.05f) == Maho::EStateTreeStatusType::Succeeded,
		"AI: once the key is present and true the check succeeds");

	// ── perception ──────────────────────────────────────────────────────────────────────────
	Maho::FAIPerceptionConfig Perception;
	Perception.SightRadius           = 10.0f;
	Perception.HalfFovRadians        = 0.5235988f; // 30 degrees
	Perception.HearingRadius         = 5.0f;
	Perception.MemoryDurationSeconds = 0.5f;
	Expect(Ai->SetPerceptionConfig(Perception), "AI: the perception configuration applied");
	Maho::FAIPerceptionConfig BadPerception = Perception;
	BadPerception.SightRadius               = -1.0f;
	Expect(!Ai->SetPerceptionConfig(BadPerception), "AI: a negative sight radius is refused");

	const Maho::FVec3 ObserverPosition{ 0.0f, 0.0f, 0.0f };
	const Maho::FVec3 ObserverForward{ 0.0f, 0.0f, 1.0f };
	Maho::FAIStimulus InFront;
	InFront.TargetEntityKey = 500ull;
	InFront.Position        = Maho::FVec3{ 0.0f, 0.0f, 5.0f };
	InFront.Strength        = 0.8f;
	InFront.StimulusType    = Maho::EAIStimulusType::Sight;
	const std::array<Maho::FAIStimulus, 1> SightCandidates{ InFront };
	Expect(Ai->UpdateSight(1ull, ObserverPosition, ObserverForward, SightCandidates, 0.1f) == 1u,
		"AI: a target inside the frustum and the sight radius was perceived");
	std::vector<Maho::FAIPerceivedTarget> Perceived = Ai->GetPerceivedTargets(1ull);
	Expect(Perceived.size() == 1u && Perceived[0].TargetEntityKey == 500ull
			&& Detail::GpNear(Perceived[0].Confidence, 0.8f, 1.0e-5f)
			&& Detail::GpNear(Perceived[0].LastSeenAgeSeconds, 0.0f, 1.0e-6f),
		"AI: the memory entry carries the target key, its confidence and a reset age");

	Maho::FAIStimulus Behind = InFront;
	Behind.TargetEntityKey   = 501ull;
	Behind.Position          = Maho::FVec3{ 0.0f, 0.0f, -5.0f };
	const std::array<Maho::FAIStimulus, 1> BehindCandidates{ Behind };
	Expect(Ai->UpdateSight(1ull, ObserverPosition, ObserverForward, BehindCandidates, 0.0f) == 1u,
		"AI: HARD: a target BEHIND the observer is outside the 60-degree cone and was not added");

	Maho::FAIStimulus Distant = InFront;
	Distant.TargetEntityKey   = 502ull;
	Distant.Position          = Maho::FVec3{ 0.0f, 0.0f, 50.0f };
	const std::array<Maho::FAIStimulus, 1> DistantCandidates{ Distant };
	Expect(Ai->UpdateSight(1ull, ObserverPosition, ObserverForward, DistantCandidates, 0.0f) == 1u,
		"AI: a target beyond the sight radius is not perceived");

	Ai->BindLineOfSight(Maho::FAILineOfSightFn(
		[](const Maho::FVec3&, const Maho::FVec3&) { return false; }));
	Maho::FAIStimulus Blocked = InFront;
	Blocked.TargetEntityKey   = 503ull;
	const std::array<Maho::FAIStimulus, 1> BlockedCandidates{ Blocked };
	Expect(Ai->UpdateSight(1ull, ObserverPosition, ObserverForward, BlockedCandidates, 0.0f) == 1u,
		"AI: HARD: an occluded target inside the cone and the radius is rejected by the LOS probe");
	Ai->BindLineOfSight(Maho::FAILineOfSightFn{}); // clear the probe again

	Maho::FAIStimulus Noise;
	Noise.TargetEntityKey = 504ull;
	Noise.Position        = Maho::FVec3{ 0.0f, 0.0f, 3.0f };
	Noise.Strength        = 0.5f;
	Noise.StimulusType    = Maho::EAIStimulusType::Hearing;
	Expect(Ai->ReportNoise(1ull, ObserverPosition, Noise) == 1u,
		"AI: hearing a noise inside the hearing radius refreshes the target");
	Maho::FAIStimulus FarNoise = Noise;
	FarNoise.TargetEntityKey   = 505ull;
	FarNoise.Position          = Maho::FVec3{ 0.0f, 0.0f, 100.0f };
	Expect(Ai->ReportNoise(1ull, ObserverPosition, FarNoise) == 0u,
		"AI: a noise beyond the hearing radius is ignored");
	Perceived = Ai->GetPerceivedTargets(1ull);
	Expect(Perceived.size() == 2u && std::is_sorted(Perceived.begin(), Perceived.end(),
			[](const Maho::FAIPerceivedTarget& Left, const Maho::FAIPerceivedTarget& Right)
			{ return Left.TargetEntityKey < Right.TargetEntityKey; }),
		"AI: the memory table is ASCENDING by entity key (deterministic observation order)");

	Ai->TickMemory(0.6f);
	Expect(Ai->GetPerceivedTargets(1ull).empty(),
		"AI: HARD: every memory entry older than MemoryDurationSeconds was pruned");

	// ── EQS ────────────────────────────────────────────────────────────────────────────────
	Maho::FEqsGridQueryDesc Query;
	Query.Origin            = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Query.GridHalfExtent    = 4.0f;
	Query.Spacing           = 2.0f;
	Query.PreferredDistance = 4.0f;
	Query.TargetPosition    = Maho::FVec3{ 10.0f, 0.0f, 0.0f };
	const std::vector<Maho::FEqsScoredPoint> Scored = Ai->RunGridQuery(Query);
	Expect(Scored.size() == 25u, "AI: a 4 m half-extent at 2 m spacing produced a 5 x 5 grid");
	bool bSorted = true;
	for (std::size_t Index = 1; Index < Scored.size(); ++Index)
	{
		if (Scored[Index - 1u].Score < Scored[Index].Score)
		{
			bSorted = false;
		}
	}
	Expect(bSorted && Scored.front().Score >= Scored.back().Score,
		"AI: HARD: the scored grid is returned best-first (descending score)");
	const float BestDistance  = (Scored.front().Position - Query.TargetPosition).Length();
	const float WorstDistance = (Scored.back().Position - Query.TargetPosition).Length();
	Expect(std::fabs(BestDistance - Query.PreferredDistance)
			< std::fabs(WorstDistance - Query.PreferredDistance),
		"AI: HARD: the top candidate is the one closest to PreferredDistance, not the closest one");
	const std::vector<Maho::FEqsScoredPoint> ScoredAgain = Ai->RunGridQuery(Query);
	Expect(ScoredAgain.size() == Scored.size()
			&& Detail::GpSameBytes(Scored.data(), ScoredAgain.data(),
				Scored.size() * sizeof(Maho::FEqsScoredPoint)),
		"AI: HARD: two EQS runs are BYTE-IDENTICAL (score and tie-break are total)");

	Maho::FEqsGridQueryDesc ZeroSpacing = Query;
	ZeroSpacing.Spacing                 = 0.0f;
	Expect(Ai->RunGridQuery(ZeroSpacing).empty(),
		"AI: a non-positive spacing answers an empty candidate set");
	Maho::FEqsGridQueryDesc PointGrid = Query;
	PointGrid.GridHalfExtent          = 0.0f;
	Expect(Ai->RunGridQuery(PointGrid).size() == 1u,
		"AI: a zero half-extent degenerates to the origin cell only");

	Ai->Clear();
	Expect(!Ai->GetBlackboard(Guard) && !Ai->CreateBTInstance(1u, 1ull).IsValid(),
		"AI: Clear() dropped every asset, tree, instance and binding");

	Expect(Detail::GpUninstallOne(Modules, "AI") && Maho::GetAIService() == nullptr,
		"AI: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 10) Animation -- quaternion codecs (SmallestThree + Fixed32NoW + NaN guard), the quintic
//     inertialization (anti-overshoot), TwoBoneIK, FABRIK convergence, PoseSearch retrieval,
//     sequence sampling across frames (Notify + RootMotion), CPU LBS with motion vectors and the
//     flat AnimGraph IR evaluator.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
namespace Detail
{

/// @brief A three-bone chain: root -> spine -> hand, all parent-before-child.
struct FSkeletonFixture
{
	std::vector<Maho::FVec3>          Positions;
	std::vector<Maho::FQuat>          Rotations;
	std::vector<Maho::FVec3>          Scales;
	std::vector<std::uint32_t>        Parents;

	FSkeletonFixture()
	{
		Positions = { Maho::FVec3{ 0.0f, 0.0f, 0.0f }, Maho::FVec3{ 0.0f, 1.0f, 0.0f },
			Maho::FVec3{ 0.0f, 1.0f, 0.0f } };
		Rotations = { Maho::FQuat{}, Maho::FQuat{}, Maho::FQuat{} };
		Scales    = { Maho::FVec3{ 1.0f, 1.0f, 1.0f }, Maho::FVec3{ 1.0f, 1.0f, 1.0f },
			Maho::FVec3{ 1.0f, 1.0f, 1.0f } };
		Parents   = { Maho::KInvalidBoneIndex, 0u, 1u };
	}

	[[nodiscard]] Maho::FSkeletonDesc MakeDesc() const
	{
		Maho::FSkeletonDesc Desc;
		Desc.RefPosePositions = Positions;
		Desc.RefPoseRotations = Rotations;
		Desc.RefPoseScales    = Scales;
		Desc.ParentIndices    = Parents;
		return Desc;
	}
};

} // namespace Detail

inline void TestAnimationPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "Animation"),
		"Animation: InstallBatch loaded Animation.dll on its own");
	Maho::IAnimationService* Anim = Maho::GetAnimationService();
	Expect(Anim != nullptr && Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr,
		"Animation: the service resolved with NO GPU and NO renderer (the CPU path IS the path)");
	if (Anim == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Anim->IsStarted(), "Animation: the service reports itself started after install");

	// ── quaternion codecs ────────────────────────────────────────────────────────────────────
	std::array<Maho::FQuat, 6> Corpus{};
	Corpus[0] = Maho::FQuat{ 0.0f, 0.0f, 0.0f, 1.0f };
	Corpus[1] = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 1.0f, 0.0f, 0.0f }, Maho::KPi * 0.5f);
	Corpus[2] = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.5f);
	Corpus[3] = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 0.0f, 1.0f }, Maho::KPi);
	Corpus[4] = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.6f, 0.8f, 0.0f }, 2.0f);
	Corpus[5] = Maho::FQuat::FromAxisAngle(Maho::FVec3{ -0.36f, 0.48f, 0.8f }, 0.05f);

	bool bSmallestThreeRoundTrip = true;
	bool bFixedNoWRoundTrip      = true;
	bool bCodecDeterministic     = true;
	for (const Maho::FQuat& Source : Corpus)
	{
		const std::uint32_t Smallest = Maho::PackSmallestThreeQuat(Source);
		const Maho::FQuat   FromSmall = Maho::UnpackSmallestThreeQuat(Smallest);
		bSmallestThreeRoundTrip = bSmallestThreeRoundTrip
			&& Detail::GpQuatAngle(Source, FromSmall) < 0.01f
			&& Detail::GpNear(Detail::GpQuatLength(FromSmall), 1.0f, 1.0e-4f);
		const std::uint32_t Fixed = Maho::PackFixed32NoW(Source);
		const Maho::FQuat   FromFixed = Maho::UnpackFixed32NoW(Fixed);
		bFixedNoWRoundTrip = bFixedNoWRoundTrip && Detail::GpQuatAngle(Source, FromFixed) < 0.01f
			&& Detail::GpNear(Detail::GpQuatLength(FromFixed), 1.0f, 1.0e-4f);
		bCodecDeterministic = bCodecDeterministic
			&& Maho::PackSmallestThreeQuat(Source) == Smallest
			&& Maho::PackFixed32NoW(Source) == Fixed;
	}
	Expect(bSmallestThreeRoundTrip,
		"Animation: HARD: every quaternion round trips through the 2+10+10+10 SmallestThree codec "
		"within 0.01 rad");
	Expect(bFixedNoWRoundTrip,
		"Animation: HARD: every quaternion round trips through the 11/11/10 Fixed32NoW codec");
	Expect(bCodecDeterministic, "Animation: both codecs are pure functions of the input rotation");

	// The reconstruction guard: ANY 32-bit word decodes to a finite unit quaternion (never NaN).
	bool bDecoderSafe = true;
	for (std::uint32_t Pattern = 0u; Pattern < 512u; ++Pattern)
	{
		const std::uint32_t Word = Detail::GpMix32(Pattern * 7919u + 13u);
		const Maho::FQuat   Small = Maho::UnpackSmallestThreeQuat(Word);
		const Maho::FQuat   Fixed = Maho::UnpackFixed32NoW(Word);
		bDecoderSafe = bDecoderSafe && std::isfinite(Small.X) && std::isfinite(Small.Y)
			&& std::isfinite(Small.Z) && std::isfinite(Small.W)
			&& Detail::GpNear(Detail::GpQuatLength(Small), 1.0f, 1.0e-3f)
			&& std::isfinite(Fixed.X) && std::isfinite(Fixed.Y) && std::isfinite(Fixed.Z)
			&& std::isfinite(Fixed.W)
			&& Detail::GpNear(Detail::GpQuatLength(Fixed), 1.0f, 1.0e-3f);
	}
	Expect(bDecoderSafe,
		"Animation: HARD: 512 arbitrary 32-bit words all decode to a FINITE unit quaternion "
		"(the sqrt(max(0, ...)) guard is what keeps a NaN out of a motion-vector buffer)");
	Expect(Detail::GpNear(Maho::UnpackFixed32NoW(0u).W, 0.0f, 1.0e-6f)
			&& Detail::GpNear(Detail::GpQuatLength(Maho::UnpackFixed32NoW(0u)), 1.0f, 1.0e-4f),
		"Animation: the all-zero Fixed32NoW word decodes to a valid unit rotation (never NaN)");

	// ── inertialization quintic ─────────────────────────────────────────────────────────────
	const Maho::FInertializationQuintic Quintic =
		Maho::BuildInertializationQuintic(1.0f, 0.0f, 0.5f);
	Expect(Quintic.bActive && Detail::GpNear(Quintic.DurationSeconds, 0.5f, 1.0e-6f)
			&& !Quintic.bDurationClamped && Quintic.bAccelerationClamped
			&& Detail::GpNear(Quintic.A0, 0.0f, 1.0e-9f),
		"Animation: HARD: a zero-velocity settle keeps its duration and pins the initial "
		"acceleration to zero (a critically damped settle, no ring)");
	Expect(Detail::GpNear(Maho::EvaluateInertializationQuintic(Quintic, 0.0f), 1.0f, 1.0e-6f)
			&& Detail::GpNear(Maho::EvaluateInertializationQuintic(Quintic, 0.5f), 0.0f, 1.0e-6f),
		"Animation: the quintic starts exactly at the offset and lands exactly on zero");
	bool bMonotone = true;
	bool bNoOvershoot = true;
	float PreviousResidual = 1.0f;
	for (int Step = 0; Step <= 20; ++Step)
	{
		const float Time     = static_cast<float>(Step) * 0.025f;
		const float Residual = Maho::EvaluateInertializationQuintic(Quintic, Time);
		bMonotone    = bMonotone && Residual <= PreviousResidual + 1.0e-6f;
		bNoOvershoot = bNoOvershoot && Residual >= -1.0e-6f && Residual <= 1.0f + 1.0e-6f;
		PreviousResidual = Residual;
	}
	Expect(bMonotone && bNoOvershoot,
		"Animation: HARD: the quintic settle is MONOTONE and never overshoots past the target");

	const Maho::FInertializationQuintic Away =
		Maho::BuildInertializationQuintic(1.0f, 5.0f, 0.5f);
	Expect(Away.bAccelerationClamped && Detail::GpNear(Away.A0, 0.0f, 1.0e-9f),
		"Animation: HARD: a residual already decaying faster than the quintic can follow pins the "
		"initial acceleration to zero (the anti-ring clamp)");
	const Maho::FInertializationQuintic Fast =
		Maho::BuildInertializationQuintic(1.0f, -20.0f, 0.5f);
	Expect(Fast.bDurationClamped && Detail::GpNear(Fast.DurationSeconds, 0.25f, 1.0e-6f),
		"Animation: HARD: a fast incoming velocity shortens the blend to `-5 * x0 / v0` (0.25 s)");

	const Maho::FVec3 VecResidual = Maho::EvaluateInertializationVec3(
		Maho::FVec3{ 1.0f, -2.0f, 0.5f }, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 0.25f, 0.5f);
	Expect(VecResidual.X > 0.0f && VecResidual.Y < 0.0f && VecResidual.Z > 0.0f
			&& VecResidual.Length() < 2.3f,
		"Animation: the vector form settles every axis along its own sign without overshooting");

	const Maho::FQuat FromRot = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 0.0f, 1.0f }, 0.2f);
	const Maho::FQuat ToRot   = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 0.0f, 1.0f }, 1.4f);
	// `EvaluateInertializationQuat` returns `From * residual(t)`: full residual is the `To` pose, and it
	// settles back onto `From` once the duration elapses.
	Expect(Detail::GpQuatAngle(ToRot,
			   Maho::EvaluateInertializationQuat(FromRot, ToRot, 0.0f, 0.0f, 0.5f)) < 0.01f
			&& Detail::GpQuatAngle(FromRot,
				Maho::EvaluateInertializationQuat(FromRot, ToRot, 0.0f, 0.5f, 0.5f)) < 0.01f,
		"Animation: the rotation form lands on `To` at t = 0 and settles onto `From` at t = t1 "
		"(the rotation axis is preserved)");

	// Per-bone inertialization state: capture A -> B, then verify the residual decays onto B.
	std::vector<Maho::FBoneTransform> PoseA(2);
	std::vector<Maho::FBoneTransform> PoseB(2);
	PoseB[0].Position = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	PoseB[1].Position = Maho::FVec3{ 0.0f, 2.0f, 0.0f };
	PoseB[1].Rotation = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1.0f);
	std::vector<Maho::FVec3> TranslationOffsets(2);
	std::vector<Maho::FVec3> TranslationVelocities(2);
	std::vector<Maho::FVec3> RotationOffsets(2);
	std::vector<Maho::FVec3> RotationVelocities(2);
	Maho::FInertializationState Inertia;
	Inertia.TranslationOffsets    = TranslationOffsets;
	Inertia.TranslationVelocities = TranslationVelocities;
	Inertia.RotationOffsets       = RotationOffsets;
	Inertia.RotationVelocities    = RotationVelocities;
	Maho::CaptureInertialization(Inertia, PoseA, PoseB, 0.2f);
	Expect(Inertia.bActive && Detail::GpNear(Inertia.DurationSeconds, 0.2f, 1.0e-6f),
		"Animation: the inertialization state captured the A -> B delta");
	std::vector<Maho::FBoneTransform> Working = PoseB;
	Maho::ApplyInertialization(Inertia, Working);
	Expect(Detail::GpNearVec(Working[0].Position, PoseA[0].Position, 1.0e-4f)
			&& Detail::GpNearVec(Working[1].Position, PoseA[1].Position, 1.0e-4f),
		"Animation: at elapsed 0 the residual reproduces the FROM pose on every bone");
	Expect(Maho::TickInertialization(Inertia, 0.1f), "Animation: the transition is still running");
	Working = PoseB;
	Maho::ApplyInertialization(Inertia, Working);
	Expect(Working[0].Position.X > 0.0f && Working[0].Position.X < 1.0f,
		"Animation: halfway through, the residual is between the two poses");
	Expect(!Maho::TickInertialization(Inertia, 0.2f), "Animation: the transition finished on time");
	Working = PoseB;
	Maho::ApplyInertialization(Inertia, Working);
	Expect(Detail::GpNearVec(Working[0].Position, PoseB[0].Position, 1.0e-6f)
			&& Detail::GpNearVec(Working[1].Position, PoseB[1].Position, 1.0e-6f),
		"Animation: HARD: once finished the residual is zero, so the TO pose is exact");

	// ── TwoBoneIK ────────────────────────────────────────────────────────────────────────────
	Maho::FTwoBoneIKRequest IkRequest;
	IkRequest.RootPosition         = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	IkRequest.JointPosition        = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	IkRequest.EndPosition          = Maho::FVec3{ 0.0f, 2.0f, 0.0f };
	IkRequest.JointTargetPosition  = Maho::FVec3{ -1.0f, 1.0f, 0.0f };
	IkRequest.EffectorPosition     = Maho::FVec3{ 1.0f, 1.0f, 0.0f };
	Maho::FTwoBoneIKResult IkResult;
	Expect(Maho::SolveTwoBoneIK(IkRequest, IkResult), "Animation: the two-bone IK solved");
	Expect(Detail::GpNear((IkResult.OutJointPosition - IkRequest.RootPosition).Length(), 1.0f, 1.0e-4f)
			&& Detail::GpNear((IkResult.OutEndPosition - IkResult.OutJointPosition).Length(), 1.0f,
				1.0e-4f)
			&& Detail::GpNearVec(IkResult.OutEndPosition, IkRequest.EffectorPosition, 1.0e-4f),
		"Animation: HARD: both limb lengths are preserved and the end effector reaches the target");
	Expect(IkResult.OutJointPosition.Y < 1.0f,
		"Animation: the joint bends toward the pole plane rather than staying on the axis");

	Maho::FTwoBoneIKRequest OutOfReach = IkRequest;
	OutOfReach.EffectorPosition        = Maho::FVec3{ 0.0f, 5.0f, 0.0f };
	Maho::FTwoBoneIKResult ClampedResult;
	Expect(Maho::SolveTwoBoneIK(OutOfReach, ClampedResult) && ClampedResult.bClampedToMaxReach
			&& Detail::GpNear(ClampedResult.OutEndPosition.Y, 2.0f, 1.0e-4f),
		"Animation: HARD: an out-of-reach target clamps the chain to full extension (2.0 m)");

	Maho::FTwoBoneIKRequest StretchRequest = OutOfReach;
	StretchRequest.bAllowStretching        = true;
	StretchRequest.StartStretchRatio       = 0.9f;
	StretchRequest.MaxStretchScale         = 1.2f;
	StretchRequest.EffectorPosition        = Maho::FVec3{ 0.0f, 4.0f, 0.0f };
	Maho::FTwoBoneIKResult StretchResult;
	Expect(Maho::SolveTwoBoneIK(StretchRequest, StretchResult)
			&& Detail::GpNear(StretchResult.AppliedStretchScale, 1.2f, 1.0e-4f)
			&& Detail::GpNear(StretchResult.OutEndPosition.Y, 2.4f, 1.0e-3f),
		"Animation: HARD: with stretching allowed the chain reaches 2.4 m (1.2x of 2.0 m)");

	Maho::FTwoBoneIKRequest CollinearPole = IkRequest;
	CollinearPole.JointTargetPosition     = CollinearPole.RootPosition;
	Maho::FTwoBoneIKResult FallbackBasis;
	Expect(Maho::SolveTwoBoneIK(CollinearPole, FallbackBasis) && FallbackBasis.bUsedFallbackBasis,
		"Animation: HARD: a pole collinear with the chain axis falls back to a stable orthogonal "
		"basis instead of producing NaN");
	Maho::FTwoBoneIKRequest Degenerate = IkRequest;
	Degenerate.JointPosition           = Degenerate.RootPosition;
	Degenerate.EndPosition             = Degenerate.RootPosition;
	Maho::FTwoBoneIKResult DegenerateResult;
	Expect(!Maho::SolveTwoBoneIK(Degenerate, DegenerateResult),
		"Animation: a zero-length chain is rejected instead of dividing by zero");

	// ── FABRIK ─────────────────────────────────────────────────────────────────────────────
	std::array<Maho::FVec3, 4> Chain{};
	Chain[0] = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Chain[1] = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Chain[2] = Maho::FVec3{ 0.0f, 2.0f, 0.0f };
	Chain[3] = Maho::FVec3{ 0.0f, 3.0f, 0.0f };
	std::array<Maho::FVec3, 4> FabrikOut{};
	Maho::FFabrikRequest FabrikRequest;
	FabrikRequest.ChainPositions = Chain;
	FabrikRequest.TargetPosition = Maho::FVec3{ 0.5f, 2.0f, 0.0f };
	FabrikRequest.PrecisionMeters = 0.001f;
	FabrikRequest.MaxIterations   = 16u;
	Maho::FFabrikResult FabrikResult;
	FabrikResult.OutChainPositions = FabrikOut;
	Expect(Maho::SolveFabrik(FabrikRequest, FabrikResult) && FabrikResult.bConverged
			&& FabrikResult.FinalSlopMeters <= 0.001f,
		"Animation: HARD: FABRIK converges onto a reachable target inside 1 mm");
	Expect(Detail::GpNearVec(FabrikResult.OutChainPositions[0], Chain[0], 0.0f),
		"Animation: FABRIK keeps the root pinned exactly");
	bool bSegmentsPreserved = true;
	for (std::size_t Index = 1; Index < 4u; ++Index)
	{
		bSegmentsPreserved = bSegmentsPreserved
			&& Detail::GpNear((FabrikResult.OutChainPositions[Index]
					- FabrikResult.OutChainPositions[Index - 1u]).Length(), 1.0f, 1.0e-3f);
	}
	Expect(bSegmentsPreserved,
		"Animation: HARD: every FABRIK segment keeps its authored length (no stretch, no shrink)");

	Maho::FFabrikRequest UnreachableRequest = FabrikRequest;
	UnreachableRequest.TargetPosition       = Maho::FVec3{ 0.0f, 10.0f, 0.0f };
	std::array<Maho::FVec3, 4> StraightOut{};
	Maho::FFabrikResult StraightResult;
	StraightResult.OutChainPositions = StraightOut;
	Expect(Maho::SolveFabrik(UnreachableRequest, StraightResult)
			&& StraightResult.bUsedStraightLineFallback && !StraightResult.bConverged
			&& Detail::GpNear(StraightResult.OutChainPositions[3].Y, 3.0f, 1.0e-3f),
		"Animation: HARD: an unreachable target lays the 3-segment chain out straight (3 m) and "
		"reports the remaining slop instead of pretending to converge");

	// ── PoseSearch / motion matching ────────────────────────────────────────────────────────
	Maho::FPoseSearchDatabase Database;
	Expect(Database.Reserve(2u) && !Database.Reserve(3u),
		"Animation: a pose-search database width is locked once reserved");
	const float FeatureRows[6][2] = {
		{ 0.0f, 0.0f }, { 1.0f, 0.0f }, { 2.0f, 0.0f },
		{ 3.0f, 0.0f }, { 4.0f, 0.0f }, { 5.0f, 0.0f },
	};
	for (std::uint32_t Row = 0u; Row < 6u; ++Row)
	{
		Maho::FPoseSearchSampleInfo Info;
		Info.SourceSequenceId  = 7u;
		Info.SourceTimeSeconds = static_cast<float>(Row) * 0.1f;
		Expect(Database.AddSample(std::span<const float>(FeatureRows[Row], 2u), Info),
			"Animation: the pose-search sample was appended");
	}
	Maho::FPoseSearchDatabaseDesc DatabaseDesc;
	DatabaseDesc.MinMeanDeviation          = 0.1f;
	DatabaseDesc.bNormalizeByMeanDeviation = true;
	const float Weights[2] = { 1.0f, 1.0f };
	DatabaseDesc.DimensionWeights = std::span<const float>(Weights, 2u);
	Expect(Database.Build(DatabaseDesc) && Database.IsBuilt() && Database.GetSampleCount() == 6u,
		"Animation: the database was finalised for querying");
	Expect(Detail::GpNear(Database.GetMeanAbsDeviation(1u), 0.1f, 1.0e-6f),
		"Animation: HARD: a constant feature dimension is floored at 0.1 instead of dividing by ~0");
	const float  QueryVector[2] = { 1.4f, 0.0f };
	std::array<Maho::FPoseSearchNeighbor, 3> Neighbors{};
	const std::uint32_t Found = Database.FindNearest(std::span<const float>(QueryVector, 2u),
		std::span<Maho::FPoseSearchNeighbor>(Neighbors.data(), Neighbors.size()));
	Expect(Found == 3u, "Animation: the query returned the requested three neighbours");
	Expect(Neighbors[0].WeightedCost <= Neighbors[1].WeightedCost
			&& Neighbors[1].WeightedCost <= Neighbors[2].WeightedCost,
		"Animation: HARD: neighbours come back ordered by ascending weighted cost");
	Expect(Neighbors[0].SampleIndex == 1u || Neighbors[0].SampleIndex == 2u,
		"Animation: HARD: the nearest pose is the one adjacent to the query (1.5 m/s)");
	Maho::FPoseSearchNeighbor Best{};
	Expect(Database.FindBest(std::span<const float>(QueryVector, 2u), Best)
			&& Best.SampleIndex == Neighbors[0].SampleIndex,
		"Animation: FindBest agrees with the first neighbour");
	const float BadFeature[2] = { std::numeric_limits<float>::quiet_NaN(), 0.0f };
	Expect(!Database.AddSample(std::span<const float>(BadFeature, 2u), Maho::FPoseSearchSampleInfo{}),
		"Animation: HARD: a NaN feature is refused (it would make every distance NaN)");

	// ── sequence sampling: notify windows, loop wrap and root motion ─────────────────────────
	Detail::FSkeletonFixture Fixture;
	const Maho::FSkeletonHandle Skeleton = Anim->RegisterSkeleton(1u, Fixture.MakeDesc());
	Expect(Skeleton.IsValid() && Anim->GetBoneCount(Skeleton) == 3u,
		"Animation: the three-bone skeleton registered");
	Expect(Anim->GetBoneParent(Skeleton, 2u) == 1u
			&& Anim->GetBoneParent(Skeleton, 0u) == Maho::KInvalidBoneIndex,
		"Animation: the parent chain is queryable");
	Expect(!Anim->RegisterSkeleton(2u, Maho::FSkeletonDesc{}).IsValid(),
		"Animation: a structurally invalid skeleton description is refused");

	std::array<Maho::FBoneKeyframe, 3> RootKeys{};
	RootKeys[0].TimeSeconds = 0.0f;
	RootKeys[0].Position    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	RootKeys[1].TimeSeconds = 0.5f;
	RootKeys[1].Position    = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	RootKeys[2].TimeSeconds = 1.0f;
	RootKeys[2].Position    = Maho::FVec3{ 2.0f, 0.0f, 0.0f };
	std::array<Maho::FBoneKeyframe, 2> SpineKeys{};
	SpineKeys[0].TimeSeconds = 0.0f;
	SpineKeys[0].Position    = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	SpineKeys[1].TimeSeconds = 1.0f;
	SpineKeys[1].Position    = Maho::FVec3{ 0.0f, 1.0f, 0.5f };
	std::array<Maho::FBoneTrackDesc, 2> Tracks{};
	Tracks[0].BoneIndex = 0u;
	Tracks[0].Keys      = RootKeys;
	Tracks[1].BoneIndex = 1u;
	Tracks[1].Keys      = SpineKeys;

	std::array<Maho::FAnimNotifyEvent, 4> Notifies{};
	Notifies[0].TimeSeconds = 0.05f;
	Notifies[0].NotifyName  = "Head";
	Notifies[0].TagId       = 1u;
	Notifies[1].TimeSeconds = 0.2f;
	Notifies[1].DurationSeconds = 0.2f;
	Notifies[1].NotifyName  = "Window";
	Notifies[1].TagId       = 2u;
	Notifies[2].TimeSeconds = 0.5f;
	Notifies[2].NotifyName  = "Middle";
	Notifies[2].TagId       = 3u;
	Notifies[3].TimeSeconds = 0.95f;
	Notifies[3].NotifyName  = "Tail";
	Notifies[3].TagId       = 4u;

	Maho::FAnimSequenceDesc Sequence;
	Sequence.SequenceId         = 9u;
	Sequence.Skeleton           = Skeleton;
	Sequence.LengthSeconds      = 1.0f;
	Sequence.bLooping           = true;
	Sequence.bExtractRootMotion = true;
	Sequence.RootBoneIndex      = 0u;
	Sequence.BoneTracks         = Tracks;
	Sequence.Notifies           = Notifies;
	Expect(Sequence.IsValid() && Anim->RegisterSequence(Sequence).IsValid(),
		"Animation: the looping sequence registered");
	Expect(Anim->GetSequenceLength(Anim->FindSequence(9u)) == 1.0f,
		"Animation: the sequence length is queryable through the registry");

	// Notify windows on a non-looping walk: [0, 0.1) ... [0.9, 1.0).
	std::array<Maho::FBoneTransform, 3> SamplePose{};
	std::array<Maho::FAnimNotifyEvent, 8> NotifyBuffer{};
	std::size_t                           NotifyHits = 0u;
	bool                                  bEachNotifyOnce = true;
	std::array<std::uint32_t, 4>           NotifyCounts{};
	for (int Frame = 0; Frame < 10; ++Frame)
	{
		Maho::FAnimSampleOutput Output;
		Output.FiredNotifies = NotifyBuffer;
		const float Prev     = static_cast<float>(Frame) * 0.1f;
		const float Curr     = Prev + 0.1f;
		Expect(Anim->SampleSequenceById(9u, Prev, Curr, SamplePose, Output),
			"Animation: the sequence sampled through the registry");
		if (Frame == 0)
		{
			Expect(Output.bSampled, "Animation: the sample output is flagged as sampled");
		}
		for (std::uint32_t Index = 0; Index < Output.NumFiredNotifies; ++Index)
		{
			++NotifyHits;
			const std::uint32_t Tag = Output.FiredNotifies[Index].TagId;
			if (Tag >= 1u && Tag <= 4u)
			{
				++NotifyCounts[Tag - 1u];
			}
		}
	}
	for (const std::uint32_t Count : NotifyCounts)
	{
		bEachNotifyOnce = bEachNotifyOnce && Count == 1u;
	}
	Expect(NotifyHits == 4u && bEachNotifyOnce,
		"Animation: HARD: over ten frames every notify fires EXACTLY once (half-open [Prev, Curr))");

	// No frame boundary may double-fire a notify that sits exactly on it.
	std::array<Maho::FAnimNotifyEvent, 1> BoundaryNotify{};
	BoundaryNotify[0].TimeSeconds = 0.3f;
	BoundaryNotify[0].TagId       = 9u;
	Maho::FAnimSequenceDesc BoundarySequence = Sequence;
	BoundarySequence.SequenceId              = 10u;
	BoundarySequence.bLooping                = false;
	BoundarySequence.Notifies                = BoundaryNotify;
	Expect(Anim->RegisterSequence(BoundarySequence).IsValid(),
		"Animation: the boundary-notify sequence registered");
	std::size_t BoundaryHits = 0u;
	for (int Frame = 0; Frame < 6; ++Frame)
	{
		Maho::FAnimSampleOutput Output;
		Output.FiredNotifies = NotifyBuffer;
		const float Prev     = static_cast<float>(Frame) * 0.1f;
		(void)Anim->SampleSequenceById(10u, Prev, Prev + 0.1f, SamplePose, Output);
		BoundaryHits += Output.NumFiredNotifies;
	}
	Expect(BoundaryHits == 1u,
		"Animation: HARD: a notify exactly on a frame boundary fires once, never twice");

	// Loop wrap: the tail of the old pass and the head of the new one both fire.
	Maho::FAnimSampleOutput WrapOutput;
	WrapOutput.FiredNotifies = NotifyBuffer;
	Expect(Anim->SampleSequenceById(9u, 0.9f, 0.15f, SamplePose, WrapOutput)
			&& WrapOutput.bLooped && WrapOutput.NumFiredNotifies == 2u,
		"Animation: HARD: a loop wrap fires the tail notify (0.95) and the head notify (0.05) in "
		"one call");

	// Root motion across a linear segment and across the loop seam.
	const Maho::FRootMotionDelta HalfDelta = Maho::ExtractRootMotionDelta(Sequence, 0.0f, 0.5f);
	Expect(HalfDelta.bHasMotion && Detail::GpNear(HalfDelta.TranslationDelta.X, 1.0f, 1.0e-5f)
			&& Detail::GpNear(HalfDelta.TranslationDelta.Y, 0.0f, 1.0e-5f),
		"Animation: HARD: root motion over [0, 0.5) is exactly +1 m on X");
	// A LOOPING sequence wraps `Curr == Length` back to 0 by contract, so the whole-clip delta is
	// measured on a non-looping copy (the half-open rule makes 1.0 the same instant as 0.0).
	Maho::FAnimSequenceDesc NonLooping = Sequence;
	NonLooping.bLooping                = false;
	const Maho::FRootMotionDelta FullDelta = Maho::ExtractRootMotionDelta(NonLooping, 0.0f, 1.0f);
	Expect(Detail::GpNear(FullDelta.TranslationDelta.X, 2.0f, 1.0e-4f),
		"Animation: root motion over the whole clip is +2 m on X");
	Expect(Detail::GpNear(Maho::ExtractRootMotionDelta(Sequence, 0.0f, 1.0f).TranslationDelta.X,
			0.0f, 1.0e-4f),
		"Animation: HARD: on a LOOPING clip the time `Length` IS the time 0, so the delta is zero "
		"(the half-open sampling rule, not a lost frame)");
	const Maho::FRootMotionDelta WrapDelta = Maho::ExtractRootMotionDelta(Sequence, 0.9f, 0.1f);
	Expect(Detail::GpNear(WrapDelta.TranslationDelta.X, 0.4f, 1.0e-4f),
		"Animation: HARD: the wrap frame ACCUMULATES across the seam (2 - 1.8 + 0.2 == 0.4 m) "
		"instead of reporting a negative stride");

	// ── pose slots and CPU skinning with motion vectors ─────────────────────────────────────
	const Maho::FPoseHandle PoseCurrent = Anim->AcquirePose(Skeleton);
	const Maho::FPoseHandle PosePrevious = Anim->AcquirePose(Skeleton);
	Expect(PoseCurrent.IsValid() && PosePrevious.IsValid() && PoseCurrent != PosePrevious,
		"Animation: two pose slots acquired from the skeleton");
	std::array<Maho::FBoneTransform, 3> RefPoseOut{};
	Expect(Anim->GetRefPose(Skeleton, RefPoseOut)
			&& Detail::GpNearVec(RefPoseOut[1].Position, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1.0e-6f),
		"Animation: the reference pose is exactly the authored bind pose");
	Expect(Anim->GetPose(PoseCurrent, RefPoseOut),
		"Animation: an acquired pose is readable and starts from the reference pose");

	// The service-side transition state machine: both poses hold the same values here, so this grades
	// the lifecycle (start -> running -> finished exactly once), while the NUMBERS are graded above on
	// the header-only quintic and the per-bone state.
	const Maho::FPoseHandle PoseTransition = Anim->AcquirePose(Skeleton);
	Expect(PoseTransition.IsValid()
			&& Anim->StartInertialization(PoseCurrent, PosePrevious, 0.2f, PoseTransition)
			&& Anim->IsInertializationActive(PoseTransition),
		"Animation: the service started an inertialization transition and reports it active");
	Expect(Anim->TickInertialization(0.1f, PoseTransition)
			&& Anim->IsInertializationActive(PoseTransition),
		"Animation: the transition is still running halfway through");
	Expect(!Anim->TickInertialization(0.2f, PoseTransition)
			&& !Anim->IsInertializationActive(PoseTransition),
		"Animation: the transition finished and deactivated itself exactly once");
	Expect(!Anim->TickInertialization(0.1f, PoseTransition),
		"Animation: ticking a finished transition is a harmless no-op");
	Expect(!Anim->StartInertialization(Maho::FPoseHandle{}, PosePrevious, 0.2f, PoseTransition),
		"Animation: an invalid source pose is rejected");
	Anim->ReleasePose(PoseTransition);

	std::array<Maho::FSkinVertex, 2> Vertices{};
	Vertices[0].Position       = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Vertices[0].Normal         = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
	Vertices[0].NumInfluences  = 1u;
	Vertices[0].Influences[0].BoneIndex = 1u;
	Vertices[0].Influences[0].Weight    = 1.0f;
	Vertices[1].Position       = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	Vertices[1].Normal         = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Vertices[1].NumInfluences  = 2u;
	Vertices[1].Influences[0].BoneIndex = 0u;
	Vertices[1].Influences[0].Weight    = 0.5f;
	Vertices[1].Influences[1].BoneIndex = 2u;
	Vertices[1].Influences[1].Weight    = 0.5f;

	std::array<Maho::FVec3, 2> CurrPositions{};
	std::array<Maho::FVec3, 2> PrevPositions{};
	std::array<Maho::FVec3, 2> CurrNormals{};
	Expect(Anim->SkinCpu(PoseCurrent, PosePrevious, Vertices, CurrPositions, PrevPositions,
			   CurrNormals),
		"Animation: the service ran one CPU skinning pass with a previous pose");
	Expect(Detail::GpNearVec(CurrPositions[0], Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1.0e-4f)
			&& Detail::GpNearVec(PrevPositions[0], CurrPositions[0], 1.0e-6f),
		"Animation: HARD: an identical previous pose produces a ZERO motion vector, not a stale one");
	Expect(Detail::GpNear(CurrNormals[0].Z, 1.0f, 1.0e-4f),
		"Animation: the skinned normal stays unit length");
	Anim->ReleasePose(PosePrevious);

	// The pure reference path with a REAL previous pose: the motion vector must be the difference.
	std::array<Maho::FBoneTransform, 2> LocalCurrent{};
	LocalCurrent[1].Position = Maho::FVec3{ 0.0f, 2.0f, 0.0f };
	std::array<Maho::FBoneTransform, 2> LocalPrevious{};
	LocalPrevious[1].Position = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	std::vector<Maho::FVec3>   SkeletonPositions = { Maho::FVec3{}, Maho::FVec3{ 0.0f, 1.0f, 0.0f } };
	std::vector<Maho::FQuat>   SkeletonRotations(2);
	std::vector<Maho::FVec3>   SkeletonScales = { Maho::FVec3{ 1.0f, 1.0f, 1.0f },
		Maho::FVec3{ 1.0f, 1.0f, 1.0f } };
	std::vector<std::uint32_t> SkeletonParents = { Maho::KInvalidBoneIndex, 0u };
	Maho::FSkeletonDesc TwoBoneDesc;
	TwoBoneDesc.RefPosePositions = SkeletonPositions;
	TwoBoneDesc.RefPoseRotations = SkeletonRotations;
	TwoBoneDesc.RefPoseScales    = SkeletonScales;
	TwoBoneDesc.ParentIndices    = SkeletonParents;

	std::array<Maho::FMat4, 2> CurrentMatrices{};
	std::array<Maho::FMat4, 2> PreviousMatrices {};
	// Wave B1 / P3: `BuildSkinningMatrices` now takes the component-space scratch (full TRS
	// composition + inverse bind) instead of the two SoA arrays. Every scale in this fixture is 1,
	// so the numbers below are unchanged -- only the argument list is.
	std::array<Maho::FMat4, 2> ScratchComponentSpace{};
	Expect(Maho::BuildSkinningMatrices(TwoBoneDesc, LocalCurrent, CurrentMatrices,
			   ScratchComponentSpace)
			&& Maho::BuildSkinningMatrices(TwoBoneDesc, LocalPrevious, PreviousMatrices,
				ScratchComponentSpace),
		"Animation: both frames' skinning matrices were built from the hierarchy");

	std::array<Maho::FSkinVertex, 1> SingleVertex{};
	SingleVertex[0].Position           = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	SingleVertex[0].Normal             = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
	SingleVertex[0].NumInfluences      = 1u;
	SingleVertex[0].Influences[0].BoneIndex = 1u;
	SingleVertex[0].Influences[0].Weight    = 1.0f;
	std::array<Maho::FVec3, 1> SkinnedCurrent{}, SkinnedPrevious{}, SkinnedNormals{};
	Expect(Maho::SkinMeshCpu(SingleVertex, CurrentMatrices, PreviousMatrices, SkinnedCurrent,
			   SkinnedPrevious, SkinnedNormals),
		"Animation: the pure CPU skinning pass ran with both frames");
	Expect(Detail::GpNearVec(SkinnedCurrent[0], Maho::FVec3{ 0.0f, 2.0f, 0.0f }, 1.0e-4f)
			&& Detail::GpNearVec(SkinnedPrevious[0], Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1.0e-4f)
			&& Detail::GpNearVec(SkinnedCurrent[0] - SkinnedPrevious[0],
				Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1.0e-4f),
		"Animation: HARD: the vertex moved with its bone and the Curr-minus-Prev motion vector is "
		"exactly +1 m on Y");

	// ── AnimGraph IR evaluator ──────────────────────────────────────────────────────────────
	std::array<Maho::FAnimNodeIR, 3> Nodes{};
	Nodes[0].NodeType = Maho::EAnimNodeType::SequencePlayer;
	Nodes[0].NodeId   = 0u;
	Nodes[0].Int0     = 9; // the looping sequence
	Nodes[0].Float0   = 1.0f;
	Nodes[1]          = Nodes[0];
	Nodes[1].NodeId   = 1u;
	Nodes[2].NodeType = Maho::EAnimNodeType::TwoWayBlend;
	Nodes[2].NodeId   = 2u;
	Nodes[2].InputA   = 0u;
	Nodes[2].InputB   = 1u;
	Nodes[2].Float0   = 0.5f;

	Maho::FAnimGraphIR Graph;
	Graph.Version      = Maho::KAnimGraphIrVersion;
	Graph.Skeleton     = Skeleton;
	Graph.Nodes        = Nodes;
	Graph.OutputNodeId = 2u;

	Maho::FAnimGraphError GraphError;
	Expect(Maho::ValidateAnimGraph(Graph, GraphError),
		"Animation: the flat graph passed structural validation");
	Maho::FAnimGraphEvalContext Context;
	Context.NormalizedTime = 0.25f;
	Context.DeltaTimeSeconds = 1.0f / 60.0f;
	std::array<Maho::FBoneTransform, 3> GraphPose{};
	Maho::FAnimEvalStats GraphStats;
	Expect(Anim->EvaluateGraph(Graph, Context, GraphPose, &GraphStats)
			&& GraphStats.NumNodesEvaluated == 3u,
		"Animation: HARD: the graph evaluated all three nodes in array order");
	Expect(Detail::GpFinite(GraphPose[0].Position) && Detail::GpNear(GraphPose[0].Position.X, 0.5f,
			1.0e-3f),
		"Animation: the sampled sequence pose was blended and is a real value (0.5 m at t = 0.25)");

	Maho::FAnimNodeIR BrokenNode = Nodes[2];
	BrokenNode.InputA            = 2u; // self reference: not topologically sorted
	std::array<Maho::FAnimNodeIR, 3> BrokenNodes = { Nodes[0], Nodes[1], BrokenNode };
	Maho::FAnimGraphIR UnsortedGraph = Graph;
	UnsortedGraph.Nodes              = BrokenNodes;
	Maho::FAnimGraphError UnsortedError;
	Expect(!Maho::ValidateAnimGraph(UnsortedGraph, UnsortedError)
			&& UnsortedError.Message != nullptr,
		"Animation: HARD: a non-topologically-sorted graph is REJECTED with a message");
	Maho::FAnimEvalStats RejectedStats;
	std::array<Maho::FBoneTransform, 3> RejectedPose{};
	Expect(!Anim->EvaluateGraph(UnsortedGraph, Context, RejectedPose, &RejectedStats)
			&& RejectedStats.NumNodesEvaluated == 0u,
		"Animation: HARD: a rejected graph evaluates NOTHING (no partial pose is produced)");
	Maho::FAnimGraphIR BadOutput = Graph;
	BadOutput.OutputNodeId       = 9u;
	Expect(!Maho::ValidateAnimGraph(BadOutput, GraphError),
		"Animation: an out-of-range output node id is rejected");
	Maho::FAnimGraphIR BadVersion = Graph;
	BadVersion.Version            = Maho::KAnimGraphIrVersion + 1u;
	Expect(!Maho::ValidateAnimGraph(BadVersion, GraphError),
		"Animation: an unsupported IR version is rejected outright");

	Anim->Clear();
	Expect(Anim->GetStats().NumSkeletons == 0u && !Anim->FindSkeleton(1u).IsValid()
			&& !Anim->FindSequence(9u).IsValid(),
		"Animation: Clear() dropped every skeleton, sequence, pose and database");

	Expect(Detail::GpUninstallOne(Modules, "Animation") && Maho::GetAnimationService() == nullptr,
		"Animation: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 11) Audio -- multi-bus + sidechain ducking, 3D attenuation and stereo balance, acoustic occlusion
//     (low-pass high-frequency loss), concurrency rules, surface routing and real PCM output.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
namespace Detail
{

struct FGpAudioBuffer
{
	std::vector<float> Samples;
	std::uint32_t      FrameCount = 0u;

	explicit FGpAudioBuffer(std::uint32_t InFrameCount)
		: Samples(static_cast<std::size_t>(InFrameCount) * 2u, 0.0f)
		, FrameCount(InFrameCount)
	{
	}

	[[nodiscard]] float Rms(std::uint32_t Channel) const
	{
		double Energy = 0.0;
		for (std::uint32_t Frame = 0u; Frame < FrameCount; ++Frame)
		{
			const double Value = static_cast<double>(Samples[static_cast<std::size_t>(Frame) * 2u
				+ Channel]);
			Energy += Value * Value;
		}
		return FrameCount == 0u
			? 0.0f
			: static_cast<float>(std::sqrt(Energy / static_cast<double>(FrameCount)));
	}

	/// @brief Mean squared first difference / mean squared sample: a cheap high-frequency proxy.
	[[nodiscard]] float HighFrequencyRatio(std::uint32_t Channel) const
	{
		double DifferenceEnergy = 0.0;
		double SignalEnergy     = 0.0;
		for (std::uint32_t Frame = 1u; Frame < FrameCount; ++Frame)
		{
			const double Current = static_cast<double>(
				Samples[static_cast<std::size_t>(Frame) * 2u + Channel]);
			const double Previous = static_cast<double>(
				Samples[static_cast<std::size_t>(Frame - 1u) * 2u + Channel]);
			DifferenceEnergy += (Current - Previous) * (Current - Previous);
			SignalEnergy += Current * Current;
		}
		return SignalEnergy > 0.0
			? static_cast<float>(DifferenceEnergy / SignalEnergy)
			: 0.0f;
	}
};

/// @brief A floor at `y == 0`: distance is `Position.Y`, normal is `+Y`.
inline float GpVfxFloorSdf(void* UserData, const Maho::FVec3& Position, Maho::FVec3& OutNormal)
{
	(void)UserData;
	OutNormal = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	return Position.Y;
}

/// @brief Occlusion probes driven by a caller-set fraction.
inline float GpOcclusionClear(void* UserData, const Maho::FVec3&, const Maho::FVec3&)
{
	(void)UserData;
	return 0.0f;
}

inline float GpOcclusionBlocked(void* UserData, const Maho::FVec3&, const Maho::FVec3&)
{
	(void)UserData;
	return 1.0f;
}

} // namespace Detail

inline void TestAudioPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "Audio"),
		"Audio: InstallBatch loaded Audio.dll on its own");
	Maho::IAudioService* Audio = Maho::GetAudioService();
	Expect(Audio != nullptr && Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr,
		"Audio: the mixer resolved with NO window and NO device (an offline host is enough)");
	if (Audio == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Audio->IsStarted(), "Audio: the mixer reports itself started");

	constexpr std::uint32_t KSineClip = 100u;
	constexpr std::uint32_t KNoiseClip = 200u;
	Expect(Audio->GenerateSineClip(KSineClip, 48000u, 440.0f, 0.05f, 0.8f),
		"Audio: a deterministic 440 Hz sine clip was synthesised");
	Expect(Audio->GenerateNoiseClip(KNoiseClip, 48000u, 0.1f, 0.5f, 1234u),
		"Audio: a deterministic white-noise clip was synthesised");
	Expect(Audio->GetClipCount() == 2u, "Audio: both clips are registered");
	Expect(!Audio->GenerateSineClip(300u, 0u, 440.0f, 0.05f, 0.8f)
			&& !Audio->RegisterPcmClip(400u, 48000u, 1u, std::span<const float>{}),
		"Audio: an invalid sample rate / an empty clip is refused");
	const std::vector<float> TinyPcm(4u, 0.1f);
	Expect(!Audio->RegisterPcmClip(400u, 0u, 1u, TinyPcm),
		"Audio: a zero sample rate is refused");

	Maho::FAudioListenerState Listener;
	Listener.Position = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Listener.Forward  = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
	Listener.Right    = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	Listener.Up       = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Audio->SetListenerState(Listener);
	Expect(Detail::GpNearVec(Audio->GetListenerState().Forward, Listener.Forward, 1.0e-6f),
		"Audio: the listener state round trips");

	constexpr std::uint32_t KBlockFrames = 480u;
	const float             KBlockSeconds = static_cast<float>(KBlockFrames) / 48000.0f;

	// ── a real PCM block out of a 2D voice ────────────────────────────────────────────────────
	const Maho::FAudioVoiceHandle SineVoice = Audio->Play2D(KSineClip, Maho::EAudioBusType::SFX,
		1.0f, false, 1.0f);
	Expect(SineVoice.IsValid(), "Audio: the 2D sine voice started");
	Detail::FGpAudioBuffer FirstBlock(KBlockFrames);
	Audio->MixBlock(FirstBlock.Samples.data(), KBlockFrames, KBlockSeconds,
		Detail::GpOcclusionClear, nullptr);
	const Maho::FAudioMixStats FirstStats = Audio->GetStats();
	Expect(FirstStats.NumFramesMixed == KBlockFrames && FirstStats.NumActiveVoices >= 1u,
		"Audio: the block reports the frames it mixed and the voices it mixed");
	Expect(FirstBlock.Rms(0u) > 0.1f && FirstBlock.Rms(1u) > 0.1f,
		"Audio: HARD: the mixed block carries REAL non-silent PCM on both channels");
	Expect(Detail::GpNear(FirstBlock.Rms(0u), FirstBlock.Rms(1u), 1.0e-4f),
		"Audio: a centred 2D voice is balanced across the two channels");
	Expect(FirstStats.PeakLeft > 0.0f && FirstStats.PeakRight > 0.0f,
		"Audio: the peak telemetry is populated");

	const float VoiceGain = Audio->GetVoiceGain(SineVoice);
	Expect(VoiceGain > 0.0f, "Audio: the live voice reports a positive linear gain");

	// Determinism: replaying the same voice from scratch produces the same bytes.
	Expect(Audio->StopVoice(SineVoice) && !Audio->StopVoice(SineVoice),
		"Audio: stopping the voice works and a stale handle is rejected");
	Detail::FGpAudioBuffer SilenceScratch(KBlockFrames);
	Audio->MixBlock(SilenceScratch.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	const Maho::FAudioVoiceHandle Replay = Audio->Play2D(KSineClip, Maho::EAudioBusType::SFX,
		1.0f, false, 1.0f);
	Detail::FGpAudioBuffer SecondBlock(KBlockFrames);
	Audio->MixBlock(SecondBlock.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	Expect(Replay.IsValid() && Detail::GpSameBytes(FirstBlock.Samples.data(),
			SecondBlock.Samples.data(), FirstBlock.Samples.size() * sizeof(float)),
		"Audio: HARD: replaying one clip from the same state is BYTE-IDENTICAL (offline determinism)");
	Audio->StopAll();

	// ── 3D attenuation ───────────────────────────────────────────────────────────────────────
	Maho::FAudioPlayDesc NearPlay;
	NearPlay.BusType              = Maho::EAudioBusType::SFX;
	NearPlay.Volume               = 1.0f;
	NearPlay.Position             = Maho::FVec3{ 0.0f, 0.0f, -2.0f };
	NearPlay.Attenuation.InnerRadius = 1.0f;
	NearPlay.Attenuation.MaxDistance = 50.0f;
	NearPlay.Attenuation.RolloffFactor = 1.0f;
	const Maho::FAudioVoiceHandle NearVoice = Audio->Play3D(KSineClip, NearPlay);
	Audio->MixBlock(FirstBlock.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	const float NearRms = FirstBlock.Rms(0u);
	Expect(NearVoice.IsValid() && NearRms > 0.0f && NearRms < 0.6f,
		"Audio: HARD: a 3D source 2 m away is audible but quieter than the fully loud sphere");

	Maho::FAudioPlayDesc FarPlay = NearPlay;
	FarPlay.Position             = Maho::FVec3{ 0.0f, 0.0f, -40.0f };
	Audio->StopAll();
	const Maho::FAudioVoiceHandle FarVoice = Audio->Play3D(KSineClip, FarPlay);
	Audio->MixBlock(FirstBlock.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	const float FarRms = FirstBlock.Rms(0u);
	Expect(FarVoice.IsValid() && FarRms > 0.0f && FarRms < NearRms * 0.5f,
		"Audio: HARD: the 40 m source is much quieter than the 2 m one (inverse-distance falloff)");

	Maho::FAudioPlayDesc SilentPlay = NearPlay;
	SilentPlay.Position             = Maho::FVec3{ 0.0f, 0.0f, -500.0f };
	Audio->StopAll();
	const Maho::FAudioVoiceHandle SilentVoice = Audio->Play3D(KSineClip, SilentPlay);
	Audio->MixBlock(FirstBlock.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	Expect(SilentVoice.IsValid() && FirstBlock.Rms(0u) < 1.0e-6f,
		"Audio: HARD: a source beyond MaxDistance is exactly silent");

	// ── stereo panning (a source to the right must be louder on the right) ───────────────────
	Maho::FAudioPlayDesc RightPlay = NearPlay;
	RightPlay.Position             = Maho::FVec3{ 6.0f, 0.0f, 0.0f };
	Audio->StopAll();
	const Maho::FAudioVoiceHandle RightVoice = Audio->Play3D(KSineClip, RightPlay);
	Audio->MixBlock(FirstBlock.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	const float RightLeft  = FirstBlock.Rms(0u);
	const float RightRight = FirstBlock.Rms(1u);
	Expect(RightVoice.IsValid() && RightRight > RightLeft * 1.2f,
		"Audio: HARD: a source at +X puts more energy in the RIGHT channel");

	Maho::FAudioPlayDesc LeftPlay = NearPlay;
	LeftPlay.Position             = Maho::FVec3{ -6.0f, 0.0f, 0.0f };
	Audio->StopAll();
	const Maho::FAudioVoiceHandle LeftVoice = Audio->Play3D(KSineClip, LeftPlay);
	Audio->MixBlock(FirstBlock.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	Expect(LeftVoice.IsValid() && FirstBlock.Rms(0u) > FirstBlock.Rms(1u) * 1.2f,
		"Audio: HARD: a source at -X puts more energy in the LEFT channel");

	// A moving emitter keeps its voice alive and re-pans without restarting.
	Expect(Audio->SetVoicePosition(LeftVoice, Maho::FVec3{ 6.0f, 0.0f, 0.0f }),
		"Audio: a live 3D voice can be repositioned");
	Audio->MixBlock(FirstBlock.Samples.data(), KBlockFrames, KBlockSeconds, nullptr, nullptr);
	Expect(FirstBlock.Rms(1u) > FirstBlock.Rms(0u) * 1.2f,
		"Audio: HARD: after the move the pan follows the new position");

	Expect(!Audio->SetVoicePosition(Maho::FAudioVoiceHandle{}, Maho::FVec3{}),
		"Audio: an invalid handle cannot be repositioned");
	Audio->StopAll();

	// ── acoustic occlusion: level loss AND high-frequency loss ───────────────────────────────
	Maho::FAudioPlayDesc NoisePlay;
	NoisePlay.BusType          = Maho::EAudioBusType::SFX;
	NoisePlay.Volume           = 1.0f;
	NoisePlay.bLooping         = true;
	NoisePlay.Position         = Maho::FVec3{ 0.0f, 0.0f, -8.0f };
	NoisePlay.Attenuation.InnerRadius = 1.0f;
	NoisePlay.Attenuation.MaxDistance = 50.0f;
	(void)Audio->Play3D(KNoiseClip, NoisePlay);
	Detail::FGpAudioBuffer ClearBuffer(KBlockFrames);
	Audio->MixBlock(ClearBuffer.Samples.data(), KBlockFrames, KBlockSeconds,
		Detail::GpOcclusionClear, nullptr);
	Audio->StopAll();
	(void)Audio->Play3D(KNoiseClip, NoisePlay);
	Detail::FGpAudioBuffer BlockedBuffer(KBlockFrames);
	Audio->MixBlock(BlockedBuffer.Samples.data(), KBlockFrames, KBlockSeconds,
		Detail::GpOcclusionBlocked, nullptr);
	Expect(BlockedBuffer.Rms(0u) < ClearBuffer.Rms(0u) * 0.6f,
		"Audio: HARD: a fully occluded source loses level (the 0.65 attenuation term)");
	Expect(BlockedBuffer.HighFrequencyRatio(0u) < ClearBuffer.HighFrequencyRatio(0u) * 0.75f,
		"Audio: HARD: occlusion also removes HIGH END (the one-pole low-pass), which is what makes a "
		"source read as behind a wall instead of merely quiet");
	Audio->StopAll();

	// ── sidechain ducking ───────────────────────────────────────────────────────────────────
	const Maho::FAudioVoiceHandle MusicVoice =
		Audio->Play2D(KSineClip, Maho::EAudioBusType::Music, 1.0f, true, 1.0f);
	const Maho::FAudioVoiceHandle DialogueVoice =
		Audio->Play2D(KSineClip, Maho::EAudioBusType::Voice, 1.0f, true, 1.0f);
	Expect(MusicVoice.IsValid() && DialogueVoice.IsValid(),
		"Audio: a looping music bed and a looping dialogue voice are both live");
	Maho::FAudioDuckingDesc Ducking;
	Ducking.TriggerBusType = Maho::EAudioBusType::Voice;
	Ducking.TargetBusType  = Maho::EAudioBusType::Music;
	Ducking.DuckGain       = 0.3f;
	Ducking.AttackSeconds  = 0.05f;
	Ducking.ReleaseSeconds = 0.25f;
	Audio->SetDucking(Ducking);
	Detail::FGpAudioBuffer DuckBuffer(KBlockFrames);
	Audio->MixBlock(DuckBuffer.Samples.data(), KBlockFrames, 0.05f, nullptr, nullptr);
	const float DuckedMusicGain = Audio->GetBusEffectiveGain(Maho::EAudioBusType::Music);
	Expect(DuckedMusicGain < 0.6f && Detail::GpNear(DuckedMusicGain, 0.3f, 0.05f),
		"Audio: HARD: while the voice bus is active the music bus is ducked toward DuckGain (0.3)");
	Expect(Detail::GpNear(Audio->GetBusEffectiveGain(Maho::EAudioBusType::Voice), 1.0f, 0.05f),
		"Audio: the trigger bus itself is not ducked");

	Expect(Audio->StopVoice(DialogueVoice), "Audio: the dialogue voice stopped");
	Audio->MixBlock(DuckBuffer.Samples.data(), KBlockFrames, 0.5f, nullptr, nullptr);
	Expect(Detail::GpNear(Audio->GetBusEffectiveGain(Maho::EAudioBusType::Music), 1.0f, 0.05f),
		"Audio: HARD: once the trigger bus is empty the music bus releases back to 1.0");
	Audio->ClearDucking();
	Audio->StopAll();

	// ── concurrency rules ───────────────────────────────────────────────────────────────────
	Maho::FAudioConcurrencyDesc StopOldest;
	StopOldest.RuleType  = Maho::EAudioConcurrencyRuleType::StopOldest;
	StopOldest.MaxVoices = 2u;
	Audio->SetConcurrencyRule(Maho::EAudioBusType::SFX, StopOldest);
	Expect(Audio->GetConcurrencyRule(Maho::EAudioBusType::SFX).MaxVoices == 2u,
		"Audio: the SFX concurrency budget is two voices");
	const Maho::FAudioVoiceHandle StealOne = Audio->Play2D(KSineClip,
		Maho::EAudioBusType::SFX, 1.0f, true, 1.0f);
	const Maho::FAudioVoiceHandle StealTwo = Audio->Play2D(KSineClip,
		Maho::EAudioBusType::SFX, 1.0f, true, 1.0f);
	const Maho::FAudioVoiceHandle StealThree = Audio->Play2D(KSineClip,
		Maho::EAudioBusType::SFX, 1.0f, true, 1.0f);
	Expect(StealOne.IsValid() && StealTwo.IsValid() && StealThree.IsValid()
			&& Audio->GetBusVoiceCount(Maho::EAudioBusType::SFX) == 2u,
		"Audio: HARD: StopOldest keeps the bus at its budget by stealing the oldest voice");
	Expect(Audio->GetStats().NumVoicesStolen >= 1u,
		"Audio: the stolen-voice telemetry counted the eviction");
	Audio->StopAll();

	Maho::FAudioConcurrencyDesc RejectNew;
	RejectNew.RuleType  = Maho::EAudioConcurrencyRuleType::RejectNew;
	RejectNew.MaxVoices = 1u;
	Audio->SetConcurrencyRule(Maho::EAudioBusType::Ambience, RejectNew);
	(void)Audio->Play2D(KSineClip, Maho::EAudioBusType::Ambience, 1.0f, true, 1.0f);
	const std::uint32_t RejectedBefore = Audio->GetStats().NumVoicesRejected;
	const Maho::FAudioVoiceHandle RefusedVoice = Audio->Play2D(KSineClip,
		Maho::EAudioBusType::Ambience, 1.0f, true, 1.0f);
	Expect(!RefusedVoice.IsValid() && Audio->GetStats().NumVoicesRejected == RejectedBefore + 1u,
		"Audio: HARD: RejectNew refuses the extra voice and counts it");
	Audio->StopAll();

	// ── surface routing ─────────────────────────────────────────────────────────────────────
	Expect(Audio->RegisterSurfaceSound(3u, KSineClip) && Audio->ResolveSurfaceClip(3u) == KSineClip
			&& Audio->ResolveSurfaceClip(9u) == 0u,
		"Audio: a surface type routed to a clip, and an unmapped surface answers 0");
	const Maho::FAudioVoiceHandle SurfaceVoice = Audio->PlaySurface3D(3u, Maho::FVec3{ 0.0f, 0.0f, -2.0f });
	Expect(SurfaceVoice.IsValid()
			&& !Audio->PlaySurface3D(9u, Maho::FVec3{ 0.0f, 0.0f, -2.0f }).IsValid(),
		"Audio: playing a routed surface works and an unmapped surface plays nothing");

	// ── bus gain / mute ────────────────────────────────────────────────────────────────────
	Audio->SetBusGain(Maho::EAudioBusType::SFX, 0.5f);
	Expect(Detail::GpNear(Audio->GetBusGain(Maho::EAudioBusType::SFX), 0.5f, 1.0e-6f)
			&& Detail::GpNear(Audio->GetBusEffectiveGain(Maho::EAudioBusType::SFX), 0.5f, 1.0e-6f),
		"Audio: the bus gain is applied to the effective gain");
	Audio->SetBusMuted(Maho::EAudioBusType::SFX, true);
	Expect(Audio->IsBusMuted(Maho::EAudioBusType::SFX)
			&& Detail::GpNear(Audio->GetBusEffectiveGain(Maho::EAudioBusType::SFX), 0.0f, 1.0e-9f),
		"Audio: a muted bus reports a zero effective gain");
	Audio->StopAll();

	Audio->Clear();
	Expect(Audio->GetClipCount() == 0u && Audio->GetActiveVoiceCount() == 0u,
		"Audio: Clear() dropped every clip and voice");

	Expect(Detail::GpUninstallOne(Modules, "Audio") && Maho::GetAudioService() == nullptr,
		"Audio: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 12) VFX -- Emitter Stack Burst/Rate spawning, curl noise, SDF collision with restitution, Sprite and
//     Ribbon render-batch export and same-seed byte-exact simulation determinism.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
namespace Detail
{

[[nodiscard]] inline Maho::FVfxEmitterDesc GpMakeSpriteEmitter()
{
	Maho::FVfxEmitterDesc Emitter;
	Emitter.EmitterId      = 1u;
	Emitter.RenderType     = Maho::EVfxRenderType::SpriteBillboard;
	Emitter.MaxParticles   = 256u;
	Emitter.SpawnRatePerSec = 100.0f;
	Emitter.BurstCount     = 20u;
	Emitter.LifetimeMin    = 0.5f;
	Emitter.LifetimeMax    = 0.8f;
	Emitter.InitialSpeedMin = 1.0f;
	Emitter.InitialSpeedMax = 2.0f;
	Emitter.ConeHalfAngleRad = 0.3f;
	Emitter.Gravity        = Maho::FVec3{ 0.0f, -9.81f, 0.0f };
	Emitter.Drag           = 0.1f;
	Emitter.CurlNoiseStrength = 0.0f;
	Emitter.SizeStart      = 0.2f;
	Emitter.SizeEnd        = 0.0f;
	return Emitter;
}

} // namespace Detail

inline void TestVfxPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "VFX"),
		"VFX: InstallBatch loaded VFX.dll on its own");
	Maho::IVfxService* Vfx = Maho::GetVfxService();
	Expect(Vfx != nullptr && Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr,
		"VFX: the simulator resolved with NO device and NO renderer");
	if (Vfx == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Vfx->IsStarted(), "VFX: the simulator reports itself started");

	const Maho::FVfxEmitterDesc SpriteEmitter = Detail::GpMakeSpriteEmitter();
	Maho::FVfxSystemDesc System;
	System.SystemId        = 1u;
	System.Emitters        = std::span<const Maho::FVfxEmitterDesc>(&SpriteEmitter, 1u);
	System.DurationSeconds = 0.0f;
	System.bLooping        = false;
	Expect(Vfx->RegisterSystem(System) && Vfx->HasSystem(1u) && Vfx->GetSystemCount() == 1u,
		"VFX: a one-emitter sprite system registered");
	Expect(!Vfx->RegisterSystem(Maho::FVfxSystemDesc{}),
		"VFX: a system with no emitter is refused");
	Maho::FVfxEmitterDesc BadEmitter = SpriteEmitter;
	BadEmitter.MaxParticles          = 0u;
	Maho::FVfxSystemDesc BadSystem   = System;
	BadSystem.SystemId               = 2u;
	BadSystem.Emitters = std::span<const Maho::FVfxEmitterDesc>(&BadEmitter, 1u);
	Expect(!Vfx->RegisterSystem(BadSystem), "VFX: an emitter with a zero pool is refused");

	Maho::FVfxInstanceHandle InstanceA;
	Expect(Vfx->SpawnSystem(1u, Maho::FVec3{ 0.0f, 2.0f, 0.0f }, 4242u, InstanceA)
			&& InstanceA.IsValid() && Vfx->IsInstanceAlive(InstanceA),
		"VFX: a sprite instance spawned at a deterministic seed");
	Maho::FVfxInstanceHandle BadInstance;
	Expect(!Vfx->SpawnSystem(999u, Maho::FVec3{}, 1u, BadInstance),
		"VFX: spawning an unregistered system is refused");

	for (int Step = 0; Step < 10; ++Step)
	{
		Vfx->Tick(0.02f, nullptr, nullptr);
	}
	Expect(Vfx->GetLiveParticleCount() > 20u && Vfx->GetLiveInstanceCount() == 1u,
		"VFX: after 0.2 s the Burst 20 + 100/s Rate spawn really produced live particles");
	Expect(Vfx->GetStats().NumParticlesSpawned >= 40u,
		"VFX: the spawn telemetry counts both the burst and the rate");
	Expect(Vfx->GetStats().NumTicks == 10u,
		"VFX: the simulator counted exactly the ticks it ran");

	Maho::FVfxRenderBatch Batch;
	Vfx->BuildRenderBatch(Batch);
	Expect(Batch.NumInstances == 1u && Batch.NumSprites == Batch.NumLiveParticles
			&& Batch.NumSprites > 0u,
		"VFX: HARD: every live particle of a sprite emitter was exported as one sprite instance");
	Expect(Batch.NumRibbonVertices == 0u, "VFX: a sprite-only system exports no ribbon vertices");

	// ── same-seed determinism of the whole simulation ───────────────────────────────────────
	const auto RunSimulation = [Vfx](std::uint32_t Seed) -> std::vector<Maho::FVfxSpriteInstance>
	{
		Vfx->Clear();
		const Maho::FVfxEmitterDesc Emitter = Detail::GpMakeSpriteEmitter();
		Maho::FVfxSystemDesc LocalSystem;
		LocalSystem.SystemId = 1u;
		LocalSystem.Emitters = std::span<const Maho::FVfxEmitterDesc>(&Emitter, 1u);
		(void)Vfx->RegisterSystem(LocalSystem);
		Maho::FVfxInstanceHandle Handle;
		(void)Vfx->SpawnSystem(1u, Maho::FVec3{ 0.0f, 2.0f, 0.0f }, Seed, Handle);
		for (int Step = 0; Step < 10; ++Step)
		{
			Vfx->Tick(0.02f, nullptr, nullptr);
		}
		Maho::FVfxRenderBatch LocalBatch;
		Vfx->BuildRenderBatch(LocalBatch);
		std::vector<Maho::FVfxSpriteInstance> Copy(
			LocalBatch.Sprites.begin(),
			LocalBatch.Sprites.begin() + static_cast<std::ptrdiff_t>(LocalBatch.NumSprites));
		return Copy;
	};

	const std::vector<Maho::FVfxSpriteInstance> RunOne = RunSimulation(777u);
	const std::vector<Maho::FVfxSpriteInstance> RunTwo = RunSimulation(777u);
	const std::vector<Maho::FVfxSpriteInstance> RunOther = RunSimulation(778u);
	Expect(!RunOne.empty() && RunOne.size() == RunTwo.size(),
		"VFX: the deterministic runs produced the same particle count");
	Expect(Detail::GpSameBytes(RunOne.data(), RunTwo.data(),
			RunOne.size() * sizeof(Maho::FVfxSpriteInstance)),
		"VFX: HARD: the SAME seed reproduces bit-identical particle positions / sizes / colours");
	Expect(!Detail::GpSameBytes(RunOne.data(), RunOther.data(),
			std::min(RunOne.size(), RunOther.size()) * sizeof(Maho::FVfxSpriteInstance)),
		"VFX: a different seed produces a different particle set (the seed really drives every draw)");

	// ── curl noise: a divergence-free field must actually displace the particles ────────────
	const auto RunNoise = [Vfx](float CurlStrength) -> Maho::FVec3
	{
		Vfx->Clear();
		Maho::FVfxEmitterDesc Emitter = Detail::GpMakeSpriteEmitter();
		Emitter.Gravity               = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Emitter.Drag                  = 0.0f;
		Emitter.InitialSpeedMin       = 0.0f;
		Emitter.InitialSpeedMax       = 0.0f;
		Emitter.BurstCount            = 8u;
		Emitter.SpawnRatePerSec       = 0.0f;
		Emitter.LifetimeMin           = 5.0f;
		Emitter.LifetimeMax           = 5.0f;
		Emitter.CurlNoiseStrength     = CurlStrength;
		Maho::FVfxSystemDesc LocalSystem;
		LocalSystem.SystemId = 3u;
		LocalSystem.Emitters = std::span<const Maho::FVfxEmitterDesc>(&Emitter, 1u);
		(void)Vfx->RegisterSystem(LocalSystem);
		Maho::FVfxInstanceHandle Handle;
		(void)Vfx->SpawnSystem(3u, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 31337u, Handle);
		for (int Step = 0; Step < 20; ++Step)
		{
			Vfx->Tick(0.02f, nullptr, nullptr);
		}
		Maho::FVfxRenderBatch LocalBatch;
		Vfx->BuildRenderBatch(LocalBatch);
		return LocalBatch.NumSprites > 0u ? LocalBatch.Sprites[0].Position : Maho::FVec3{};
	};
	const Maho::FVec3 WithoutCurl = RunNoise(0.0f);
	const Maho::FVec3 WithCurl    = RunNoise(6.0f);
	Expect(Detail::GpNearVec(WithoutCurl, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 1.0e-3f)
			&& (WithCurl - WithoutCurl).Length() > 0.02f,
		"VFX: HARD: a still particle stays put, while CurlNoiseStrength 6 pushes it off the spot");

	// ── SDF collision: nothing ever ends up under the floor ────────────────────────────────
	Vfx->Clear();
	Maho::FVfxEmitterDesc CollideEmitter = Detail::GpMakeSpriteEmitter();
	CollideEmitter.Gravity               = Maho::FVec3{ 0.0f, -9.81f, 0.0f };
	CollideEmitter.InitialSpeedMin       = 0.5f;
	CollideEmitter.InitialSpeedMax       = 1.5f;
	CollideEmitter.LifetimeMin           = 2.0f;
	CollideEmitter.LifetimeMax           = 2.5f;
	CollideEmitter.bCollideWithSdf       = true;
	CollideEmitter.Restitution            = 0.9f;
	CollideEmitter.BurstCount            = 24u;
	CollideEmitter.SpawnRatePerSec       = 0.0f;
	Maho::FVfxSystemDesc CollideSystem;
	CollideSystem.SystemId = 4u;
	CollideSystem.Emitters = std::span<const Maho::FVfxEmitterDesc>(&CollideEmitter, 1u);
	Expect(Vfx->RegisterSystem(CollideSystem), "VFX: the colliding system registered");
	Maho::FVfxInstanceHandle CollideInstance;
	Expect(Vfx->SpawnSystem(4u, Maho::FVec3{ 0.0f, 2.0f, 0.0f }, 5150u, CollideInstance),
		"VFX: the colliding instance spawned");
	for (int Step = 0; Step < 40; ++Step)
	{
		Vfx->Tick(0.02f, Detail::GpVfxFloorSdf, nullptr);
	}
	Maho::FVfxRenderBatch CollideBatch;
	Vfx->BuildRenderBatch(CollideBatch);
	float LowestY = std::numeric_limits<float>::max();
	for (std::uint32_t Index = 0; Index < CollideBatch.NumSprites; ++Index)
	{
		LowestY = std::min(LowestY, CollideBatch.Sprites[Index].Position.Y);
	}
	Expect(CollideBatch.NumSprites > 0u && LowestY >= -0.02f,
		"VFX: HARD: no particle ever penetrates the SDF floor (the surface push-out works)");
	Expect(Vfx->GetStats().NumCollisions > 0u,
		"VFX: the collision telemetry counted the floor contacts");

	// Without a probe the same emitter simply falls through (an absent dependency is not an error).
	Vfx->Clear();
	(void)Vfx->RegisterSystem(CollideSystem);
	Maho::FVfxInstanceHandle NoProbeInstance;
	Expect(Vfx->SpawnSystem(4u, Maho::FVec3{ 0.0f, 2.0f, 0.0f }, 5150u, NoProbeInstance),
		"VFX: the same system spawned without an SDF probe");
	for (int Step = 0; Step < 40; ++Step)
	{
		Vfx->Tick(0.02f, nullptr, nullptr);
	}
	Maho::FVfxRenderBatch NoProbeBatch;
	Vfx->BuildRenderBatch(NoProbeBatch);
	float NoProbeLowest = std::numeric_limits<float>::max();
	for (std::uint32_t Index = 0; Index < NoProbeBatch.NumSprites; ++Index)
	{
		NoProbeLowest = std::min(NoProbeLowest, NoProbeBatch.Sprites[Index].Position.Y);
	}
	Expect(NoProbeBatch.NumSprites > 0u && NoProbeLowest < -0.5f,
		"VFX: with a null probe the particles fall through (the collision is optional by contract)");

	// ── ribbon export ──────────────────────────────────────────────────────────────────────
	Vfx->Clear();
	Maho::FVfxEmitterDesc RibbonEmitter = Detail::GpMakeSpriteEmitter();
	RibbonEmitter.EmitterId             = 2u;
	RibbonEmitter.RenderType            = Maho::EVfxRenderType::Ribbon;
	RibbonEmitter.MaxParticles          = 64u;
	RibbonEmitter.BurstCount            = 16u;
	RibbonEmitter.SpawnRatePerSec       = 20.0f;
	RibbonEmitter.LifetimeMin           = 1.0f;
	RibbonEmitter.LifetimeMax           = 1.5f;
	Maho::FVfxSystemDesc RibbonSystem;
	RibbonSystem.SystemId = 5u;
	RibbonSystem.Emitters = std::span<const Maho::FVfxEmitterDesc>(&RibbonEmitter, 1u);
	Expect(Vfx->RegisterSystem(RibbonSystem), "VFX: the ribbon system registered");
	Maho::FVfxInstanceHandle RibbonInstance;
	Expect(Vfx->SpawnSystem(5u, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 909u, RibbonInstance),
		"VFX: the ribbon instance spawned");
	for (int Step = 0; Step < 10; ++Step)
	{
		Vfx->Tick(0.02f, nullptr, nullptr);
	}
	Maho::FVfxRenderBatch RibbonBatch;
	Vfx->BuildRenderBatch(RibbonBatch);
	Expect(RibbonBatch.NumRibbonVertices == RibbonBatch.NumLiveParticles * 2u
			&& RibbonBatch.NumRibbonVertices >= 4u,
		"VFX: HARD: a ribbon emitter exports two vertices per live particle (a quad strip)");
	bool bTrailU = true;
	for (std::uint32_t Index = 0; Index < RibbonBatch.NumRibbonVertices; ++Index)
	{
		bTrailU = bTrailU && RibbonBatch.RibbonVertices[Index].U >= 0.0f
			&& RibbonBatch.RibbonVertices[Index].U <= 1.0f;
	}
	Expect(bTrailU, "VFX: every ribbon vertex carries a normalised 0..1 trail coordinate");
	Expect(Vfx->DespawnInstance(RibbonInstance) && !Vfx->IsInstanceAlive(RibbonInstance)
			&& !Vfx->DespawnInstance(RibbonInstance),
		"VFX: despawning a live instance works and the released handle is then rejected");

	// ── instance cap ───────────────────────────────────────────────────────────────────────
	Vfx->Clear();
	Maho::FVfxEmitterDesc TinyEmitter = Detail::GpMakeSpriteEmitter();
	TinyEmitter.MaxParticles          = 1u;
	TinyEmitter.BurstCount            = 1u;
	TinyEmitter.SpawnRatePerSec       = 0.0f;
	TinyEmitter.LifetimeMin           = 10.0f;
	TinyEmitter.LifetimeMax           = 10.0f;
	Maho::FVfxSystemDesc TinySystem;
	TinySystem.SystemId = 6u;
	TinySystem.Emitters = std::span<const Maho::FVfxEmitterDesc>(&TinyEmitter, 1u);
	Expect(Vfx->RegisterSystem(TinySystem), "VFX: the tiny system registered for the cap test");
	std::uint32_t Accepted = 0u;
	std::uint32_t Refused  = 0u;
	for (std::uint32_t Spawn = 0u; Spawn < 260u; ++Spawn)
	{
		Maho::FVfxInstanceHandle Handle;
		if (Vfx->SpawnSystem(6u, Maho::FVec3{}, Spawn, Handle))
		{
			++Accepted;
		}
		else
		{
			++Refused;
		}
	}
	Expect(Accepted == 256u && Refused == 4u && Vfx->GetLiveInstanceCount() == 256u,
		"VFX: HARD: the live-instance cap is exactly 256 and a spawn beyond it is refused");
	Expect(Vfx->GetStats().NumRejectedSpawns >= 4u,
		"VFX: the rejected-spawn telemetry counted the refusals");

	Vfx->Clear();
	Expect(Vfx->GetLiveInstanceCount() == 0u && Vfx->GetLiveParticleCount() == 0u
			&& !Vfx->HasSystem(1u),
		"VFX: Clear() dropped every system and instance");

	Expect(Detail::GpUninstallOne(Modules, "VFX") && Maho::GetVfxService() == nullptr,
		"VFX: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 13) Sequencer -- six track types, CameraCut, the exact half-open `(Prev, Curr]` event window and the
//     loop wrap.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestSequencerPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Detail::GpInstallOne(Modules, "Sequencer"),
		"Sequencer: InstallBatch loaded Sequencer.dll on its own");
	Maho::ISequencerService* Sequencer = Maho::GetSequencerService();
	Expect(Sequencer != nullptr && Maho::GetCameraService() == nullptr
			&& Maho::GetAudioService() == nullptr,
		"Sequencer: the timeline resolved with NO camera / NO audio dependency");
	if (Sequencer == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Sequencer->IsStarted(), "Sequencer: the timeline reports itself started");

	// ── a sequence that exercises all six track types ────────────────────────────────────────
	std::array<Maho::FSequencerTransformKey, 4> TransformKeys{};
	TransformKeys[0].TimeSeconds = 0.0f;
	TransformKeys[0].Position    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	TransformKeys[0].InterpType  = Maho::ESequencerInterpType::Step;
	TransformKeys[1].TimeSeconds = 0.5f;
	TransformKeys[1].Position    = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
	TransformKeys[1].InterpType  = Maho::ESequencerInterpType::Linear;
	TransformKeys[2].TimeSeconds = 1.0f;
	TransformKeys[2].Position    = Maho::FVec3{ 3.0f, 0.0f, 0.0f };
	TransformKeys[2].InterpType  = Maho::ESequencerInterpType::Cubic;
	TransformKeys[3].TimeSeconds = 1.5f;
	TransformKeys[3].Position    = Maho::FVec3{ 2.0f, 0.0f, 0.0f };
	TransformKeys[3].InterpType  = Maho::ESequencerInterpType::Linear;

	std::array<Maho::FSequencerScalarKey, 3> ScalarKeys{};
	ScalarKeys[0].TimeSeconds = 0.0f;
	ScalarKeys[0].Value       = 0.0f;
	ScalarKeys[0].InterpType  = Maho::ESequencerInterpType::Step;
	ScalarKeys[1].TimeSeconds = 0.5f;
	ScalarKeys[1].Value       = 1.0f;
	ScalarKeys[1].InterpType  = Maho::ESequencerInterpType::Linear;
	ScalarKeys[2].TimeSeconds = 1.0f;
	ScalarKeys[2].Value       = 3.0f;
	ScalarKeys[2].InterpType  = Maho::ESequencerInterpType::Cubic;

	std::array<Maho::FSequencerEventKey, 4> EventKeys{};
	EventKeys[0].TimeSeconds = 0.0f;
	EventKeys[0].EventId     = 1u;
	EventKeys[1].TimeSeconds = 0.25f;
	EventKeys[1].EventId     = 2u;
	EventKeys[2].TimeSeconds = 0.75f;
	EventKeys[2].EventId     = 3u;
	EventKeys[3].TimeSeconds = 1.25f;
	EventKeys[3].EventId     = 4u;

	std::array<Maho::FSequencerEventKey, 2> AudioKeys{};
	AudioKeys[0].TimeSeconds = 0.5f;
	AudioKeys[0].EventId     = 1u;
	AudioKeys[1].TimeSeconds = 1.5f;
	AudioKeys[1].EventId     = 2u;

	std::array<Maho::FSequencerCameraCutKey, 2> CameraKeys{};
	CameraKeys[0].TimeSeconds     = 0.0f;
	CameraKeys[0].CameraEntityKey = 500ull;
	CameraKeys[1].TimeSeconds     = 1.0f;
	CameraKeys[1].CameraEntityKey = 600ull;

	std::array<Maho::FSequencerTrackDesc, 6> Tracks{};
	Tracks[0].TrackId        = 1u;
	Tracks[0].TrackType      = Maho::ESequencerTrackType::Transform;
	Tracks[0].BindTargetKey  = 111ull;
	Tracks[0].TransformKeys  = TransformKeys;

	Tracks[1].TrackId        = 2u;
	Tracks[1].TrackType      = Maho::ESequencerTrackType::MaterialParam;
	Tracks[1].BindTargetKey  = 111ull;
	Tracks[1].ParamNameHash  = 42u;
	Tracks[1].ScalarKeys     = ScalarKeys;

	Tracks[2].TrackId        = 3u;
	Tracks[2].TrackType      = Maho::ESequencerTrackType::CameraCut;
	Tracks[2].CameraKeys     = CameraKeys;

	Tracks[3].TrackId        = 4u;
	Tracks[3].TrackType      = Maho::ESequencerTrackType::Audio;
	Tracks[3].BindTargetKey  = 77ull;
	Tracks[3].EventKeys      = AudioKeys;

	Tracks[4].TrackId        = 5u;
	Tracks[4].TrackType      = Maho::ESequencerTrackType::Event;
	Tracks[4].BindTargetKey  = 222ull;
	Tracks[4].EventKeys      = EventKeys;

	Tracks[5].TrackId              = 6u;
	Tracks[5].TrackType            = Maho::ESequencerTrackType::Animation;
	Tracks[5].BindTargetKey        = 4242ull;
	Tracks[5].SectionStartSeconds  = 0.5f;
	Tracks[5].SectionEndSeconds    = 1.5f;

	Maho::FSequenceAssetDesc SequenceDesc;
	SequenceDesc.SequenceId       = 1u;
	SequenceDesc.StartTimeSeconds = 0.0f;
	SequenceDesc.EndTimeSeconds   = 2.0f;
	SequenceDesc.Tracks           = Tracks;
	Expect(SequenceDesc.IsValid(), "Sequencer: the six-track sequence description is valid");
	Expect(Sequencer->RegisterSequence(SequenceDesc) && Sequencer->HasSequence(1u)
			&& Sequencer->GetSequenceCount() == 1u,
		"Sequencer: the sequence registered");
	Expect(!Sequencer->RegisterSequence(Maho::FSequenceAssetDesc{}),
		"Sequencer: an empty sequence is refused");
	Maho::FSequenceAssetDesc UnsortedDesc = SequenceDesc;
	UnsortedDesc.SequenceId               = 2u;
	std::array<Maho::FSequencerEventKey, 2> UnsortedEvents = { EventKeys[1], EventKeys[0] };
	std::array<Maho::FSequencerTrackDesc, 6> UnsortedTracks = Tracks;
	UnsortedTracks[4].EventKeys = UnsortedEvents;
	UnsortedDesc.Tracks         = UnsortedTracks;
	Expect(!Sequencer->RegisterSequence(UnsortedDesc),
		"Sequencer: HARD: a track whose keys are not time-sorted is refused at registration");

	const Maho::FSequencePlayerHandle Player = Sequencer->CreatePlayer(1u);
	Expect(Player.IsValid() && Detail::GpNear(Sequencer->GetPlayerTime(Player), 0.0f, 1.0e-6f)
			&& !Sequencer->IsPlayerPlaying(Player),
		"Sequencer: a player is created at the sequence start, paused");
	Expect(!Sequencer->CreatePlayer(999u).IsValid(),
		"Sequencer: a player cannot be created for an unknown sequence");

	Maho::FSequenceEvalResult Result;
	Sequencer->Tick(0.1f, Result);
	Expect(Result.bValid && Result.NumFiredEvents == 0u,
		"Sequencer: a paused player keeps evaluating its level channels but fires no event");

	Expect(Sequencer->Play(Player), "Sequencer: the player started");

	// ── the (Prev, Curr] window, step by step ───────────────────────────────────────────────
	std::uint32_t EventHits = 0u;
	std::uint32_t AudioHits = 0u;
	std::uint32_t Duplicates = 0u;
	std::array<std::uint32_t, 4> SeenEvents{};
	const auto Consume = [&Result, &EventHits, &AudioHits, &Duplicates, &SeenEvents]()
	{
		for (std::uint32_t Index = 0; Index < Result.NumFiredEvents; ++Index)
		{
			const std::uint32_t EventId = Result.FiredEvents[Index].EventId;
			++EventHits;
			if (EventId >= 1u && EventId <= 4u)
			{
				++SeenEvents[EventId - 1u];
				if (SeenEvents[EventId - 1u] > 1u)
				{
					++Duplicates;
				}
			}
		}
		AudioHits += Result.NumFiredAudioClips;
	};

	Sequencer->Tick(0.25f, Result);
	Expect(Result.bValid && Result.NumFiredEvents == 2u,
		"Sequencer: HARD: the first window (0, 0.25] delivers the t=0 cue and the t=0.25 cue");
	Consume();
	Expect(Result.NumActiveAnimClips == 0u,
		"Sequencer: the animation section has not started yet at t = 0.25");
	Sequencer->Tick(0.25f, Result);
	Expect(Result.NumFiredEvents == 0u,
		"Sequencer: HARD: the window (0.25, 0.5] does NOT re-deliver the t=0.25 cue");
	Consume();
	Expect(Result.NumFiredAudioClips == 1u && Result.FiredAudioClips[0] == 77u,
		"Sequencer: the audio track fired its clip id on the frame that crossed t = 0.5");
	Sequencer->Tick(0.25f, Result);
	Expect(Result.NumFiredEvents == 1u && Result.FiredEvents[0].EventId == 3u,
		"Sequencer: the t=0.75 event fired exactly on its crossing frame");
	Consume();
	Expect(Result.NumActiveAnimClips == 1u && Result.ActiveAnimClips[0] == 4242u,
		"Sequencer: the animation section (0.5 .. 1.5) is active at t = 0.75");
	Sequencer->Tick(0.25f, Result);
	Expect(Result.ActiveCameraEntityKey == 600ull,
		"Sequencer: HARD: the CameraCut track switched the active camera at t = 1.0");
	Consume();
	Sequencer->Tick(0.25f, Result);
	Expect(Result.NumFiredEvents == 1u && Result.FiredEvents[0].EventId == 4u,
		"Sequencer: the t=1.25 event fired");
	Consume();
	const std::uint32_t EventsBeforeLast = Sequencer->GetTotalFiredEventCount();
	Sequencer->Tick(0.25f, Result);
	Expect(Result.NumFiredAudioClips == 1u && Result.FiredAudioClips[0] == 77u,
		"Sequencer: the second audio cue fired at t = 1.5");
	Consume();
	Sequencer->Tick(0.25f, Result);
	Consume();
	Sequencer->Tick(0.25f, Result);
	Expect(Result.NumFiredEvents == 0u && Result.NumFiredAudioClips == 0u,
		"Sequencer: the closing window (1.75, 2.0] fires nothing new");
	Consume();
	Sequencer->Tick(0.25f, Result);
	Expect(EventHits == 4u && Duplicates == 0u,
		"Sequencer: HARD: over the whole playthrough each of the four events fired exactly ONCE");
	Expect(AudioHits == 2u,
		"Sequencer: HARD: both audio cues fired exactly once");
	Expect(Sequencer->GetTotalFiredEventCount() >= EventsBeforeLast
			&& !Sequencer->IsPlayerPlaying(Player),
		"Sequencer: the non-looping player stopped at the sequence end");

	// ── transform / scalar interpolation on the level channels ─────────────────────────────
	const auto SampleTransformAt = [Sequencer, Player, &Result](float Time) -> Maho::FVec3
	{
		(void)Sequencer->Stop(Player);
		(void)Sequencer->ScrubTo(Player, Time);
		Sequencer->Tick(0.0f, Result);
		for (std::uint32_t Index = 0; Index < Result.NumTransformOverrides; ++Index)
		{
			if (Result.TransformOverrides[Index].TargetKey == 111ull)
			{
				return Result.TransformOverrides[Index].Position;
			}
		}
		return Maho::FVec3{ -999.0f, -999.0f, -999.0f };
	};
	Expect(Detail::GpNearVec(SampleTransformAt(0.0f), Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 1.0e-5f)
			&& Detail::GpNearVec(SampleTransformAt(0.25f), Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 1.0e-5f),
		"Sequencer: HARD: a Step segment holds the LEFT key value for its whole span");
	Expect(Detail::GpNearVec(SampleTransformAt(0.75f), Maho::FVec3{ 2.0f, 0.0f, 0.0f }, 1.0e-5f),
		"Sequencer: the Linear segment interpolates exactly (1.0 -> 3.0 at the midpoint is 2.0)");
	const Maho::FVec3 CubicSample = SampleTransformAt(1.25f);
	Expect(CubicSample.X > 2.0f && CubicSample.X < 3.0f
			&& !Detail::GpNear(CubicSample.X, 2.5f, 1.0e-3f),
		"Sequencer: HARD: the Cubic segment is a real Catmull-Rom (it differs from the linear "
		"midpoint 2.5 and stays inside the key range)");

	(void)Sequencer->Stop(Player);
	(void)Sequencer->ScrubTo(Player, 0.75f);
	Sequencer->Tick(0.0f, Result);
	Expect(Result.NumScalarOverrides == 1u && Result.ScalarOverrides[0].ParamNameHash == 42u
			&& Result.ScalarOverrides[0].TargetKey == 111ull
			&& Detail::GpNear(Result.ScalarOverrides[0].Value, 2.0f, 1.0e-5f),
		"Sequencer: the MaterialParam track interpolates its named scalar (0.5 -> 1.0 at halfway)");

	// ── loop wrap ──────────────────────────────────────────────────────────────────────────
	const Maho::FSequencePlayerHandle Looper = Sequencer->CreatePlayer(1u);
	Expect(Looper.IsValid(), "Sequencer: a second player created for the loop test");
	Expect(Sequencer->SetLooping(Looper, true) && Sequencer->IsPlayerLooping(Looper),
		"Sequencer: looping enabled on the second player");
	Expect(Sequencer->ScrubTo(Looper, 1.8f) && Sequencer->Play(Looper),
		"Sequencer: the looping player scrubbed near the tail and started");
	const std::uint32_t TotalBeforeWrap = Sequencer->GetTotalFiredEventCount();
	Sequencer->Tick(0.3f, Result);
	Expect(Result.bLoopedThisTick && Result.NumFiredEvents == 1u
			&& Result.FiredEvents[0].EventId == 1u,
		"Sequencer: HARD: the wrap frame delivered the HEAD cue (t = 0) exactly once");
	Expect(Detail::GpNear(Sequencer->GetPlayerTime(Looper), 0.1f, 1.0e-4f),
		"Sequencer: HARD: the clock wrapped to 0.1 rather than clamping at the sequence end");
	// The wrap leaves the clock at ~0.0999999, so a 0.2 s step is what actually crosses the t = 0.25
	// cue; a 0.15 s step would stop just short of it and (correctly) fire nothing.
	Sequencer->Tick(0.2f, Result);
	Expect(Result.NumFiredEvents == 1u && Result.FiredEvents[0].EventId == 2u,
		"Sequencer: HARD: the t=0.25 cue fires on the first frame whose window really covers it");
	Expect(Sequencer->GetTotalFiredEventCount() == TotalBeforeWrap + 2u,
		"Sequencer: the running total counted both wrap-pass cues");

	// ── pause / scrub / playback rate ─────────────────────────────────────────────────────
	Expect(Sequencer->Pause(Looper), "Sequencer: the looping player paused");
	const float PausedAt = Sequencer->GetPlayerTime(Looper);
	Sequencer->Tick(0.5f, Result);
	Expect(Detail::GpNear(Sequencer->GetPlayerTime(Looper), PausedAt, 1.0e-6f)
			&& Result.NumFiredEvents == 0u,
		"Sequencer: HARD: a paused player freezes the clock and fires nothing");
	Expect(Sequencer->ScrubTo(Looper, 1.2f) && Sequencer->Play(Looper)
			&& Sequencer->SetPlaybackRate(Looper, 2.0f),
		"Sequencer: a scrub jump plus a 2x playback rate applied");
	Sequencer->Tick(0.1f, Result);
	Expect(Detail::GpNear(Sequencer->GetPlayerTime(Looper), 1.4f, 1.0e-4f),
		"Sequencer: HARD: playback rate 2 advances twice the wall delta");
	Expect(Sequencer->SetPlaybackRate(Looper, -1.0f)
			&& Detail::GpNear(Sequencer->GetPlaybackRate(Looper), 0.0f, 1.0e-6f),
		"Sequencer: HARD: a negative playback rate is CLAMPED to zero (reverse playback is a "
		"ScrubTo feature, never a backwards event window)");
	Expect(!Sequencer->SetPlaybackRate(Looper, std::numeric_limits<float>::quiet_NaN()),
		"Sequencer: a non-finite playback rate is refused");
	Expect(!Sequencer->SetLooping(Maho::FSequencePlayerHandle{}, true)
			&& !Sequencer->Play(Maho::FSequencePlayerHandle{})
			&& !Sequencer->ScrubTo(Maho::FSequencePlayerHandle{}, 1.0f),
		"Sequencer: every stale handle is rejected");

	// ── merged output across two players (slot order, last writer wins) ────────────────────
	Maho::FSequenceAssetDesc SecondDesc;
	SecondDesc.SequenceId       = 3u;
	SecondDesc.StartTimeSeconds = 0.0f;
	SecondDesc.EndTimeSeconds   = 1.0f;
	std::array<Maho::FSequencerTransformKey, 1> SecondKeys{};
	SecondKeys[0].TimeSeconds = 0.0f;
	SecondKeys[0].Position    = Maho::FVec3{ 9.0f, 0.0f, 0.0f };
	Maho::FSequencerTrackDesc SecondTrack;
	SecondTrack.TrackId       = 1u;
	SecondTrack.TrackType     = Maho::ESequencerTrackType::Transform;
	SecondTrack.BindTargetKey = 111ull;
	SecondTrack.TransformKeys = SecondKeys;
	std::array<Maho::FSequencerTrackDesc, 1> SecondTracks{ SecondTrack };
	SecondDesc.Tracks = SecondTracks;
	Expect(Sequencer->RegisterSequence(SecondDesc), "Sequencer: a second one-track sequence registered");
	const Maho::FSequencePlayerHandle Merged = Sequencer->CreatePlayer(3u);
	Expect(Merged.IsValid() && Sequencer->Play(Merged), "Sequencer: the second player started");
	Sequencer->Tick(0.05f, Result);
	Expect(Result.NumTransformOverrides >= 2u,
		"Sequencer: both players contributed a transform override in the same tick");
	Expect(Result.TransformOverrides[Result.NumTransformOverrides - 1u].TargetKey == 111ull
			&& Detail::GpNear(
				Result.TransformOverrides[Result.NumTransformOverrides - 1u].Position.X, 9.0f,
				1.0e-5f),
		"Sequencer: HARD: the LAST override in slot order wins for a shared target");

	Sequencer->Clear();
	Expect(Sequencer->GetPlayerCount() == 0u && !Sequencer->HasSequence(1u),
		"Sequencer: Clear() dropped every sequence and player");

	Expect(Detail::GpUninstallOne(Modules, "Sequencer") && Maho::GetSequencerService() == nullptr,
		"Sequencer: the module uninstalled cleanly");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// 14) END-TO-END SLICE -- all thirteen plugins loaded at ONCE and driven through one complete
//     miniature action slice:
//
//       input press -> ability activation (cooldown / mana / commit effect / cue)
//       -> VFX burst + 3D audio -> AI StateTree chase -> navmesh path
//       -> animation sample + notify -> camera pose + spring arm -> timeline event + camera cut
//       -> save the whole slice -> load it back -> verify every number survived -> unload all.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void TestGameplayS2S4EndToEndSlice()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// The batch is deliberately SCRAMBLED: every plugin declares zero module dependencies, so the
	// installer must accept them in any order and end with all thirteen live.
	const std::array<std::string_view, 13> Scrambled{
		"Sequencer", "Audio", "Ability", "GameplaySave", "GameplayTags", "VFX", "Camera", "AI",
		"Navigation", "Animation", "Input", "DataTable", "GameplayRuntime",
	};
	Expect(Modules.InstallBatch(Scrambled) && Modules.InstalledCount() == 13u,
		"S2S4: HARD: one InstallBatch loaded all THIRTEEN gameplay plugins (scrambled order)");
	Expect(Maho::GetGameplayTagService() != nullptr && Maho::GetDataTableService() != nullptr
			&& Maho::GetGameplaySaveService() != nullptr && Maho::GetInputService() != nullptr
			&& Maho::GetCameraService() != nullptr && Maho::GetGameplayRuntimeService() != nullptr
			&& Maho::GetAbilityService() != nullptr && Maho::GetNavigationService() != nullptr
			&& Maho::GetAIService() != nullptr && Maho::GetAnimationService() != nullptr
			&& Maho::GetAudioService() != nullptr && Maho::GetVfxService() != nullptr
			&& Maho::GetSequencerService() != nullptr,
		"S2S4: HARD: all thirteen anonymous services resolved at the same time");

	Maho::IGameplayTagService*         Tags       = Maho::GetGameplayTagService();
	Maho::IDataTableService*           Tables     = Maho::GetDataTableService();
	Maho::IGameplaySaveService*        Save       = Maho::GetGameplaySaveService();
	Maho::IInputService*               Input      = Maho::GetInputService();
	Maho::ICameraService*              Camera     = Maho::GetCameraService();
	Maho::IGameplayRuntimeService*     Runtime    = Maho::GetGameplayRuntimeService();
	Maho::IAbilityService*             Abilities  = Maho::GetAbilityService();
	Maho::INavigationService*          Nav        = Maho::GetNavigationService();
	Maho::IAIService*                  Ai         = Maho::GetAIService();
	Maho::IAnimationService*           Anim       = Maho::GetAnimationService();
	Maho::IAudioService*               Audio      = Maho::GetAudioService();
	Maho::IVfxService*                 Vfx        = Maho::GetVfxService();
	Maho::ISequencerService*           Sequencer  = Maho::GetSequencerService();
	if (Tags == nullptr || Tables == nullptr || Save == nullptr || Input == nullptr
		|| Camera == nullptr || Runtime == nullptr || Abilities == nullptr || Nav == nullptr
		|| Ai == nullptr || Anim == nullptr || Audio == nullptr || Vfx == nullptr
		|| Sequencer == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	constexpr std::uint64_t KPlayerEntity = 100ull;
	constexpr std::uint64_t KEnemyEntity  = 200ull;
	constexpr std::uint64_t KFireAbility  = 500ull;

	// ── 1) GameplayTags: the ability / state vocabulary the slice shares ─────────────────────
	const Maho::FGameplayTag CastingTag = Tags->RegisterTag("State.Combat.Casting");
	const Maho::FGameplayTag FireTag    = Tags->RegisterTag("Ability.Skill.Fireball");
	const Maho::FGameplayTag DeadTag    = Tags->RegisterTag("State.Dead");
	Expect(CastingTag.IsValid() && FireTag.IsValid() && Tags->MatchesTag(FireTag,
			   Tags->RegisterTag("Ability.Skill")),
		"S2S4: the hierarchical tag vocabulary registered and matches its parent chain");
	Expect(!Tags->MatchesTag(FireTag, DeadTag),
		"S2S4: two unrelated tag branches never match");

	// ── 2) DataTable: the spell row and its damage falloff curve ────────────────────────────
	Maho::FDataTableDesc SpellTable;
	SpellTable.TableName = "Spells";
	SpellTable.Columns   = { { "Damage", Maho::EDataColumnType::Int64 },
		{ "Cost", Maho::EDataColumnType::Float }, { "Cooldown", Maho::EDataColumnType::Float } };
	Maho::FDataTableRow FireballRow;
	FireballRow.RowName = "Fireball";
	FireballRow.Cells   = { Maho::FDataCellValue::MakeInt64(40),
		Maho::FDataCellValue::MakeFloat(10.0f), Maho::FDataCellValue::MakeFloat(2.0f) };
	SpellTable.Rows = { FireballRow };
	Expect(Tables->RegisterTable(SpellTable), "S2S4: the spell table registered");

	Maho::FCurveDesc Falloff;
	Falloff.CurveName         = "DamageFalloff";
	Falloff.ExtrapolationType = Maho::EExtrapolationType::Clamp;
	Falloff.Keys              = { { 0.0, 1.0, 0.0, 0.0, Maho::ECurveInterpType::Linear },
		{ 10.0, 0.5, 0.0, 0.0, Maho::ECurveInterpType::Linear } };
	Expect(Tables->RegisterCurve(Falloff), "S2S4: the falloff curve registered");
	Maho::FDataTableRow LoadedRow;
	Expect(Tables->FindRow("Spells", "Fireball", LoadedRow)
			&& LoadedRow.Cells[0].Int64Value == 40
			&& Detail::GpNear(Tables->EvaluateCurve("DamageFalloff", 5.0), 0.75, 1.0e-9),
		"S2S4: the spell data and the curve evaluate as authored (40 damage, 0.75 at 5 m)");

	// ── 3) Input: the player presses the cast key ───────────────────────────────────────────
	constexpr std::int32_t KCastKey = 0x46;
	Expect(Input->RegisterAction(Maho::FInputActionDesc{ 1u, "Fireball",
			   Maho::EInputValueType::Digital }),
		"S2S4: the Fireball input action registered");
	Maho::FInputMappingContextDesc CastContext;
	CastContext.ContextId     = 1u;
	CastContext.Name          = "Gameplay";
	CastContext.Priority      = 10;
	CastContext.bConsumeInput = true;
	Maho::FInputKeyMappingDesc CastMapping;
	CastMapping.ActionId = 1u;
	CastMapping.KeyCode  = KCastKey;
	CastContext.Mappings = { CastMapping };
	Expect(Input->AddMappingContext(CastContext), "S2S4: the gameplay mapping context pushed");
	const std::array<Maho::FRawKeySample, 1> CastPress{ Maho::FRawKeySample{ KCastKey,
		Maho::FVec3{ 1.0f, 0.0f, 0.0f }, true } };
	Input->Tick(CastPress, 0.05f);
	Expect(Input->GetActionState(1u) != nullptr
			&& Input->GetActionState(1u)->EventType == Maho::EInputTriggerEventType::Triggered,
		"S2S4: HARD: the cast key produced a Triggered action state");

	// ── 4) GameplayRuntime: the player behaviour, a timer and the frame-safe bus ────────────
	std::vector<Maho::FGameplayMessage> Received;
	Maho::FEntityBehaviorCallbacks PlayerCallbacks;
	PlayerCallbacks.TickGroup = Maho::EBehaviorTickGroupType::PostUpdate;
	PlayerCallbacks.OnEvent   = [&Received](std::uint64_t, const Maho::FGameplayMessage& Message)
	{ Received.push_back(Message); };
	const Maho::FBehaviorHandle PlayerBehavior =
		Runtime->AttachBehavior(KPlayerEntity, "Player", std::move(PlayerCallbacks));
	Expect(PlayerBehavior.IsValid(), "S2S4: the player behaviour attached");
	int CastTimerHits = 0;
	const Maho::FTimerHandle CastTimeout = Runtime->SetTimer(1.0, false,
		[&CastTimerHits]() { ++CastTimerHits; });
	Expect(CastTimeout.IsValid(), "S2S4: the cast timeout timer armed");
	Runtime->SetFixedTimeStep(0.1);

	// ── 5) Ability: the cast itself (tag gate -> cost -> cooldown -> commit effect -> cue) ──
	Expect(Abilities->SetEntityAttribute(KPlayerEntity,
			   Maho::FAttributeDesc{ "Health", 100.0f, 0.0f, 200.0f })
			&& Abilities->SetEntityAttribute(KPlayerEntity,
				Maho::FAttributeDesc{ "Mana", 50.0f, 0.0f, 100.0f }),
		"S2S4: the player attribute set authored");

	Maho::FGameplayEffectDesc BurnEffect;
	BurnEffect.EffectId        = 900u;
	BurnEffect.DurationType    = Maho::EAbilityEffectDurationType::HasDuration;
	BurnEffect.DurationSeconds = 2.0f;
	BurnEffect.PeriodSeconds   = 1.0f;
	BurnEffect.GrantedTags     = { CastingTag.Id };
	BurnEffect.CueTagId        = 8001u;
	BurnEffect.Modifiers       = { Maho::FGameplayEffectModifier{ "Health",
		Maho::EAbilityModifierOpType::Add, -5.0f } };
	Expect(Abilities->RegisterEffect(BurnEffect), "S2S4: the burn effect registered");

	Maho::FAbilityDesc Fireball;
	Fireball.AbilityId                = KFireAbility;
	Fireball.Name                     = "Fireball";
	Fireball.AbilityTagId             = FireTag.Id;
	Fireball.CooldownSeconds          = 2.0f;
	Fireball.CostAttributeName        = "Mana";
	Fireball.CostAmount               = 10.0f;
	Fireball.ActivationRequiredTags   = { CastingTag.Id };
	Fireball.EffectToApplyOnCommit    = 900u;
	Expect(Abilities->RegisterAbility(Fireball)
			&& Abilities->GrantAbility(KPlayerEntity, KFireAbility),
		"S2S4: the Fireball ability registered and granted");
	Abilities->AddOwnedTag(KPlayerEntity, CastingTag.Id);
	Expect(Abilities->CanActivateAbility(KPlayerEntity, KFireAbility)
			== Maho::EAbilityActivationResultType::Succeeded,
		"S2S4: HARD: the ability gate opened once the tag service's tag id was owned");
	Expect(Abilities->TryActivateAbility(KPlayerEntity, KFireAbility, KEnemyEntity)
			== Maho::EAbilityActivationResultType::Succeeded,
		"S2S4: HARD: the ability activated end to end");
	Expect(Detail::GpNear(Abilities->GetAttributeBase(KPlayerEntity, "Mana"), 40.0f, 1.0e-5f)
			&& Detail::GpNear(Abilities->GetCooldownRemaining(KPlayerEntity, KFireAbility), 2.0f,
				1.0e-5f),
		"S2S4: the cost (10 mana) was paid and the 2 s cooldown started");

	std::vector<Maho::FGameplayCueEvent> Cues;
	const std::size_t CueCount = Abilities->DrainCueEvents(Cues);
	Expect(CueCount >= 2u && Cues.front().CueTagId == FireTag.Id
			&& Cues.front().TargetEntityKey == KEnemyEntity,
		"S2S4: HARD: the activation cue carries the ability tag and targets the enemy");

	// The cue is what drives the presentation layer: VFX + audio + a message on the bus.
	Maho::FGameplayMessage CastMessage;
	CastMessage.ChannelTagId     = 9001ull;
	CastMessage.SenderEntityKey  = KPlayerEntity;
	CastMessage.TargetEntityKey  = KPlayerEntity;
	CastMessage.PayloadNumber    = static_cast<double>(LoadedRow.Cells[0].Int64Value)
		* Tables->EvaluateCurve("DamageFalloff", 5.0);
	CastMessage.PayloadText      = Tags->GetTagName(FireTag);
	CastMessage.PayloadVec3      = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Runtime->PublishMessage(CastMessage);
	Expect(Received.empty(), "S2S4: the cast message is queued, not delivered re-entrantly");
	Runtime->TickFrame(0.1);
	Expect(Received.size() == 1u
			&& Detail::GpNear(Received[0].PayloadNumber, 30.0, 1.0e-6)
			&& Received[0].PayloadText == "Ability.Skill.Fireball",
		"S2S4: HARD: the player behaviour received the cast message with the table * curve damage "
		"(40 * 0.75 == 30) and the tag-service name");

	// ── 6) VFX + Audio: the presentation half of the same cue ──────────────────────────────
	Maho::FVfxEmitterDesc Burst = Detail::GpMakeSpriteEmitter();
	Burst.BurstCount            = 30u;
	Burst.SpawnRatePerSec       = 0.0f;
	Burst.LifetimeMin           = 0.4f;
	Burst.LifetimeMax           = 0.6f;
	Maho::FVfxSystemDesc FireballVfx;
	FireballVfx.SystemId = 1u;
	FireballVfx.Emitters = std::span<const Maho::FVfxEmitterDesc>(&Burst, 1u);
	Expect(Vfx->RegisterSystem(FireballVfx), "S2S4: the fireball VFX system registered");
	Maho::FVfxInstanceHandle VfxInstance;
	Expect(Vfx->SpawnSystem(1u, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 2024u, VfxInstance),
		"S2S4: the fireball VFX instance spawned");
	for (int Step = 0; Step < 5; ++Step)
	{
		Vfx->Tick(0.02f, nullptr, nullptr);
	}
	Maho::FVfxRenderBatch VfxBatch;
	Vfx->BuildRenderBatch(VfxBatch);
	Expect(VfxBatch.NumSprites == 30u && VfxBatch.NumLiveParticles == 30u,
		"S2S4: HARD: the burst emitted exactly 30 particles and exported 30 sprite instances");

	Expect(Audio->GenerateSineClip(1u, 48000u, 220.0f, 0.05f, 0.9f),
		"S2S4: the fireball audio clip synthesised");
	Maho::FAudioListenerState Listener;
	Listener.Position = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Listener.Forward  = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
	Audio->SetListenerState(Listener);
	Maho::FAudioPlayDesc CastSound;
	CastSound.BusType  = Maho::EAudioBusType::SFX;
	CastSound.Position = Maho::FVec3{ 0.0f, 1.0f, -2.0f };
	const Maho::FAudioVoiceHandle CastVoice = Audio->Play3D(1u, CastSound);
	std::vector<float> MixBuffer(480u * 2u, 0.0f);
	Audio->MixBlock(MixBuffer.data(), 480u, 0.01f, nullptr, nullptr);
	float Peak = 0.0f;
	for (const float Sample : MixBuffer)
	{
		Peak = std::max(Peak, std::fabs(Sample));
	}
	Expect(CastVoice.IsValid() && Peak > 0.01f,
		"S2S4: HARD: the 3D cast sound really produced non-silent PCM in the mix block");

	// ── 7) AI + Navigation: the enemy notices and finds a path to the player ───────────────
	Maho::FStateTreeAssetDesc EnemyTree;
	EnemyTree.AssetId        = 1u;
	EnemyTree.Name           = "Enemy";
	EnemyTree.RootStateIndex = 0u;
	Maho::FStateTreeStateDesc IdleState;
	IdleState.StateId = 10u;
	Maho::FStateTreeTransitionDesc Notice;
	Notice.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnEvent;
	Notice.EventTag         = "Damaged";
	Notice.TargetStateIndex = 1u;
	IdleState.Transitions   = { Notice };
	Maho::FStateTreeStateDesc ChaseState;
	ChaseState.StateId             = 20u;
	ChaseState.TaskDurationSeconds = 0.1f;
	Maho::FStateTreeTransitionDesc Reached;
	Reached.TriggerType      = Maho::EStateTreeTransitionTriggerType::OnStateCompleted;
	Reached.TargetStateIndex = 2u;
	ChaseState.Transitions   = { Reached };
	Maho::FStateTreeStateDesc AttackState;
	AttackState.StateId = 30u;
	EnemyTree.States    = { IdleState, ChaseState, AttackState };
	Expect(Ai->RegisterAsset(EnemyTree), "S2S4: the enemy StateTree asset registered");
	const Maho::FStateTreeInstanceHandle Enemy = Ai->CreateInstance(1u, KEnemyEntity);
	Expect(Enemy.IsValid() && Ai->GetActiveStateId(Enemy) == 10u,
		"S2S4: the enemy instance started idle");
	Expect(Ai->SendEvent(Enemy, "Damaged") && Ai->TickInstance(Enemy, 0.02f)
			== Maho::EStateTreeStatusType::Running && Ai->GetActiveStateId(Enemy) == 20u,
		"S2S4: HARD: the damage event moved the enemy into the chase state");
	Expect(Ai->TickInstance(Enemy, 0.1f) == Maho::EStateTreeStatusType::Running
			&& Ai->GetActiveStateId(Enemy) == 30u,
		"S2S4: the chase completed and the enemy entered the attack state");

	Maho::FNavTileConfig NavConfig;
	NavConfig.TileSizeMeters      = 32.0f;
	NavConfig.CellSizeMeters      = 0.5f;
	NavConfig.AgentRadius         = 0.4f;
	NavConfig.MaxStepHeight       = 0.35f;
	NavConfig.MaxWalkableSlopeDeg = 45.0f;
	Expect(Nav->Configure(NavConfig), "S2S4: the navmesh configuration applied");
	const std::array<Maho::FNavInputTriangle, 2> Floor = Detail::GpMakeFloorTriangles();
	Expect(Nav->BuildTileFromTriangles(0, 0, Floor) && Nav->BuildTileFromTriangles(1, 0, Floor),
		"S2S4: two navmesh tiles baked from the level floor triangles");
	Maho::FNavPathResult EnemyPath;
	Maho::FNavPathResult EnemyPathAgain;
	Expect(Nav->FindPath(Maho::FVec3{ 30.0f, 0.0f, 4.0f }, Maho::FVec3{ 2.0f, 0.0f, 2.0f },
			   EnemyPath)
			&& EnemyPath.bFound && EnemyPath.Waypoints.size() >= 2u
			&& EnemyPath.TotalLength > 0.0f,
		"S2S4: HARD: the enemy found a cross-tile path to the player");
	Expect(Nav->FindPath(Maho::FVec3{ 30.0f, 0.0f, 4.0f }, Maho::FVec3{ 2.0f, 0.0f, 2.0f },
			   EnemyPathAgain)
			&& EnemyPathAgain.TotalLength == EnemyPath.TotalLength
			&& Detail::GpSameBytes(EnemyPath.Waypoints.data(), EnemyPathAgain.Waypoints.data(),
				EnemyPath.Waypoints.size() * sizeof(Maho::FVec3)),
		"S2S4: HARD: the same path query is byte-identical on a second call");

	// ── 8) Animation: the character plays a clip and fires its notify ──────────────────────
	Detail::FSkeletonFixture Fixture;
	const Maho::FSkeletonHandle Skeleton = Anim->RegisterSkeleton(1u, Fixture.MakeDesc());
	Expect(Skeleton.IsValid(), "S2S4: the character skeleton registered");
	std::array<Maho::FBoneKeyframe, 2> CastKeys{};
	CastKeys[0].TimeSeconds = 0.0f;
	CastKeys[1].TimeSeconds = 0.5f;
	CastKeys[1].Rotation    = Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1.2f);
	std::array<Maho::FBoneTrackDesc, 1> CastTracks{};
	CastTracks[0].BoneIndex = 1u;
	CastTracks[0].Keys      = CastKeys;
	std::array<Maho::FAnimNotifyEvent, 1> CastNotifies{};
	CastNotifies[0].TimeSeconds = 0.25f;
	CastNotifies[0].TagId       = 77u;
	Maho::FAnimSequenceDesc CastAnimation;
	CastAnimation.SequenceId    = 1u;
	CastAnimation.Skeleton      = Skeleton;
	CastAnimation.LengthSeconds = 0.5f;
	CastAnimation.bLooping      = false;
	CastAnimation.BoneTracks    = CastTracks;
	CastAnimation.Notifies      = CastNotifies;
	Expect(Anim->RegisterSequence(CastAnimation).IsValid(),
		"S2S4: the cast animation sequence registered");
	std::array<Maho::FBoneTransform, 3> AnimPose{};
	std::array<Maho::FAnimNotifyEvent, 4> AnimNotifyBuffer{};
	Maho::FAnimSampleOutput AnimOutput;
	AnimOutput.FiredNotifies = AnimNotifyBuffer;
	Expect(Anim->SampleSequenceById(1u, 0.0f, 0.3f, AnimPose, AnimOutput)
			&& AnimOutput.NumFiredNotifies == 1u && AnimOutput.FiredNotifies[0].TagId == 77u,
		"S2S4: HARD: the cast notify fired inside the [0, 0.3) window");
	Expect(Anim->SampleSequenceById(1u, 0.3f, 0.5f, AnimPose, AnimOutput)
			&& AnimOutput.NumFiredNotifies == 0u,
		"S2S4: HARD: the same notify did NOT fire twice on the following window");
	Expect(AnimPose[1].Rotation.W >= 0.0f
			&& Detail::GpNear(Detail::GpQuatLength(AnimPose[1].Rotation), 1.0f, 1.0e-4f),
		"S2S4: the sampled bone rotation is a unit quaternion");

	Maho::FAnimNodeIR PlayerNode;
	PlayerNode.NodeType = Maho::EAnimNodeType::SequencePlayer;
	PlayerNode.NodeId   = 0u;
	PlayerNode.Int0     = 1;
	std::array<Maho::FAnimNodeIR, 1> GraphNodes{ PlayerNode };
	Maho::FAnimGraphIR CastGraph;
	CastGraph.Skeleton     = Skeleton;
	CastGraph.Nodes        = GraphNodes;
	CastGraph.OutputNodeId = 0u;
	Maho::FAnimGraphEvalContext GraphContext;
	GraphContext.NormalizedTime = 0.6f;
	Expect(Anim->EvaluateGraph(CastGraph, GraphContext, AnimPose, nullptr),
		"S2S4: the flat cast graph evaluated");

	// ── 9) Camera + Sequencer: the presentation camera ─────────────────────────────────────
	Maho::FCameraRigDesc Rig;
	Rig.RigId         = 1u;
	Rig.Weight        = 1.0f;
	Rig.Pose.Position = Maho::FVec3{ 0.0f, 2.0f, 6.0f };
	Rig.Pose.Target   = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Expect(Camera->PushOrUpdateRig(Rig), "S2S4: the gameplay camera rig pushed");
	Camera->Tick(0.016f);
	Expect(Detail::GpNearVec(Camera->GetBlendedPose().Position, Rig.Pose.Position, 1.0e-4f),
		"S2S4: the camera holds the rig pose");
	Maho::FSpringArmDesc Arm;
	Arm.PivotWorld    = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Arm.DesiredOffset = Maho::FVec3{ 0.0f, 0.0f, -4.0f };
	Arm.ArmLength     = 4.0f;
	Arm.ProbeRadius   = 0.2f;
	Arm.LagSpeed      = 0.0f;
	Arm.RecoverySpeed = 3.0f;
	Detail::FProbeStub Stub;
	Stub.Distance = 1.5f;
	Maho::FSpringArmState ArmState;
	Camera->EvaluateSpringArm(Arm, ArmState, 0.016f, &Detail::GpProbePlane, &Stub);
	Expect(ArmState.bBlocked && Detail::GpNear(ArmState.CurrentArmLength, 1.3f, 1.0e-4f),
		"S2S4: HARD: the camera spring arm shortened against the arena wall (1.5 - 0.2 == 1.3 m)");

	std::array<Maho::FSequencerCameraCutKey, 2> CutKeys{};
	CutKeys[0].TimeSeconds     = 0.0f;
	CutKeys[0].CameraEntityKey = 1ull;
	CutKeys[1].TimeSeconds     = 0.2f;
	CutKeys[1].CameraEntityKey = 2ull;
	std::array<Maho::FSequencerEventKey, 1> TimelineEvents{};
	TimelineEvents[0].TimeSeconds = 0.1f;
	TimelineEvents[0].EventId     = 1u;
	Maho::FSequencerTrackDesc CutTrack;
	CutTrack.TrackId     = 1u;
	CutTrack.TrackType   = Maho::ESequencerTrackType::CameraCut;
	CutTrack.CameraKeys  = CutKeys;
	Maho::FSequencerTrackDesc EventTrack;
	EventTrack.TrackId       = 2u;
	EventTrack.TrackType     = Maho::ESequencerTrackType::Event;
	EventTrack.BindTargetKey = KEnemyEntity;
	EventTrack.EventKeys     = TimelineEvents;
	std::array<Maho::FSequencerTrackDesc, 2> SliceTracks{ CutTrack, EventTrack };
	Maho::FSequenceAssetDesc Cutscene;
	Cutscene.SequenceId       = 1u;
	Cutscene.StartTimeSeconds = 0.0f;
	Cutscene.EndTimeSeconds   = 1.0f;
	Cutscene.Tracks           = SliceTracks;
	Expect(Sequencer->RegisterSequence(Cutscene), "S2S4: the cut-scene timeline registered");
	const Maho::FSequencePlayerHandle CutPlayer = Sequencer->CreatePlayer(1u);
	Expect(CutPlayer.IsValid() && Sequencer->Play(CutPlayer), "S2S4: the cut-scene player started");
	Maho::FSequenceEvalResult Timeline;
	Sequencer->Tick(0.1f, Timeline);
	Expect(Timeline.bValid && Timeline.NumFiredEvents == 1u
			&& Timeline.FiredEvents[0].TargetKey == KEnemyEntity,
		"S2S4: HARD: the timeline event fired on the crossing frame");
	Sequencer->Tick(0.1f, Timeline);
	Expect(Timeline.ActiveCameraEntityKey == 2ull && Timeline.NumFiredEvents == 0u,
		"S2S4: HARD: the camera cut switched to camera 2 without re-firing the event");

	// ── 10) GameplaySave: persist the whole slice and prove it round trips ─────────────────
	const float  ManaAfterCast   = Abilities->GetAttributeBase(KPlayerEntity, "Mana");
	const float  CooldownLeft    = Abilities->GetCooldownRemaining(KPlayerEntity, KFireAbility);
	const double CurveAtFive     = Tables->EvaluateCurve("DamageFalloff", 5.0);
	const float  PathLength      = EnemyPath.TotalLength;
	const std::uint32_t EnemyState = Ai->GetActiveStateId(Enemy);

	Maho::FSaveDocument Slice;
	Slice.SchemaVersion   = 3;
	Slice.WorldName       = "FireballArena";
	Slice.PlayTimeSeconds = Runtime->GetWorldTimeSeconds();

	Maho::FSaveSection PlayerSection;
	PlayerSection.SectionName = "Player";
	// Entries are authored in canonical (key-sorted) order, which is the order the container writes.
	PlayerSection.Entries     = {
		Maho::FSaveEntry{ "AbilityTag", std::to_string(FireTag.Id) },
		Maho::FSaveEntry{ "CastingTag", std::to_string(CastingTag.Id) },
		Maho::FSaveEntry{ "Cooldown", std::to_string(static_cast<double>(CooldownLeft)) },
		Maho::FSaveEntry{ "Mana", std::to_string(static_cast<double>(ManaAfterCast)) },
	};
	Maho::FSaveSection WorldSection;
	WorldSection.SectionName = "World";
	WorldSection.Entries     = {
		Maho::FSaveEntry{ "DamageFalloffAt5", std::to_string(CurveAtFive) },
		Maho::FSaveEntry{ "EnemyState", std::to_string(EnemyState) },
		Maho::FSaveEntry{ "PathLength", std::to_string(static_cast<double>(PathLength)) },
		Maho::FSaveEntry{ "SpellDamage", std::to_string(LoadedRow.Cells[0].Int64Value) },
	};
	Maho::FSaveCellDelta Delta;
	Delta.GridName = "Arena";
	Delta.CellX    = 0;
	Delta.CellY    = 0;
	Delta.Revision = 1u;
	Delta.Payload  = { std::byte{ 0xAB }, std::byte{ 0xCD } };
	Slice.Sections   = { PlayerSection, WorldSection };
	Slice.CellDeltas = { Delta };

	const std::string SliceHash = Save->ComputeDocumentHash(Slice);
	std::vector<std::byte> SliceBytes;
	Expect(Save->SerializeToBytes(Slice, SliceBytes) && SliceBytes.size() > 44u
			&& SliceHash.size() == 64u,
		"S2S4: the slice serialized into the MSAV container with a SHA-256 digest");
	Maho::FSaveDocument Restored;
	std::string         LoadError;
	Expect(Save->DeserializeFromBytes(SliceBytes, Restored, 3u, LoadError) && LoadError.empty()
			&& Detail::GpSameSaveDocument(Slice, Restored),
		"S2S4: HARD: the whole slice reloaded structurally identical");

	const auto FindEntry = [](const Maho::FSaveDocument& Document, std::string_view Section,
		std::string_view Key) -> std::string
	{
		for (const Maho::FSaveSection& Candidate : Document.Sections)
		{
			if (Candidate.SectionName != Section)
			{
				continue;
			}
			for (const Maho::FSaveEntry& Entry : Candidate.Entries)
			{
				if (Entry.Key == Key)
				{
					return Entry.Value;
				}
			}
		}
		return std::string();
	};
	Expect(FindEntry(Restored, "Player", "Mana") == std::to_string(static_cast<double>(ManaAfterCast))
			&& FindEntry(Restored, "Player", "Cooldown")
				== std::to_string(static_cast<double>(CooldownLeft))
			&& FindEntry(Restored, "Player", "AbilityTag") == std::to_string(FireTag.Id)
			&& FindEntry(Restored, "World", "EnemyState") == std::to_string(EnemyState)
			&& FindEntry(Restored, "World", "PathLength")
				== std::to_string(static_cast<double>(PathLength))
			&& FindEntry(Restored, "World", "DamageFalloffAt5")
				== std::to_string(CurveAtFive),
		"S2S4: HARD: every cross-plugin number (mana, cooldown, ability tag id, AI state, navmesh "
		"path length, curve sample) came back byte-identical through the save container");
	Expect(Save->ComputeDocumentHash(Restored) == SliceHash,
		"S2S4: HARD: the reloaded document hashes to exactly the same SHA-256 digest");
	Expect(Detail::GpNear(
			   std::stod(FindEntry(Restored, "World", "DamageFalloffAt5")), 0.75, 1.0e-9)
			&& std::stoi(FindEntry(Restored, "World", "SpellDamage")) == 40,
		"S2S4: HARD: the restored curve sample and table damage are the live values (0.75 / 40)");

	// ── 11) Clean unload of all thirteen ──────────────────────────────────────────────────
	Runtime->Clear();
	Abilities->Clear();
	Vfx->Clear();
	Audio->Clear();
	Nav->Clear();
	Ai->Clear();
	Anim->Clear();
	Sequencer->Clear();
	Camera->Clear();
	Tags->Clear();
	Tables->Clear();
	Save->ClearMigrations();

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0u
			&& Maho::GetGameplayTagService() == nullptr && Maho::GetDataTableService() == nullptr
			&& Maho::GetGameplaySaveService() == nullptr && Maho::GetInputService() == nullptr
			&& Maho::GetCameraService() == nullptr
			&& Maho::GetGameplayRuntimeService() == nullptr && Maho::GetAbilityService() == nullptr
			&& Maho::GetNavigationService() == nullptr && Maho::GetAIService() == nullptr
			&& Maho::GetAnimationService() == nullptr && Maho::GetAudioService() == nullptr
			&& Maho::GetVfxService() == nullptr && Maho::GetSequencerService() == nullptr,
		"S2S4: HARD: all thirteen plugins unloaded again -- every service withdrawn, zero dangling");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point: runs the thirteen per-plugin acceptance suites in build order, then the cross-plugin
// end-to-end slice. `Main.cpp` calls it at the very end of `main()`.
// ═════════════════════════════════════════════════════════════════════════════════════════════════
inline void RunGameplayS2S4Tests()
{
	std::printf("[S2/S4] gameplay plugin acceptance suite starting (previous checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	TestGameplayTagsPlugin();
	TestDataTablePlugin();
	TestGameplaySavePlugin();
	TestInputPlugin();
	TestCameraPlugin();
	TestGameplayRuntimePlugin();
	TestAbilityPlugin();
	TestNavigationPlugin();
	TestAIPlugin();
	TestAnimationPlugin();
	TestAudioPlugin();
	TestVfxPlugin();
	TestSequencerPlugin();

	std::printf("[S2/S4] per-plugin suites done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	TestGameplayS2S4EndToEndSlice();

	std::printf("[S2/S4] gameplay plugin acceptance suite finished (checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxGameplay

