# Maho — 架构底座 B3 执行文档（确定性内存底座：`Engine/Core/Memory` + 全 DLL 统一 `operator new` 接管 + `FFrameArena` / `FPoolAllocator`）

> **目标**：在 `Engine/Core` 建立工业级双层内存分配体系：
> 1. **底层全局统一分配器 `FMemory`（`MahoCore.dll` 导出唯一真源）**：可插拔 `IMalloc` 后端 + 线程本地 `FScopedMemoryTag` 作用域记账 + 原子分 Tag 实时字节/峰值/分配计数统计（Shipping 零统计开销）+ 经由 `cmake/MahoPlugin.cmake` 给**全进程所有自研 DLL 与 EXE 统一注入 `GlobalNewOverride.cpp`**，彻底消除 Windows 多 DLL 跨边界 `new/delete` 堆错配风险；
> 2. **上层专用策略分配器**：
>    - **`FFrameArena`**（零碎片、每帧 O(1) 归零线性分配器，支持多区块扩展与任意对齐）+ **`TFrameAllocator<T>`**（标准 C++ STL 分配器适配器，可直接配 `std::vector<T, TFrameAllocator<T>>`）；
>    - **`FPoolAllocator`**（定长对象 O(1) 无碎片自由链表对象池，支持安全归还与代次/越界自检）。

---

## 0. 必须死守的架构红线

1. **`Engine/Core` 依然绝对零第三方依赖、零应用层概念**（只用标准 C++20 + OS `_aligned_malloc/_aligned_free` 或 `std::aligned_alloc`）；`Engine/Runtime` 保持只依赖 `MahoCore`；
2. **Windows 多 DLL 全局 `operator new` 绝对安全规则（最核心防雷点！）**：
   - `MahoCore.dll` 导出 `FMemory::Malloc(Size, Alignment)` / `FMemory::Free(Ptr)` / `FMemory::Realloc(Ptr, NewSize, Alignment)` 等 C++ 接口；
   - **绝对安全实现要点**：
     - 为了兼容 `operator delete(void*)`（无 size、无 alignment 参数的普通释放）与 `operator delete(void*, std::align_val_t)`（带对齐参数的释放）以及 `FMemory::Free(void*)`，**`FMemory` 底层必须统一用自带定长头部（Header）的对齐分配布局**！
       - 例如：任何分配都申请 `Extra = Alignment + sizeof(FAllocHeader)` 字节，在返回的用户对齐指针 `UserPtr` 正前方 `sizeof(FAllocHeader)` 处存放 `FAllocHeader { std::uint64_t Magic; void* RawBlock; std::size_t RequestedSize; std::uint32_t Alignment; EMemoryTag Tag; }`；
       - 这样 `FMemory::Free(UserPtr)` **无需调用方记住大小、对齐或 Tag**，直接回读 `UserPtr - sizeof(FAllocHeader)` 即可验证 `Magic`、精准扣减当初分配时的 `Tag` 字节数、并把 `RawBlock` 交还给后端 `IMalloc`！
       - **额外巨坑防线 — 静态初始化/销毁顺序**：`FMemory` 的默认后端实例和统计表必须在第一次 `FMemory::Malloc` 调用时就已经合法（使用函数内 `static` 永不析构/零依赖静态构造的 POD 数组 + `std::atomic`，绝不在 `FMemory::Malloc` 内部再用 `new` 导致无限递归！）；
       - **特别注意 `MahoCore.dll` 自身 + 全部 `maho_add_plugin()` DLL + 全部 `Samples` EXE**：
         - `MahoCore` 本身 + 每一个 `maho_add_plugin()` 创建的 SHARED 目标 + 每一个 Sample EXE（通过一个极简的 CMake helper `maho_enable_global_new(<target>)` 或 `maho_add_plugin` 自动附加，**但跳过 STATIC 库防止重复符号 LNK2005！**）都编译同一个 `Engine/Core/Private/Memory/GlobalNewOverride.cpp`；
         - **务必检查 `AssimpImporter.dll` 和 `Render.dll`**：`Render.dll` 静态链接了外部预编译的 `shaderc_combined(d).lib`、`AssimpImporter.dll` 静态链接了 `assimp.lib`。因为它们都使用 MSVC 动态 CRT (`/MD`/`/MDd`)，在同一个 DLL 模块内重载 `operator new/delete` 后，静态链接进该 DLL 的代码也会统一走该 DLL 的 `operator new/delete`（全部路由到 `MahoCore` 的 `FMemory`），只要**全进程所有自研 DLL 和 EXE 都统一覆写**，就不会出现一侧走 CRT 堆、另一侧走 `FMemory` 堆的跨界错配！
         - 必须特别处理一个细节：**`shaderc_combined.lib` 或系统 CRT 内部可能用 `malloc` 分配并用 `free` 释放，或者通过 `operator new` 分配并通过 `operator delete` 释放；绝不 hook C 的 `malloc/free`，只重载 C++ 的 `operator new / new[] / delete / delete[]`（含 `nothrow`、sized delete、C++17 `std::align_val_t` 全套标准签名）**！
         - 并且在 `GlobalNewOverride.cpp` 中，**确保 `operator new(0)` 返回非空合法地址（分配 1 字节）**、`operator delete(nullptr)` 安全 no-op、**`operator new` 失败时（非 `nothrow` 版）抛 `std::bad_alloc`（满足 C++ 标准契约）**！
