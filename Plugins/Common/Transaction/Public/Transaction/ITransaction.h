/// @file
/// @brief The pure-mechanism transaction / undo-redo contract (`ITransactionService`), its value types
///        (`FTransactionAction`, `FTransactionSummary`) and the RAII scope guard (`FScopedTransaction`).
///
/// `Transaction.dll` owns NO knowledge of any business object. It stores two types of action:
///   - a **generic command** (`FTransactionAction::DoFn` / `UndoFn`) the caller writes by hand;
///   - a **reflected diff** recorded as two `Archive` binary snapshots of ANY reflected type, so an
///     already-reflected struct (`FTransformComponent`, `FMaterialAsset`, a project-side prefab node, a
///     test probe, ...) gets multi-step `Undo` / `Redo` without a single line of hand-written undo code.
///     The plugin resolves `IReflectRegistry` / `IArchiveService` at CALL time, which is why it declares
///     no hard module dependency on either of them: without `Archive` the generic path still works.
///
/// Semantics that callers may rely on:
///   - **Nesting merges.** `BeginTransaction` may be called N times; every `RecordAction` lands in the
///     ONE active transaction and only the OUTERMOST `CommitTransaction` pushes it onto the undo stack
///     (and clears the redo stack). A nested `CommitTransaction` merely closes its own level.
///   - **Cancel is a reverse rollback.** `CancelTransaction` closes the CURRENT nesting level and runs
///     the recorded undo functions in reverse order; the enclosing levels keep their own actions.
///   - **An empty transaction is discarded.** Committing a level with no action answers `false` and
///     leaves both stacks untouched.
///   - **A reflected diff with no change is ignored.** If the before / after snapshots are byte-equal,
///     nothing is recorded (the call answers `false`), so a widget that "edits" a value to what it
///     already was never pollutes the history.
///   - **History depth is bounded.** `SetMaxHistory(N)` keeps the newest N transactions; `0` means
///     unlimited. Trimming happens on commit, so a long editing session cannot grow without bound.
///
/// Threading: the implementation serializes its own state, and the recorded closures run OUTSIDE the
/// internal lock, so an undo callback may call back into the service. Concurrent WRITERS are still the
/// caller's contract to avoid (an editor drives undo from one thread); concurrent READS -- the summary
/// lists and `ExportHistoryJson` -- are safe at any time.
///
/// Purity: no third-party header, no `Delegate`, no `Windows.h`. Only `<Reflect/IReflect.h>` and
/// `<Archive/IArchive.h>` (both header-only interface targets) plus the standard library, so
/// `Transaction.Interfaces` carries include paths and never a DLL import library.
#pragma once

#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>

#include <Core/Base/TypeToken.h>
#include <Core/Base/UniqueFunction.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief One reversible command: what redo runs and what undo runs.
///
/// The callbacks are `TUniqueFunction`, i.e. move-only and heap-free for a small capture -- which is what
/// lets a caller capture a value by copy without paying an allocation per edit. `Description` is the
/// audit label that shows up in `FTransactionSummary` and in `ExportHistoryJson()`.
struct FTransactionAction
{
	std::string             Description;    ///< audit label (`"Move X"`, `"Paint terrain"`, ...)
	TUniqueFunction<void()> DoFn;           ///< executes / re-executes the action
	TUniqueFunction<void()> UndoFn;         ///< reverts the action
};

/// @brief One entry of the undo (`CanUndo`) or redo (`CanRedo`) stack.
struct FTransactionSummary
{
	std::uint64_t Id          = 0; ///< process-monotonic transaction id (never reused)
	std::string   Label;           ///< the label passed to `BeginTransaction`
	std::size_t   ActionCount = 0; ///< how many actions the transaction merged
};

/// @brief The transaction / undo-redo service implemented by the anonymous `Transaction.dll` plugin.
class ITransactionService
{
public:
	virtual ~ITransactionService() = default;

