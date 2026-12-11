/// @file
/// @brief `Transaction.dll` -- the pure-mechanism transaction / undo-redo service (`ITransactionService`).
///
/// The plugin is deliberately ignorant of every business object: it stores two types of action and
/// nothing else.
///   - **Generic command**: the caller's own `DoFn` / `UndoFn` pair (`FTransactionAction`).
///   - **Reflected diff**: two `Archive` binary snapshots of ANY reflected type. Undo deserializes the
///     "before" image into the live object, redo deserializes the "after" one -- so a struct with
///     `std::string` / `std::vector` members is restored through the field-name codec instead of a
///     `memcpy` that would write someone else's heap pointer into it. `GetArchiveService()` is resolved
///     at CALL time, exactly like `Archive` resolves `GetReflectRegistry()`, which is why this DLL
///     declares no hard module dependency on either plugin.
///
/// Purity (verified with `dumpbin /DEPENDENTS Transaction.dll`):
///   - `CMakeLists.txt` lists `Reflect.Interfaces` / `Archive.Interfaces` (public header includes) and
///     `Log.Interfaces` (informational lines) -- all three are header-only INTERFACE targets, i.e.
///     include paths and never a DLL import library;
///   - the DLL therefore sees `MahoCore.dll`, `KERNEL32.dll` and the CRT, and nothing else: no
///     third-party library, no `Delegate`, no `Windows.h`.
///
/// Concurrency: one `std::mutex` guards the two stacks and the open nesting levels, and every recorded
/// closure runs OUTSIDE that lock (undo / cancel first MOVE the actions out, then execute them), so an
/// undo callback may call back into the service without deadlocking. Concurrent writers remain the
/// caller's contract to avoid; concurrent readers (`ListUndoStack`, `ExportHistoryJson`, ...) are safe.
#include <Transaction/ITransaction.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{

/// @brief The default history bound (`SetMaxHistory(0)` disables the bound entirely).
constexpr std::size_t KDefaultMaxHistory = 128;

/// @brief One stored action: EITHER a generic command OR a reflected before/after snapshot pair.
///
/// A single struct (rather than a class hierarchy) keeps the stacks flat and value-movable: the whole
/// history is one `std::vector<FTransactionEntry>`, so trimming the oldest entry is one `erase`.
struct FStoredAction
{
	std::string                  Description;
	Maho::TUniqueFunction<void()> DoFn;   ///< generic commands only: executes / re-executes
	Maho::TUniqueFunction<void()> UndoFn; ///< generic commands only: reverts

	bool                   bReflected  = false;
	void*                  TargetObject = nullptr; ///< the live instance the snapshots belong to
	const void*            TypeId       = nullptr; ///< `TypeToken<T>()` of that instance
	std::vector<std::byte> BeforeBinary;           ///< `Archive` binary image before the edit
	std::vector<std::byte> AfterBinary;            ///< `Archive` binary image after the edit
	std::string            FieldHint;              ///< audit only (`"Position"`); never affects restore
};

/// @brief One committed (or currently open) transaction: an id, a label and its merged actions.
struct FTransactionEntry
{
	std::uint64_t             Id = 0;
	std::string               Label;
	std::vector<FStoredAction> Actions;
};

/// @brief Whether any action of `Entry` restores through `Archive` (checked BEFORE the entry is popped,
///        so an uninstalled `Archive.dll` can never leave a half-applied history).
[[nodiscard]] bool ContainsReflectedAction(const FTransactionEntry& Entry) noexcept
{
	for (const FStoredAction& Action : Entry.Actions)
	{
		if (Action.bReflected)
		{
			return true;
		}
	}
	return false;
}

