# Maho — 架构底座 B5 执行文档（事务撤销框架 `Plugins/Common/Transaction` + 目录文件监视器 `Plugins/Common/FileWatch` + 补齐 B4/B5 交付文档）

> **目标**：完成五大底座收官之作 **B5**，同时在 `docs/M5_FOUNDATION_HANDOFF.md` 一并补录已实测通过的 B4 章节与 B5 章节：
> 1. **纯机制事务/撤销框架 `Plugins/Common/Transaction/`（`Transaction.dll` + `Transaction.Interfaces`）**：
>    - 与 `Reflect` + `Archive` 天然打通：既支持**通用自定义命令（`FTransactionAction { Do, Undo }`）**，又支持**反射对象自动快照差量事务（`RecordObjectBefore / RecordObjectAfter`）**——任何已反射的结构体（`FTransformComponent`、`FMaterialAsset` 等）无需手写 Undo 逻辑，一条命令自动获得多步 `Undo / Redo`、嵌套事务合并、最大历史栈限制与 AI 可读/可审计的 JSON 事务历史导出！
> 2. **跨平台接口、Win32 原生异步目录文件监视器 `Plugins/Common/FileWatch/`（`FileWatch.dll` + `FileWatch.Interfaces`）**：
>    - 基于 Win32 `ReadDirectoryChangesW`（独立轻量监听线程 + `OVERLAPPED` + 唤醒事件，零轮询 CPU 占用、关闭瞬时退出绝不挂起！）；
>    - 内置防抖去重（同一文件短时间内连续多次写盘自动合并为 1 条 `Modified` 事件），多消费者独立游标读取（零 `Delegate`）；
>    - 打通端到端真机自动热重载闭环：修改磁盘上的 `.masset` / `.lua` 文件 → `FileWatch` 捕获变更事件 → 自动触发 `Asset->ReloadAssetAsync` 与 `Script->ReloadModule`！

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**（与 `build/redline_b3_after.sha256` 逐文件校验 0 差异）；
2. **零三方依赖、零 `Delegate`、零 `Kind`、零跨插件 `.lib` 导入**：
   - `Plugins/Common/Transaction/`：`INTERFACE_DEPS Reflect.Interfaces Archive.Interfaces`，`PRIVATE_DEPS Log.Interfaces`；`dumpbin /DEPENDENTS Transaction.dll` 仅 `MahoCore.dll + CRT + KERNEL32.dll`；
   - `Plugins/Common/FileWatch/`：`PRIVATE_DEPS Paths.Interfaces Log.Interfaces`；`Public/FileWatch/IFileWatch.h` **绝对零 `<Windows.h>`**！`dumpbin /DEPENDENTS FileWatch.dll` 仅 `MahoCore.dll + CRT + KERNEL32.dll`；
3. **关键防挂起与防卡死要求**：
   - `FileWatch` 后台线程必须使用 `OVERLAPPED` + 手动重置 `StopEvent` + `WaitForMultipleObjects` + `CancelIoEx`，确保 `Unwatch` / `Shutdown` 在 **< 20 ms** 内必返回，绝不在退出时阻塞挂起！
   - 任何 PowerShell 运行测试命令务必给单次运行设置超时保护（如 30 秒），绝不启动无 `--frames=N` 的窗口进程导致挂起；
   - 配置与构建务必且**只用**预设 `build/runtime` 和 `build/editor`（绝不要在 `build` 根目录直接跑 `cmake ..`！）。
4. 全 5 矩阵（`runtime` D/R/S + `editor` D/R）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Plugins/Common/Transaction/CMakeLists.txt`
2. `Plugins/Common/Transaction/Public/Transaction/ITransaction.h`
3. `Plugins/Common/Transaction/Private/TransactionModule.cpp`
4. `Plugins/Common/FileWatch/CMakeLists.txt`
5. `Plugins/Common/FileWatch/Public/FileWatch/IFileWatch.h`
6. `Plugins/Common/FileWatch/Private/FileWatchModule.cpp`

### 修改文件
1. `Plugins/Common/CMakeLists.txt`：追加 `add_subdirectory(Transaction)` 与 `add_subdirectory(FileWatch)`
2. `Samples/Sandbox/CMakeLists.txt` & `Private/Main.cpp`：新增 `TestTransactionAndFileWatchPlugin()` 完整单测（见第 3 节）
3. `Samples/EditorApp/CMakeLists.txt` & `Private/Main.cpp`：启动模块加入 `"Transaction"`、`"FileWatch"`（29 插件乱序安装），同步预期安装模块计数断言；验证 `Transaction` 与 `FileWatch` 在完整编辑器下启动/运行/卸载零冲突
4. `Samples/Scene3DDemo/CMakeLists.txt` & `Private/Main.cpp`：启动模块加入 `"Transaction"`、`"FileWatch"`（21 插件乱序安装），同步预期计数
5. `docs/M5_FOUNDATION_HANDOFF.md`（补录 **B4** 章节 + 新增 **B5** 章节 + B1–B5 五大底座总览收官表）与 `README.md` 更新。

---

## 2. 精确接口设计

### 2.1 `Plugins/Common/Transaction/Public/Transaction/ITransaction.h`

```cpp
struct FTransactionAction
{
	std::string             Description;
	TUniqueFunction<void()> DoFn;   ///< 执行/重做动作
	TUniqueFunction<void()> UndoFn; ///< 撤销动作
};