3. **PE 导入表与红线**：所有 DLL 依然零跨插件 `.lib` 导入；`build/runtime/bin` 下零 `*Editor*` / `*Assimp*`；类别命名用 **`Type`** 绝不用 `Kind`；
4. **全 5 构建矩阵**（`runtime` D/R/S + `editor` D/R）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**，且**全量 40+ 次真机运行无任何堆损坏 / 退出崩溃（特别重点实测 `MahoEditorApp` 含 `AssimpImporter` + `Render(shaderc)` + `LuaScript` + `UIFeature` 完整跑完并正常退出的场景！）**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Engine/Core/Public/Core/Memory/Memory.h`（`EMemoryTag`、`FMemoryTagStats`、`FMemorySnapshot`、`IMalloc`、`FMemory`、`FScopedMemoryTag`、`MAHO_MEMORY_SCOPE`）
2. `Engine/Core/Public/Core/Memory/FrameArena.h`（`FFrameArena` + STL 适配器 `TFrameAllocator<T>`）
3. `Engine/Core/Public/Core/Memory/PoolAllocator.h`（`FPoolAllocator` + 强类型包装 `TPoolAllocator<T>`）
4. `Engine/Core/Private/Memory/Memory.cpp`（`FMemory` 唯一真源实现、默认 OS 后端、原子分 Tag 统计与快照、可插拔 `SetAllocator` 安全切换）
5. `Engine/Core/Private/Memory/FrameArena.cpp`
6. `Engine/Core/Private/Memory/PoolAllocator.cpp`
7. `Engine/Core/Private/Memory/GlobalNewOverride.cpp`（标准 C++17/20 全套 `operator new / delete` 转发桩，自动编入每个自研 DLL 和 EXE）

### 修改文件
1. `Engine/Core/Public/Core/MahoCore.h`：包含 `<Core/Memory/Memory.h>`、`<Core/Memory/FrameArena.h>`、`<Core/Memory/PoolAllocator.h>`
2. `Engine/Core/CMakeLists.txt`：加入上述头文件与源文件（含 `GlobalNewOverride.cpp`）
3. `cmake/MahoPlugin.cmake`：
   - 新增 helper `maho_attach_global_new(<target>)`（把 `${CMAKE_SOURCE_DIR}/Engine/Core/Private/Memory/GlobalNewOverride.cpp` 加进目标 `PRIVATE` 源文件）；
   - 在 `maho_add_plugin()` 中对所有非 `STATIC` 目标自动附加 `GlobalNewOverride.cpp`（支持 `NO_GLOBAL_NEW` 可选豁免开关，默认全部开启！）；
4. `Samples/{Sandbox,WindowDemo,RHIDemo,Scene3DDemo,EditorApp}/CMakeLists.txt`：对每个 EXE 调用 `maho_attach_global_new(<ExeTarget>)`，确保所有自研 DLL 和 EXE 100% 统一走 `MahoCore` 的 `FMemory`！
5. `Engine/Runtime/Public/Runtime/EngineRuntime.h` & `Private/EngineRuntime.cpp`：在 `FEngineRuntime` 上挂接每帧自动 `Reset()` 的 `FFrameArena`（`GetFrameArena()`），让每一帧开始时 O(1) 归零！
6. `Samples/Sandbox/Private/Main.cpp`：新增 `TestMemoryFoundation()` 完整单测（覆盖 `FMemory::Malloc/Realloc/Free` 多对齐、全局 `operator new/delete` 跨 DLL 真实路由到 `FMemory`、`FScopedMemoryTag` 嵌套记账与峰值统计、自定义 `IMalloc` 后端热切换验证、`FFrameArena` + `TFrameAllocator<T>` 配 `std::vector` 零堆分配 + 帧末 `Reset()`、`FPoolAllocator` / `TPoolAllocator<T>` 高频分配归还复用与零碎片、多线程并发 `new/delete` 压测！）
7. `docs/M5_FOUNDATION_HANDOFF.md` & `README.md`：追加 B3 交付明细与内存架构说明。

---

## 2. 精确 API 设计要点

### 2.1 `Core/Memory/Memory.h`

```cpp
enum class EMemoryTag : std::uint8_t
{
	Untagged = 0,
	Core,
	Runtime,
	ECS,
	Asset,
	Render,
	RHI,
	UI,
	Script,
	VFS,
	Reflect,
	Archive,
	Editor,
	FrameArena,
	Pool,
	Count
};