/// @brief Runs one action in the requested direction.
/// @return `false` when the underlying closure / archive restored nothing (logged, never thrown).
bool ApplyAction(FStoredAction& Action, bool bRedo)
{
	if (Action.bReflected)
	{
		Maho::IArchiveService* Archive = Maho::GetArchiveService();
		if (Archive == nullptr)
		{
			MAHO_LOG_WARN("Transaction", "cannot restore a reflected diff: Archive.dll is not installed");
			return false;
		}
		const std::span<const std::byte> Bytes = bRedo
			? std::span<const std::byte>(Action.AfterBinary.data(), Action.AfterBinary.size())
			: std::span<const std::byte>(Action.BeforeBinary.data(), Action.BeforeBinary.size());
		const Maho::FArchiveResult Result = Archive->DeserializeRaw(Action.TargetObject, Action.TypeId,
			Maho::EArchiveFormatType::Binary, Bytes);
		if (!Result.bSucceeded)
		{
			MAHO_LOG_WARN("Transaction", "restoring a reflected diff failed: {}",
				Result.ErrorMessage.empty() ? std::string_view("archive rejected the snapshot")
										    : std::string_view(Result.ErrorMessage));
			return false;
		}
		return true;
	}

	if (bRedo)
	{
		if (!Action.DoFn)
		{
			return false;
		}
		Action.DoFn();
		return true;
	}
	if (!Action.UndoFn)
	{
		return false;
	}
	Action.UndoFn();
	return true;
}

/// @brief Appends one `Name = Value` pair to a JSON object body (the caller owns the commas).
void AppendJsonString(std::string& Out, std::string_view Text)
{
	Out.push_back('"');
	for (const char Character : Text)
	{
		switch (Character)
		{
		case '"':  Out += "\\\""; break;
		case '\\': Out += "\\\\"; break;
		case '\n': Out += "\\n"; break;
		case '\r': Out += "\\r"; break;
		case '\t': Out += "\\t"; break;
		default:
			if (static_cast<unsigned char>(Character) < 0x20u)
			{
				constexpr char KHex[] = "0123456789abcdef";
				const auto       Code = static_cast<unsigned char>(Character);
				Out += "\\u00";
				Out.push_back(KHex[(Code >> 4) & 0x0Fu]);
				Out.push_back(KHex[Code & 0x0Fu]);
			}
			else
			{
				Out.push_back(Character);
			}
			break;
		}
	}
	Out.push_back('"');
}

/// @brief Serializes one stack (`[{"id":..,"label":..,"actions":..}, ...]`) into `Out`.
void AppendSummaryStack(std::string& Out, const std::vector<Maho::FTransactionSummary>& Stack)
{
	Out += '[';
	for (std::size_t Index = 0; Index < Stack.size(); ++Index)
	{
		if (Index != 0)
		{
			Out += ", ";
		}
		Out += "{\"id\": ";
		Out += std::to_string(Stack[Index].Id);
		Out += ", \"label\": ";
		AppendJsonString(Out, Stack[Index].Label);
		Out += ", \"actions\": ";
		Out += std::to_string(Stack[Index].ActionCount);
		Out += '}';
	}
	Out += ']';
}