struct FTransactionSummary
{
	std::uint64_t Id = 0;
	std::string   Label;
	std::size_t   ActionCount = 0;
};

class ITransactionService
{
public:
	virtual ~ITransactionService() = default;

	/// @brief 开启一层事务（支持嵌套：只有最外层 Commit 才压入 Undo 栈并清空 Redo 栈）。
	virtual bool BeginTransaction(std::string_view Label) = 0;

	/// @brief 记录一个通用命令（默认在记录前已应用，或传 bExecuteNow = true 立即执行 DoFn）。
	virtual bool RecordAction(FTransactionAction Action, bool bExecuteNow = false) = 0;

	/// @brief 记录任意已反射对象的 Before/After 快照差量（由 Archive 序列化为 Binary 字节，
	///        Undo 还原 Before，Redo 还原 After；若 Before == After 自动忽略无变化！）。
	virtual bool RecordReflectedChangeRaw(void* TargetObject, const void* TypeId,
		std::span<const std::byte> BeforeBinary, std::span<const std::byte> AfterBinary,
		std::string_view FieldHint = {}) = 0;

	/// @brief 提交当前层事务；若最外层且至少含 1 条动作则入栈返回 true，空事务安全丢弃。
	virtual bool CommitTransaction() = 0;

	/// @brief 取消当前事务并立即按逆序回滚本事务内已记录的全部动作！
	virtual bool CancelTransaction() = 0;

	[[nodiscard]] virtual bool IsInTransaction() const noexcept = 0;
	[[nodiscard]] virtual std::uint32_t GetNestingDepth() const noexcept = 0;

	virtual bool Undo() = 0;
	virtual bool Redo() = 0;

	[[nodiscard]] virtual bool        CanUndo() const noexcept = 0;
	[[nodiscard]] virtual bool        CanRedo() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetUndoCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetRedoCount() const noexcept = 0;

	virtual void SetMaxHistory(std::size_t MaxDepth) = 0;
	[[nodiscard]] virtual std::size_t GetMaxHistory() const noexcept = 0;
	virtual void ClearHistory() = 0;

	[[nodiscard]] virtual std::vector<FTransactionSummary> ListUndoStack() const = 0;
	[[nodiscard]] virtual std::vector<FTransactionSummary> ListRedoStack() const = 0;

	/// @brief 导出人类与 AI 可直接审计的 JSON 事务历史摘要。
	[[nodiscard]] virtual std::string ExportHistoryJson() const = 0;

	// ── C++20 模板糖：一行捕获反射对象事务（与 Reflect + Archive 联动）──
	template <typename T>
	bool CaptureReflectedBefore(const T& Object, std::vector<std::byte>& OutBefore) const;

	template <typename T>
	bool RecordReflectedChange(T& Object, std::span<const std::byte> BeforeBinary,
		std::string_view FieldHint = {});
};

/// @brief RAII 事务作用域守卫：作用域内未显式 Commit() 则析构时自动 CancelTransaction() 回滚！
class FScopedTransaction
{
public:
	explicit FScopedTransaction(ITransactionService* InService, std::string_view Label);
	~FScopedTransaction();
	bool Commit();
	void Cancel();
private:
	ITransactionService* Service = nullptr;
	bool                 bActive = false;
};
```

### 2.2 `Plugins/Common/FileWatch/Public/FileWatch/IFileWatch.h`

```cpp
enum class EFileWatchEventType : std::uint8_t
{
	Added    = 0,
	Modified = 1,
	Removed  = 2,
	Renamed  = 3,
};