	/// @brief Opens one nesting level. The OUTERMOST call starts a fresh transaction with `Label`.
	/// @return `false` only when the service has been shut down.
	virtual bool BeginTransaction(std::string_view Label) = 0;

	/// @brief Records one generic command.
	///
	/// `bExecuteNow == false` (the default) means "the caller already applied it" -- the normal editor
	/// widget flow. `bExecuteNow == true` runs `DoFn` immediately before storing the action.
	/// With no active transaction the action is committed as a ONE-action transaction, so a simple
	/// caller never has to open a scope for a single edit.
	/// @return `false` for a null `DoFn` or a shut-down service.
	virtual bool RecordAction(FTransactionAction Action, bool bExecuteNow = false) = 0;

	/// @brief Records an already-captured before / after snapshot pair of a REFLECTED type.
	///
	/// Undo deserializes `BeforeBinary` into `TargetObject`, redo deserializes `AfterBinary`; both go
	/// through `Archive`'s binary backend, so a struct with `std::string` / `std::vector` members is
	/// restored correctly instead of being byte-copied.
	/// @param TargetObject  The live instance the snapshots were taken from (must outlive the history).
	/// @param TypeId        `TypeToken<T>()` of that instance.
	/// @param FieldHint     Optional audit hint (`"Position"`); it never affects the restore.
	/// @return `false` when the byte ranges are equal (no change -> nothing recorded), when the service
	///         is shut down, or when `Archive` / `Reflect` is not installed.
	virtual bool RecordReflectedChangeRaw(void* TargetObject, const void* TypeId,
		std::span<const std::byte> BeforeBinary, std::span<const std::byte> AfterBinary,
		std::string_view FieldHint = {}) = 0;

	/// @brief Closes one nesting level.
	/// @return `true` when the outermost level pushed a non-empty transaction onto the undo stack (or an
	///         inner level closed); `false` for a level with no action or with no open transaction.
	virtual bool CommitTransaction() = 0;

	/// @brief Closes the CURRENT level and rolls its actions back in REVERSE order.
	/// @return `false` when no transaction is open.
	virtual bool CancelTransaction() = 0;

	/// @brief Whether at least one nesting level is open.
	[[nodiscard]] virtual bool IsInTransaction() const noexcept = 0;

	/// @brief How many nesting levels are open (`0` == not in a transaction).
	[[nodiscard]] virtual std::uint32_t GetNestingDepth() const noexcept = 0;

	/// @brief Reverts the newest committed transaction (running its undo functions in reverse order).
	/// @return `false` when the undo stack is empty or `Archive` cannot restore a reflected diff.
	virtual bool Undo() = 0;

	/// @brief Re-applies the newest undone transaction (running its redo functions in order).
	/// @return `false` when the redo stack is empty.
	virtual bool Redo() = 0;

	[[nodiscard]] virtual bool        CanUndo() const noexcept     = 0;
	[[nodiscard]] virtual bool        CanRedo() const noexcept     = 0;
	[[nodiscard]] virtual std::size_t GetUndoCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetRedoCount() const noexcept = 0;

	/// @brief Bounds the undo stack to the newest `MaxDepth` transactions (`0` == unlimited).
	virtual void SetMaxHistory(std::size_t MaxDepth) = 0;

	/// @brief The current bound (`0` == unlimited).
	[[nodiscard]] virtual std::size_t GetMaxHistory() const noexcept = 0;

	/// @brief Drops every committed transaction from both stacks (the open transaction is untouched).
	virtual void ClearHistory() = 0;

	/// @brief A snapshot of the undo stack, OLDEST first (the order `Undo` walks backwards).
	[[nodiscard]] virtual std::vector<FTransactionSummary> ListUndoStack() const = 0;

	/// @brief A snapshot of the redo stack, OLDEST first (the order `Redo` walks forwards).
	[[nodiscard]] virtual std::vector<FTransactionSummary> ListRedoStack() const = 0;

