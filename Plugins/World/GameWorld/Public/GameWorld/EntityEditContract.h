/// @file
/// @brief The EDIT-VERSION contract of a persistent world object: what revision a logical instance
///        starts at, and whether one write is allowed to replace another.
///
/// Why this is a PUBLIC, PURE header instead of two if-statements inside `MahoAgentBus.dll`:
/// a revision is not a transport concept. It belongs to the OBJECT -- "this is the 4th revision of the
/// wall at (12, 0, 8)" -- and the transport only carries the number. Putting the rule here means
///   1. the world (`GameWorld`) seeds and advances the revision with the SAME functions the wire uses,
///      so "the bus says 2 but the world says 1" is not expressible;
///   2. the regression suite (`Tests/`) can exercise the whole admission table in a `Runtime` build,
///      where `MahoAgentBus.dll` (a `TYPE Editor` plugin) does not exist at all;
///   3. no consumer links anything: this header is include-path only, like every `*.Interfaces` target.
///
/// The three states below are exhaustive on purpose. A write is either admitted, addressing something
/// that is not a project object (no persistent identity => `NotFound`), or carrying a stale expectation
/// (`Conflict`). There is deliberately no "best effort" fourth state: silently overwriting a concurrent
/// edit is the exact failure this contract exists to make impossible.
///
/// Vocabulary: a *logical instance* is the project-level object a GUID names (one placed actor with its
/// material slots); a *runtime part* is one ECS entity that draws one of its slots. The REVISION belongs
/// to the logical instance, which is why every part of one instance advances together.
///
/// `Type` spelling is used for the one classification field, per the engine-wide rule.
#pragma once

#include <cstdint>

namespace Maho
{

/// @brief The revision a persistent object's identity is registered at -- a fresh import is revision 1.
///
/// `0` is reserved for "this handle carries no persistent identity" (see `AdmitEntityEdit`), so an
/// imported object can never be mistaken for an unsaved, refactor-only entity and an OCC write can never
/// be handed a meaningless "revision 0" receipt. This is the value `ProjectImporter` publishes for every
/// instance and slot it spawns.
inline constexpr std::uint64_t KInitialEntityEditRevision = 1;

/// @brief The sentinel `GetEntityEditRevision` answers with for a handle that owns no identity.
inline constexpr std::uint64_t KUnidentifiedEntityEditRevision = 0;

/// @brief What one OCC-guarded write is allowed to do, given the live and the expected revision.
enum class EEntityEditAdmissionType : std::uint8_t
{
	/// @brief The write may be applied; the revision then advances to `NextEntityEditRevision(Current)`.
	Accepted = 0,

	/// @brief The target is not an editable project object (no identity, or the entity is gone).
	NotFound = 1,

	/// @brief The caller's `ExpectedRevision` is stale: the object moved since it was read.
	Conflict = 2,
};

/// @brief The OCC admission rule, as one constexpr function both the world and the wire call.
///
/// @param CurrentRevision  The object's live revision (`0` == it owns no persistent identity).
/// @param ExpectedRevision What the caller believes it is editing. **`0` means "force"**: that is the
///        FROZEN `MASP/1` convention (`MaspProtocol.h`'s `FMaspEntityPatchRecord::ExpectedRev` and
///        `FMaspComponentPatchJsonRequest::ExpectedRev` both document `0 == force`), and it stays the
///        protocol's escape hatch for a caller that owns the object exclusively. It is never treated as
///        "revision 0", because no object is ever registered at 0 -- which is what makes the force flag
///        unambiguous instead of an accidental match on a fresh object.
/// @return `NotFound` for an unidentified handle, `Conflict` for a stale expectation, else `Accepted`.
[[nodiscard]] constexpr EEntityEditAdmissionType AdmitEntityEdit(std::uint64_t CurrentRevision,
	std::uint64_t ExpectedRevision) noexcept
{
	if (CurrentRevision == KUnidentifiedEntityEditRevision)
	{
		return EEntityEditAdmissionType::NotFound;
	}
	if (ExpectedRevision != KUnidentifiedEntityEditRevision && ExpectedRevision != CurrentRevision)
	{
		return EEntityEditAdmissionType::Conflict;
	}
	return EEntityEditAdmissionType::Accepted;
}

/// @brief The revision an admitted write leaves behind: strictly increasing, never `0`.
///
/// A first commit on an unidentified handle yields `KInitialEntityEditRevision` rather than 2, so the
/// sequence a client observes is always `0 (no identity) -> 1 -> 2 -> ...` and never skips a value it
/// would have to explain.
[[nodiscard]] constexpr std::uint64_t NextEntityEditRevision(std::uint64_t CurrentRevision) noexcept
{
	return (CurrentRevision == KUnidentifiedEntityEditRevision) ? KInitialEntityEditRevision
	                                                           : CurrentRevision + 1;
}

} // namespace Maho