/// @brief The anonymous `Transaction` module: `IModule` + the one `ITransactionService` of the process.
class FTransactionModule final : public Maho::IModule, public Maho::ITransactionService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(Maho::FModuleContext& Context) override
	{
		if (!Context.Services.Register<Maho::ITransactionService>(
				static_cast<Maho::ITransactionService*>(this)))
		{
			MAHO_LOG_ERROR("Transaction", "ITransactionService registration failed");
			return false;
		}

		const bool bReflect = (Maho::GetReflectRegistry() != nullptr);
		const bool bArchive = (Maho::GetArchiveService() != nullptr);
		MAHO_LOG_INFO("Transaction",
			"transaction service ready (max history {}; reflected diff {} / archive {})",
			KDefaultMaxHistory, bReflect ? "available" : "unavailable", bArchive ? "available" : "unavailable");
		(void)bReflect; // a Shipping build strips the log body, so the values must stay "used"
		(void)bArchive;
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		// Every entry owns move-only closures and (for a reflected diff) heap snapshots. They MUST be
		// destroyed while this DLL is still mapped: the closures' deleters live in the CALLER's module,
		// but the vectors / strings here are ours, and a leftover entry would be memory owned by a dead
		// image after unload.
		{
			std::lock_guard Lock(Mutex);
			bShutdown = true;
			Levels.clear();
			Open.Actions.clear();
			Open = FTransactionEntry{};
			UndoStack.clear();
			RedoStack.clear();
		}

		Context.Services.Unregister<Maho::ITransactionService>(
			static_cast<Maho::ITransactionService*>(this));
		MAHO_LOG_INFO("Transaction", "transaction service shut down (history cleared)");
	}

	// ── ITransactionService: nesting ───────────────────────────────────────────────────────

	bool BeginTransaction(std::string_view Label) override
	{
		std::lock_guard Lock(Mutex);
		if (bShutdown)
		{
			return false;
		}
		if (Levels.empty())
		{
			// The outermost call starts a FRESH transaction: its id is allocated here and its label is
			// the outermost one, so a nested "inner edit" never renames the history entry.
			Open          = FTransactionEntry{};
			Open.Id       = NextTransactionId++;
			Open.Label    = std::string(Label);
		}
		Levels.push_back(Open.Actions.size());
		return true;
	}

	bool CommitTransaction() override
	{
		std::lock_guard Lock(Mutex);
		if (bShutdown || Levels.empty())
		{
			return false;
		}

		Levels.pop_back();
		if (!Levels.empty())
		{
			// Nested commit: the actions were appended to the SAME open transaction, so this is a merge.
			return true;
		}

		if (Open.Actions.empty())
		{
			// An empty transaction is discarded silently: opening a scope and changing nothing must not
			// pollute the undo stack (that is what makes an RAII scope around a cancelled widget safe).
			Open = FTransactionEntry{};
			return false;
		}

		Open.Label = Open.Label.empty() ? std::string("Transaction") : Open.Label;
		UndoStack.push_back(std::move(Open));
		Open = FTransactionEntry{};
		RedoStack.clear();
		TrimHistoryLocked();
		return true;
	}

	bool CancelTransaction() override
	{
		std::vector<FStoredAction> Rollback;
		{
			std::lock_guard Lock(Mutex);
			if (bShutdown || Levels.empty())
			{
				return false;
			}

			const std::size_t LevelStart = Levels.back();
			Levels.pop_back();

			// Move the CURRENT level's actions out, newest first -- this is exactly the order a rollback
			// must run in, and it lets the closures run outside the lock (they may call back into us).
			if (Open.Actions.size() > LevelStart)
			{
				Rollback.reserve(Open.Actions.size() - LevelStart);
				for (std::size_t Index = Open.Actions.size(); Index > LevelStart; --Index)
				{
					Rollback.push_back(std::move(Open.Actions[Index - 1]));
				}
				Open.Actions.resize(LevelStart);
			}

			if (Levels.empty())
			{
				Open = FTransactionEntry{};
			}
		}

		for (FStoredAction& Action : Rollback)
		{
			(void)ApplyAction(Action, /*bRedo=*/false);
		}
		return true;
	}

	// ── ITransactionService: recording ─────────────────────────────────────────────────────

	bool RecordAction(Maho::FTransactionAction Action, bool bExecuteNow) override
	{
		if (!Action.DoFn)
		{
			MAHO_LOG_WARN("Transaction", "RecordAction rejected an action with no DoFn");
			return false;
		}

		FStoredAction Stored;
		Stored.Description = std::move(Action.Description);
		Stored.UndoFn      = std::move(Action.UndoFn);

		if (bExecuteNow)
		{
			// Runs BEFORE the action is stored, and outside the lock: the closure is the caller's code.
			Action.DoFn();
		}
		Stored.DoFn = std::move(Action.DoFn);

		return AddRecordedAction(std::move(Stored));
	}

	bool RecordReflectedChangeRaw(void* TargetObject, const void* TypeId,
		std::span<const std::byte> BeforeBinary, std::span<const std::byte> AfterBinary,
		std::string_view FieldHint) override
	{
		if (TargetObject == nullptr || TypeId == nullptr)
		{
			MAHO_LOG_WARN("Transaction", "RecordReflectedChangeRaw rejected a null object / type id");
			return false;
		}

		// Byte-equality IS the change test: `Archive`'s binary backend writes fields in declaration order,
		// so two snapshots of an unchanged object are identical byte-for-byte. A no-op edit therefore
		// records nothing, which keeps "drag a slider and let go where it started" out of the history.
		const bool bUnchanged = (BeforeBinary.size() == AfterBinary.size())
			&& (BeforeBinary.empty()
				|| std::memcmp(BeforeBinary.data(), AfterBinary.data(), BeforeBinary.size()) == 0);
		if (bUnchanged)
		{
			// Silently ignored on purpose: a widget that "edits" a value to what it already was must not
			// create a history entry, and it is not an error either -- hence `false` with no log line.
			return false;
		}

		if (Maho::GetArchiveService() == nullptr || Maho::GetReflectRegistry() == nullptr)
		{
			// Without `Archive` there is no way to restore the snapshot later, so accepting it would
			// create an entry that can never be undone. Reject it NOW, at the call site, instead.
			MAHO_LOG_WARN("Transaction",
				"reflected diff rejected: Reflect.dll / Archive.dll is not installed");
			return false;
		}

		FStoredAction Stored;
		Stored.bReflected   = true;
		Stored.TargetObject = TargetObject;
		Stored.TypeId       = TypeId;
		Stored.BeforeBinary.assign(BeforeBinary.begin(), BeforeBinary.end());
		Stored.AfterBinary.assign(AfterBinary.begin(), AfterBinary.end());
		Stored.FieldHint = std::string(FieldHint);
		Stored.Description = FieldHint.empty() ? std::string("Reflected change") : std::string(FieldHint);

		return AddRecordedAction(std::move(Stored));
	}

	// ── ITransactionService: history ───────────────────────────────────────────────────────

	bool Undo() override
	{
		FTransactionEntry Entry;
		{
			std::lock_guard Lock(Mutex);
			if (bShutdown || UndoStack.empty())
			{
				return false;
			}
			if (ContainsReflectedAction(UndoStack.back()) && Maho::GetArchiveService() == nullptr)
			{
				MAHO_LOG_WARN("Transaction", "Undo refused: a reflected diff needs Archive.dll");
				return false;
			}
			Entry = std::move(UndoStack.back());
			UndoStack.pop_back();
		}

		for (auto It = Entry.Actions.rbegin(); It != Entry.Actions.rend(); ++It)
		{
			(void)ApplyAction(*It, /*bRedo=*/false);
		}

		{
			std::lock_guard Lock(Mutex);
			RedoStack.push_back(std::move(Entry));
		}
		return true;
	}

	bool Redo() override
	{
		FTransactionEntry Entry;
		{
			std::lock_guard Lock(Mutex);
			if (bShutdown || RedoStack.empty())
			{
				return false;
			}
			if (ContainsReflectedAction(RedoStack.back()) && Maho::GetArchiveService() == nullptr)
			{
				MAHO_LOG_WARN("Transaction", "Redo refused: a reflected diff needs Archive.dll");
				return false;
			}
			Entry = std::move(RedoStack.back());
			RedoStack.pop_back();
		}

		for (FStoredAction& Action : Entry.Actions)
		{
			(void)ApplyAction(Action, /*bRedo=*/true);
		}

		{
			std::lock_guard Lock(Mutex);
			UndoStack.push_back(std::move(Entry));
			TrimHistoryLocked();
		}
		return true;
	}

	[[nodiscard]] bool IsInTransaction() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return !Levels.empty();
	}

	[[nodiscard]] std::uint32_t GetNestingDepth() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return static_cast<std::uint32_t>(Levels.size());
	}

	[[nodiscard]] bool CanUndo() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return !UndoStack.empty();
	}

	[[nodiscard]] bool CanRedo() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return !RedoStack.empty();
	}

	[[nodiscard]] std::size_t GetUndoCount() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return UndoStack.size();
	}

	[[nodiscard]] std::size_t GetRedoCount() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return RedoStack.size();
	}

	void SetMaxHistory(std::size_t MaxDepth) override
	{
		std::lock_guard Lock(Mutex);
		MaxHistory = MaxDepth;
		TrimHistoryLocked();
	}

	[[nodiscard]] std::size_t GetMaxHistory() const noexcept override
	{
		std::lock_guard Lock(Mutex);
		return MaxHistory;
	}

	void ClearHistory() override
	{
		std::lock_guard Lock(Mutex);
		UndoStack.clear();
		RedoStack.clear();
	}

	[[nodiscard]] std::vector<Maho::FTransactionSummary> ListUndoStack() const override
	{
		std::lock_guard Lock(Mutex);
		return SummarizeLocked(UndoStack);
	}

	[[nodiscard]] std::vector<Maho::FTransactionSummary> ListRedoStack() const override
	{
		std::lock_guard Lock(Mutex);
		return SummarizeLocked(RedoStack);
	}

	[[nodiscard]] std::string ExportHistoryJson() const override
	{
		std::vector<Maho::FTransactionSummary> UndoList;
		std::vector<Maho::FTransactionSummary> RedoList;
		std::size_t                            MaxDepth = 0;
		std::uint32_t                          Depth    = 0;
		bool                                   bInTransaction = false;
		std::uint64_t                          NextId   = 0;
		{
			std::lock_guard Lock(Mutex);
			UndoList      = SummarizeLocked(UndoStack);
			RedoList      = SummarizeLocked(RedoStack);
			MaxDepth      = MaxHistory;
			Depth         = static_cast<std::uint32_t>(Levels.size());
			bInTransaction = !Levels.empty();
			NextId        = NextTransactionId;
		}

		std::string Json;
		Json.reserve(256 + ((UndoList.size() + RedoList.size()) * 64));
		Json += "{\n";
		Json += "  \"maxHistory\": ";
		Json += std::to_string(MaxDepth);
		Json += ",\n  \"nestingDepth\": ";
		Json += std::to_string(Depth);
		Json += ",\n  \"inTransaction\": ";
		Json += bInTransaction ? "true" : "false";
		Json += ",\n  \"nextTransactionId\": ";
		Json += std::to_string(NextId);
		Json += ",\n  \"undoCount\": ";
		Json += std::to_string(UndoList.size());
		Json += ",\n  \"redoCount\": ";
		Json += std::to_string(RedoList.size());
		Json += ",\n  \"undoStack\": ";
		AppendSummaryStack(Json, UndoList);
		Json += ",\n  \"redoStack\": ";
		AppendSummaryStack(Json, RedoList);
		Json += "\n}\n";
		return Json;
	}