	/// @brief Exports the whole history as UTF-8 RFC-8259 JSON: ids, labels, action counts, depth.
	///
	/// This is the AI / tooling audit surface: it names what changed without exposing the closures, so a
	/// log file can be read back by a human or by an agent.
	[[nodiscard]] virtual std::string ExportHistoryJson() const = 0;

	// ── C++20 template sugar: one line captures a reflected object's transaction (Reflect + Archive) ──

	/// @brief Serializes `Object` (through `Archive`'s binary backend) into `OutBefore`.
	/// @return `false` when `Archive` is not installed or the type is not reflected.
	template <typename T>
	bool CaptureReflectedBefore(const T& Object, std::vector<std::byte>& OutBefore) const
	{
		OutBefore.clear();
		IArchiveService* Archive = GetArchiveService();
		if (Archive == nullptr)
		{
			return false;
		}
		const FArchiveResult Result = Archive->SerializeRaw(std::addressof(Object), TypeToken<T>(),
			EArchiveFormatType::Binary, OutBefore);
		return Result.bSucceeded;
	}

	/// @brief Serializes `Object` NOW and records the `(BeforeBinary -> After)` diff as one action.
	/// @return Whatever `RecordReflectedChangeRaw` answered (`false` when nothing changed).
	template <typename T>
	bool RecordReflectedChange(T& Object, std::span<const std::byte> BeforeBinary,
		std::string_view FieldHint = {})
	{
		IArchiveService* Archive = GetArchiveService();
		if (Archive == nullptr)
		{
			return false;
		}
		std::vector<std::byte> After;
		const FArchiveResult Result = Archive->SerializeRaw(std::addressof(Object), TypeToken<T>(),
			EArchiveFormatType::Binary, After);
		if (!Result.bSucceeded)
		{
			return false;
		}
		return RecordReflectedChangeRaw(std::addressof(Object), TypeToken<T>(), BeforeBinary,
			std::span<const std::byte>(After.data(), After.size()), FieldHint);
	}
};

/// @brief RAII transaction scope: leaving the scope WITHOUT an explicit `Commit()` rolls it back.
///
/// ```cpp
/// {
///     Maho::FScopedTransaction Scope(Transaction, "Paint terrain");
///     Terrain.Paint(...);
///     Transaction->RecordAction(...);
///     Scope.Commit();          // omit this and the scope cancels instead
/// }
/// ```
class FScopedTransaction
{
public:
	/// @brief Opens one level on `InService` (`nullptr` makes the guard inert, which keeps an optional
	///        service usable without branching at every call site).
	explicit FScopedTransaction(ITransactionService* InService, std::string_view Label)
		: Service(InService)
		, bActive((InService != nullptr) && InService->BeginTransaction(Label))
	{
	}

	~FScopedTransaction()
	{
		if (bActive && Service != nullptr)
		{
			Service->CancelTransaction();
		}
	}

	FScopedTransaction(const FScopedTransaction&)            = delete;
	FScopedTransaction& operator=(const FScopedTransaction&) = delete;

	/// @brief Commits this level and disarms the guard.
	/// @return Whatever `CommitTransaction()` answered.
	bool Commit()
	{
		if (!bActive || Service == nullptr)
		{
			return false;
		}
		bActive = false;
		return Service->CommitTransaction();
	}

	/// @brief Cancels this level explicitly, then disarms the guard (the destructor is a no-op then).
	void Cancel()
	{
		if (bActive && Service != nullptr)
		{
			bActive = false;
			Service->CancelTransaction();
		}
	}

	/// @brief Whether this scope still owns an open, uncommitted level.
	[[nodiscard]] bool IsActive() const noexcept
	{
		return bActive;
	}

private:
	ITransactionService* Service = nullptr; ///< the service the scope was opened on (never owned)
	bool                 bActive = false;   ///< `true` until `Commit()` / `Cancel()` / destruction
};

/// @brief The transaction service, or `nullptr` when `Transaction.dll` is not installed.
[[nodiscard]] inline ITransactionService* GetTransactionService() noexcept
{
	return GetService<ITransactionService>();
}

} // namespace Maho