struct FMemoryTagStats
{
	std::uint64_t CurrentBytes = 0;
	std::uint64_t PeakBytes    = 0;
	std::uint64_t AllocCount   = 0;
	std::uint64_t FreeCount    = 0;
};

struct FMemorySnapshot
{
	std::array<FMemoryTagStats, static_cast<std::size_t>(EMemoryTag::Count)> Tags{};
	std::uint64_t TotalCurrentBytes = 0;
	std::uint64_t TotalPeakBytes    = 0;
	std::uint64_t TotalAllocCount   = 0;
	std::uint64_t TotalFreeCount    = 0;
};

class IMalloc
{
public:
	virtual ~IMalloc() = default;
	[[nodiscard]] virtual void* Malloc(std::size_t Size, std::size_t Alignment) noexcept = 0;
	virtual void                Free(void* Ptr) noexcept = 0;
	[[nodiscard]] virtual const char* GetName() const noexcept = 0;
};

class MAHO_MAHOCORE_API FMemory
{
public:
	static constexpr std::size_t KDefaultAlignment = 16;

	[[nodiscard]] static void* Malloc(std::size_t Size, std::size_t Alignment = KDefaultAlignment) noexcept;
	[[nodiscard]] static void* Realloc(void* Ptr, std::size_t NewSize, std::size_t Alignment = KDefaultAlignment) noexcept;
	static void                Free(void* Ptr) noexcept;

	/// @brief 查询某个由 FMemory 分配的指针当初请求的字节数（0 表示 nullptr 或未知）。
	[[nodiscard]] static std::size_t GetAllocSize(const void* Ptr) noexcept;

	/// @brief 线程本地当前记账 Tag（由 FScopedMemoryTag 推入/弹出）。
	[[nodiscard]] static EMemoryTag GetCurrentTag() noexcept;
	static EMemoryTag               SetCurrentTag(EMemoryTag Tag) noexcept;

	/// @brief 实时内存统计快照（Debug/Release 精确统计；Shipping 返回零以消除热路径原子开销，或保持极轻原子计数并在文档注明）。
	[[nodiscard]] static FMemorySnapshot CaptureSnapshot() noexcept;
	[[nodiscard]] static const char*     GetTagName(EMemoryTag Tag) noexcept;

	/// @brief 替换底层后端（需在无活跃跨后端指针或测试隔离期使用，每个分配头自带后端指针 `OwnerMalloc`，
	///        这样即使运行期切换了后端，旧指针 Free 时仍自动归还给当初分配它的 OwnerMalloc，彻底无崩溃！）。
	static IMalloc* SetAllocator(IMalloc* NewAllocator) noexcept;
	[[nodiscard]] static IMalloc* GetAllocator() noexcept;
};

class FScopedMemoryTag
{
public:
	explicit FScopedMemoryTag(EMemoryTag Tag) noexcept : Previous(FMemory::SetCurrentTag(Tag)) {}
	~FScopedMemoryTag() noexcept { (void)FMemory::SetCurrentTag(Previous); }
	FScopedMemoryTag(const FScopedMemoryTag&) = delete;
	FScopedMemoryTag& operator=(const FScopedMemoryTag&) = delete;
private:
	EMemoryTag Previous;
};