private:
	/// @brief Stores one recorded action: into the open transaction, or as an implicit one-action one.
	bool AddRecordedAction(FStoredAction&& Action)
	{
		std::lock_guard Lock(Mutex);
		if (bShutdown)
		{
			return false;
		}

		if (!Levels.empty())
		{
			Open.Actions.push_back(std::move(Action));
			return true;
		}

		// No open transaction: the action becomes a complete one-action transaction. A caller that only
		// ever does "apply + record one edit" therefore never has to spell out Begin/Commit.
		FTransactionEntry Entry;
		Entry.Id    = NextTransactionId++;
		Entry.Label = Action.Description.empty() ? std::string("Transaction") : Action.Description;
		Entry.Actions.push_back(std::move(Action));
		UndoStack.push_back(std::move(Entry));
		RedoStack.clear();
		TrimHistoryLocked();
		return true;
	}

	/// @brief Copies a stack into its public summaries (oldest first -- the `Undo` walk order).
	[[nodiscard]] static std::vector<Maho::FTransactionSummary> SummarizeLocked(
		const std::vector<FTransactionEntry>& Stack)
	{
		std::vector<Maho::FTransactionSummary> Summaries;
		Summaries.reserve(Stack.size());
		for (const FTransactionEntry& Entry : Stack)
		{
			Maho::FTransactionSummary Summary;
			Summary.Id          = Entry.Id;
			Summary.Label       = Entry.Label;
			Summary.ActionCount = Entry.Actions.size();
			Summaries.push_back(std::move(Summary));
		}
		return Summaries;
	}

	/// @brief Drops the oldest transactions until the stack fits `MaxHistory` (`0` == unlimited).
	void TrimHistoryLocked()
	{
		if (MaxHistory == 0)
		{
			return;
		}
		while (UndoStack.size() > MaxHistory)
		{
			UndoStack.erase(UndoStack.begin());
		}
	}

	mutable std::mutex Mutex;

	std::uint64_t                 NextTransactionId = 1;
	std::size_t                   MaxHistory        = KDefaultMaxHistory;
	bool                          bShutdown         = false;
	std::vector<std::size_t>      Levels;       ///< per-nesting-level action start index
	FTransactionEntry             Open;         ///< the transaction the open levels record into
	std::vector<FTransactionEntry> UndoStack;   ///< oldest first; `back()` is the newest commit
	std::vector<FTransactionEntry> RedoStack;   ///< oldest first; `back()` is the newest undo
};

const char* const KTransactionDependencies[] = { "Log", nullptr };

} // namespace

MAHO_IMPLEMENT_MODULE(FTransactionModule, "Transaction", KTransactionDependencies)