struct FFileWatchHandle
{
	std::uint64_t Id = 0;
	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FFileWatchHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FFileWatchHandle&) const noexcept = default;
};

struct FFileWatchEvent
{
	std::uint64_t       Sequence = 0; ///< 全局单调递增序号
	FFileWatchHandle    WatchHandle{};
	EFileWatchEventType Type = EFileWatchEventType::Modified;
	std::string         Path;         ///< UTF-8 规范化绝对路径（统一 '/' 分隔）
	std::string         OldPath;      ///< 仅 Renamed 时有效
};

class IFileWatchService
{
public:
	virtual ~IFileWatchService() = default;

	/// @brief 开始监听目录（支持含中文 UTF-8 路径；DebounceMs 合并短时间连写，默认 30ms）。
	virtual FFileWatchHandle WatchDirectory(std::string_view VirtualOrPhysicalDir,
		bool bRecursive = true, std::uint32_t DebounceMs = 30) = 0;

	virtual bool Unwatch(FFileWatchHandle Handle) = 0;
	virtual void UnwatchAll() = 0;
	[[nodiscard]] virtual std::size_t GetWatchCount() const noexcept = 0;

	/// @brief 多消费者独立游标读取变更事件（零 Delegate，互不窃取）。
	virtual void ReadEvents(std::uint64_t& InOutCursor, std::vector<FFileWatchEvent>& OutEvents) const = 0;
};
```

---

## 3. 验收清单（全部本机实测）

1. **`MahoSandbox` 新增 `TestTransactionAndFileWatchPlugin()`（5 矩阵全绿）**：
   - **`Transaction` 验收**：
     - 通用命令多步 `Do / Undo / Redo` + 新事务自动清空 Redo 栈 + `SetMaxHistory(3)` 上限裁剪；
     - 嵌套事务合并（外层 + 内层合并为 1 条 Undo）+ `FScopedTransaction` 未 `Commit` 离开作用域自动 `CancelTransaction()` 逆序回滚！
     - **与 `Reflect + Archive` 联动**：对已反射的 `FTransformComponent`（或测试结构体）修改 Position/Scale，通过 `CaptureReflectedBefore` + `RecordReflectedChange` 记录，多步 `Undo()` / `Redo()` 精确恢复每一字段，且无变化修改自动忽略，`ExportHistoryJson()` 输出合法非空 JSON；
   - **`FileWatch` + 自动热重载端到端闭环验收**：
     - 监听含中文路径的临时目录 `Saved/SandboxTest/<non-ascii>/WatchTest`；
     - 写出 1 个 `.lua` 脚本 + 1 个 `.masset` 资产 → 断言 `FileWatch->ReadEvents` 双独立游标都捕获到 `Added` 事件；
     - 在磁盘原地覆盖修改 `.lua` 返回值（`100 → 200`）与 `.masset` 载荷 → 轮询（上限 3 秒）`FileWatch->ReadEvents` 捕获 `Modified` 事件 → 按捕获到的路径自动调用 **`Script->ReloadModule(...)`** 与 **`Asset->ReloadAssetAsync(...)`** → 断言 Lua 脚本返回值立刻变成 `200`、资产载荷更新且收到 `Reloaded` 事件！
     - 删除测试文件捕获 `Removed` 事件 → `UnwatchAll()` 瞬时退出（< 200 ms）并清理临时目录！
2. **全 5 构建矩阵**（只用 `cmake --preset runtime` / `editor` 与 `cmake --build build/{runtime,editor}`，**0 Error / 0 Warning**）；
3. **全量真机回归（全部 0 Failures / 0 Validation Error / 0 Validation Warning）**：
   - `MahoSandbox`（×5）
   - `MahoEditorApp`（Desktop + Mobile + Release + Headless 全开关）
   - `MahoScene3DDemo`（Desktop + Mobile + Shipping）
   - `MahoRHIDemo`（Desktop + Mobile）& `MahoWindowDemo`
4. **PE 导入表与红线核查**：
   - `Transaction.dll` 与 `FileWatch.dll` 均仅 `MahoCore.dll + CRT + KERNEL32.dll`；
   - `Engine/Core/` 与 `Engine/Runtime/` 45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异；
   - `build/runtime/bin` 零 `*Editor*` / `*Assimp*`；
5. 更新 `docs/M5_FOUNDATION_HANDOFF.md`（补全 B4 + 新增 B5 + 五大底座收官总结）与 `README.md`，清理所有临时日志。