#define MAHO_MEMORY_SCOPE(Tag) ::Maho::FScopedMemoryTag MAHO_CONCAT_IMPL(_MahoMemTag_, __LINE__)(Tag)
```

> **亮点设计 — `FAllocHeader` 存 `IMalloc* Owner`**：
> 只要分配头里记录了 `IMalloc* Owner`（8 字节），哪怕在运行期通过 `FMemory::SetAllocator(&CustomMalloc)` 临时切换了自定义后端，之前已分配的对象在之后任意时刻被 `delete` 时，都会精准归还给当初分配它的 `Owner->Free(RawBlock)`，**零跨后端错释放风险**！

### 2.2 `Core/Memory/FrameArena.h`（帧线性分配器 + STL 适配器）
- 内部维护链表式页块（默认页大小 256 KB，超大单次分配自动开大页），底块全部经 `FMemory::Malloc(..., EMemoryTag::FrameArena)` 申请；
- `Allocate(Size, Alignment)`：页内 O(1) 对齐前移指针，零锁（单线程帧用）或清晰标注调用方拥有；
- `Reset()`：**O(1) 将偏移指针归零并复用已申请页块（不还给 OS，下一帧 0 次系统分配！）**；`ReleaseAll()` 真正归还全部页块；
- 提供统计：`GetBytesUsed()`、`GetBytesCapacity()`、`GetPageCount()`、`GetAllocationCount()`；
- 提供 **`TFrameAllocator<T>`** 完整标准 C++20 Allocator（`allocate` / `deallocate` no-op / `rebind` / `operator==`），让 `std::vector<int, TFrameAllocator<int>>` 直接在 Arena 上零堆开销工作！

### 2.3 `Core/Memory/PoolAllocator.h`（定长 O(1) 对象池）
- 构造参数 `(std::size_t BlockSize, std::size_t BlockAlignment = 16, std::size_t BlocksPerChunk = 256)`；
- `Allocate()` / `Free(void*)` 均为 O(1) 侵入式自由链表操作，按 Chunk 扩容（全走 `FMemory::Malloc` + `EMemoryTag::Pool`）；
- `GetActiveCount()`、`GetCapacity()`、`GetChunkCount()`、`Reset()`、`ReleaseAll()`；
- 强类型封装 `TPoolAllocator<T>` 提供 `Create(Args&&...) -> T*` 与 `Destroy(T*)`。

---

## 3. 验收清单（全部本机实测）

1. **`MahoSandbox` 新增 `TestMemoryFoundation()`（5 矩阵全绿）**：
   - `FMemory::Malloc / Realloc / Free` 多对齐（16 / 64 / 256 B）与内容保留断言；
   - **全进程全局 `operator new / delete` 真接管证明**：在 `MAHO_MEMORY_SCOPE(EMemoryTag::Asset)` 内做普通 `new`、`std::vector<int>` 扩容、`std::make_unique`、`alignas(64)` 对齐 `new`，硬断言 `FMemory::CaptureSnapshot().Tags[Asset].AllocCount` 与 `CurrentBytes` 真实增长，作用域内释放后 `CurrentBytes` 精确回落到 0（Debug/Release；Shipping 下验证不崩且功能完全正常）！
   - **跨 DLL 堆安全硬验证**：在 `SandboxPlugin.dll` 或 `VFS.dll` 内部创建的对象/容器与 EXE 侧互相释放，0 堆损坏；
   - **自定义 `IMalloc` 后端热切换测试**：切到计数的 `FTestCountingMalloc` → 普通 `new` 触发自定义后端计数增长 → 切回默认后端 → 释放切换前和切换期分配的所有对象，全部精准归还给各自 `Owner`、零崩溃！
   - **`FFrameArena` + `TFrameAllocator<T>`**：在 `std::vector<std::uint64_t, TFrameAllocator<std::uint64_t>>` 里写入 10,000 个元素 → 校验内容、对齐、`GetBytesUsed()` → `Reset()` 后复跑一帧断言 `GetPageCount()` 不再增长（稳态零 OS 分配！）；
   - **`FPoolAllocator` / `TPoolAllocator<T>`**：分配 1,000 个对象 → 间隔释放一半 → 再分配 500 个对象断言 `GetChunkCount()` 不增长（100% 复用自由链表）→ 全部销毁后 `GetActiveCount() == 0`；
   - **8 线程并发 `new/delete` 压测**：8 线程各做 5,000 次混合尺寸/对齐 `new/delete` + Tag 切换，0 竞态、0 崩溃、结束后净字节增量归零！
2. **全 5 构建矩阵重新 configure + 全量 `--clean-first` 编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
3. **全量真机压力与回归（证明全进程所有 DLL + 三方静态库 shaderc / assimp / imgui / lua / stb 在全局 `operator new` 接管下 100% 稳如磐石！）**：
   - `MahoSandbox`（×5）
   - `MahoEditorApp`（Desktop + Mobile + Release + Headless 全开关 + `Scripts/DragResizeStress.ps1` 1800 帧）
   - `MahoScene3DDemo`（Desktop + Mobile + Shipping）
   - `MahoRHIDemo` & `MahoWindowDemo`
   - 全部 **0 Failures / 0 Validation Error / 0 Validation Warning / 退出码 0（零关闭期堆异常！）**；
4. **PE 导入表核查**：`MahoCore.dll`、`MahoRuntime.dll` 及各插件均零非法依赖；`build/runtime/bin` 零 `*Editor*` / `*Assimp*`；
5. 更新 `docs/M5_FOUNDATION_HANDOFF.md`（追加 B3 章节）与 `README.md`，刷新 `Engine/` 基线并清理临时日志。
