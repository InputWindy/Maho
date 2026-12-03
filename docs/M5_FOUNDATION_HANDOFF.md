# Maho — M5 底座建设总账（B1 → B5）

> **本文件是 M5「底座建设」的唯一交付入口。** 每个 B 步骤落地后在这里追加一节，
> 记录**接口契约、实现要点、真机验收数据、踩坑记录**四件事；未落地的步骤只列计划位，不写结论。
>
> | 步骤 | 主题 | 状态 |
> | --- | --- | --- |
> | **B1** | 虚拟文件系统 `Plugins/Common/VFS` + `.mpak` 挂载 + `Asset` / `LuaScript` / `Config` 收口 | ✅ 已交付（见 §1–§9） |
> | **B2** | 轻量反射 `Plugins/Common/Reflect` + 版本化双后端序列化 `Plugins/Common/Archive` | ✅ 已交付（见 §10–§18） |
> | **B3** | 确定性内存底座 `Engine/Core/Memory`（`FMemory` + `FFrameArena` + `FPoolAllocator`）+ 全进程 `operator new` 接管 | ✅ 已交付（见 §19–§29） |
> | **B4** | RHI/Render 工业上限补完：可释放几何句柄池 + Compute / SSBO / StorageImage + GPU Timestamp 剖析 | ✅ 已交付（见 §30–§38） |
> | **B5** | 事务撤销框架 `Plugins/Common/Transaction` + 目录文件监视器 `Plugins/Common/FileWatch`（**M5 底座收官**） | ✅ **本次交付（见 §39–§48）** |
>
> 执行文档：[docs/B1_VFS_PLAN.md](B1_VFS_PLAN.md)、[docs/B2_REFLECT_ARCHIVE_PLAN.md](B2_REFLECT_ARCHIVE_PLAN.md)、
> [docs/B3_MEMORY_ALLOCATOR_PLAN.md](B3_MEMORY_ALLOCATOR_PLAN.md)、[docs/B4_RHI_RENDER_CEILING_PLAN.md](B4_RHI_RENDER_CEILING_PLAN.md)、
> [docs/B5_TRANSACTION_FILEWATCH_PLAN.md](B5_TRANSACTION_FILEWATCH_PLAN.md)。
> **B1–B5 五大底座收官总览见 §48**；上一个里程碑的总账：[docs/M4_HANDOFF.md](M4_HANDOFF.md)。

---

## 0. TL;DR — B1 一句话结论

**新增 `VFS.dll`（`Plugins/Common/VFS`）作为纯机制的虚拟文件系统：一张「高 `Priority` 优先、同优先级后挂载优先」的挂载表，接 `Physical` / `Memory` / `.mpak` / 外部 `Custom` 四种后端，路径穿越在进入任何后端之前就被拒绝，`.mpak` 每次全量读取都做 FNV-1a64 完整性校验；`Asset` / `LuaScript` / `Config` 只在「路径以 `/` 开头 **且** 运行期探测到 `GetVFS() != nullptr`」时改走 VFS，其余 100% 沿用原有物理路径行为。**

真机结果：**5 构建矩阵 0 Error / 0 Warning**，**35 次可执行文件运行全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning**，四个插件 DLL 的 `dumpbin /DEPENDENTS` **只有 `MahoCore.dll + CRT + KERNEL32.dll`**，`Engine/Core` + `Engine/Runtime` **38 个文件 SHA256 零差异**。

---

## 1. 新增 / 修改的文件

### 1.1 新增

| 文件 | 作用 |
| --- | --- |
| `Plugins/Common/VFS/CMakeLists.txt` | `maho_add_plugin(NAME VFS TYPE Runtime)`，`PRIVATE_DEPS Paths.Interfaces Log.Interfaces`（都只是 include 路径，零 `.lib`） |
| `Plugins/Common/VFS/Public/VFS/IVFS.h` | **全部公开契约**：`EVFSMountType` / `FVFSMountHandle` / `FVFSFileInfo` / `FVFSPakEntryInput` / `IVFSBackend` / `IVirtualFileSystem` / `GetVFS()`。只 include `<Core/Module/ServiceRegistry.h>` + 7 个 std 头；**零 `Windows.h`、零三方、零 `Delegate`、零 `Kind`** |
| `Plugins/Common/VFS/Private/PakFormat.h` | `.mpak` v1 的**字节层**：路径规范化（`..` 拒绝）、FNV-1a64、头部 / TOC 解析、镜像构建。私有头，不进 `Public/`，所以归档格式是构建细节而不是第二个公开 ABI |
| `Plugins/Common/VFS/Private/VFSModule.cpp` | 三大内置后端（`FPhysicalBackend` / `FMemoryBackend` / `FPakBackend`）+ 挂载表 + 路由 + 合并去重枚举 + `BuildPakFile/Bytes` |

### 1.2 修改

| 文件 | 改动 |
| --- | --- |
| `Plugins/Common/CMakeLists.txt` | 追加 `add_subdirectory(VFS)` |
| `Plugins/Asset/CMakeLists.txt` + `Private/AssetModule.cpp` | `PRIVATE_DEPS VFS.Interfaces`；`'/'` 开头且 VFS 在装时 `ImportRawAsync` / `ExportBytesAsync` / `RegisterAssetRaw` / `FindByPath` / `ReloadAssetAsync` / `ScanContentRoot` 走 VFS |
| `Plugins/LuaScript/CMakeLists.txt` + `Private/LuaScriptModule.cpp` | `PRIVATE_DEPS VFS.Interfaces`；`ExecuteFile` / `LoadModule` / `ReloadModule` 经 `ReadScriptSource` 走 `ReadTextFile` |
| `Plugins/Common/Config/CMakeLists.txt` + `Private/ConfigModule.cpp` | `PRIVATE_DEPS VFS.Interfaces`；`LoadFile("/...")` 走 `ReadTextFile` |
| `Samples/Sandbox/CMakeLists.txt` + `Private/Main.cpp` | 新增 `TestVFSPlugin()`（**108 条断言**）+ `VFS.Interfaces` / `Config.Interfaces` |
| `Samples/Scene3DDemo/{CMakeLists.txt,Private/Main.cpp}` | `StartupModules` 加入 `"VFS"`（16 → **17** 个插件），断言与注释同步 |
| `Samples/EditorApp/{CMakeLists.txt,Private/Main.cpp}` | `StartupModules` 加入 `"VFS"`（24 → **25** 个插件），断言与注释同步 |
| `README.md` | 沙盒 checks 基线 `403 → 591`、目录树补 `Common/VFS`、新增 §11 |

---

## 2. `IVFS` 契约（`Public/VFS/IVFS.h`）

### 2.1 值类型

```cpp
enum class EVFSMountType : std::uint8_t { Physical = 0, Memory = 1, Pak = 2, Custom = 3 };

struct FVFSMountHandle { std::uint64_t Id = 0; /* IsValid() == Id != 0 */ };   // 0 = 无效，Id 永不复用
struct FVFSFileInfo   { std::string VirtualPath; std::uint64_t SizeBytes; bool bReadOnly;
                        EVFSMountType SourceType; std::int32_t Priority; };
struct FVFSPakEntryInput { std::string RelativePath; std::vector<std::byte> Bytes; };
```

`FVFSFileInfo::Priority` / `SourceType` 是**获胜挂载点**的元信息 —— 枚举去重后调用方仍能知道某个文件是「打包的」还是「散装的」。

### 2.2 `IVFSBackend`（可扩展点）

9 个纯虚函数，参数只有 `std::string_view` / `std::span<const std::byte>` / `std::vector<std::byte>`：
`GetBackendType` / `IsReadOnly` / `Exists` / `ReadFile` / `ReadFileRange` / `WriteFile` / `DeleteFile` / `GetFileSize` / `EnumerateFiles`。

契约三条（写进头文件注释，自定义后端可以依赖）：

1. 收到的 `RelativePath` **已经过模块层规范化**，不含 `..` / `.` / `:` / NUL，也**不含前导 `/`**；
2. `EnumerateFiles` 的 `RelativeDir` 为空串表示「挂载根」，`OutRelativePaths` 是**追加**语义；
3. 对象由挂载表以 `shared_ptr` 持有、可从任意线程调用 —— **实现必须自己线程安全**，且所属模块卸载前必须先 `Unmount`。

### 2.3 `IVirtualFileSystem`（`GetVFS()`）

- 挂载：`MountPhysical` / `MountMemory` / `MountPak` / `MountPakFromBytes` / `MountBackend` / `Unmount` / `UnmountAll` / `GetMountCount`；
- 读写枚举：`Exists` / `ReadFile` / `ReadFileRange` / `ReadTextFile` / `WriteFile` / `DeleteFile` / `GetFileInfo` / `EnumerateFiles`（全部 `const`，内部 `std::shared_mutex`）；
- 打包：`BuildPakFile` / `BuildPakBytes`。

**没有 `GetPaths()` 那样的「必备」语义**：`VFS` 是可选的，`GetVFS() == nullptr` 是合法状态（全部既有测试都跑在这个状态上）。

---

## 3. `.mpak` v1 格式

```text
[Header 32B]  Magic "MPAK" | Version u32 = 1 | Flags u32 = 0 | EntryCount u32 | TocOffset u64 | TocBytes u64
[Payload]     各条目原始字节，从偏移 32 起紧密排列（v1 不压缩）
[TOC]         重复 EntryCount 次：PathLen u32 + UTF-8 RelativePath
                                + DataOffset u64 + DataSize u64 + CompressionType u32(=0) + FNV1a64 u64
```

三个设计点，每个都对应一条验收：

| 设计 | 为什么 |
| --- | --- |
| **挂载只读 Header + TOC**，payload 留在文件里 | 挂一个 2 GB 的包不需要 2 GB 内存；`ReadFile` 按 `DataOffset` 精准 `seekg` |
| **每次全量读取都校验 FNV-1a64** | 篡改 1 字节 → `ReadFile` 直接 `false`，而不是把坏字节交给 codec「解出」垃圾。TOC 里 `DataOffset/DataSize` 同时被校验在文件范围内（损坏包在挂载期就被拒，`MountPak` 返回无效句柄） |
| **`ReadFileRange` 先 seek 再读**，且当区间恰好覆盖整个条目时**顺手校验** | `Asset::ScanContentRoot` 读 8 KB 头不会拉 4 MB 纹理；而「要全部内容」的调用方仍然拿到防篡改保证 |

路径在**构建期与挂载期各校验一次**：`BuildPakImage` 拒绝空 / 重复 / 带 `..` 的条目路径（并统一 `\` → `/`、去掉前导 `/`），`ParsePakToc` 再拒一次 —— 一个坏包不会因为「写的时候没问题」而在读的时候被信任。

---

## 4. 实现要点

### 4.1 挂载与优先级

挂载表是一个按 `(Priority desc, Sequence desc)` 稳定排序的 `std::vector`，**`Mounts[0]` 永远是最强提供者**，所以每次路由都只是从前往后找第一个命中者，没有 per-call 排序。

| 场景 | 行为 |
| --- | --- |
| 高 `Priority` 覆盖 | 补丁包挂 `Priority = 10` 到 `/Game`，读到补丁内容；`GetFileInfo` 报 `Priority = 10` |
| 同 `Priority` | **后挂载者优先**（`Sequence` 大的在前），Patch 叠 Patch 天然正确 |
| `Unmount` 高优先级 | 自动回落到低优先级，**不重载、不重建索引** |
| `WriteFile` | 命中**最高优先级的可写**挂载点；`Pak` 只读，于是写入落到下一层可写挂载（物理目录或 `Memory`） |
| `DeleteFile` | 命中最高优先级「确实有这个文件」且可写的挂载点 |
| `EnumerateFiles` | 遍历所有与目录有交集的挂载点，按优先级顺序 `insert` 进 `unordered_set`，**先到先得**，再按 `VirtualPath` 排序输出（可复现、可断言） |

### 4.2 路径穿越防护（三层）

1. `VFSDetail::SplitPathSegments` 拒绝任何 `.` / `..` 段、内嵌 NUL、含 `:` 的段（盘符与 Windows ADS）、超长路径 —— **在虚拟路径进入路由之前**；
2. 后端收到的是**规范化后的相对路径**（无前导 `/`、无 `..`），所以自定义后端即使天真地 `root / rel` 也逃不出去；
3. `FPhysicalBackend` 再验一次：解析出的候选路径的通用 UTF-8 形式必须以 `根目录 + '/'` 开头，否则返回空路径。

`"/Content/../secret.txt"`、`"/Content/Data/./hero.txt"`、`""`、`"/"` 全部返回 `false`，且**不会在挂载根之外创建任何文件**（测试对 `Delete`/`Write` 也各验一次）。

### 4.3 UTF-8 路径

所有物理路径一律 `std::filesystem::path(char8_t 区间)` 构造 + `u8string()` 读回，绝不走 `path(std::string)`（那会按 ANSI 代码页解释，非 ASCII 中文目录会直接解析失败）。验收里真的在 `Saved/VFSTest/<non-ascii>/Data/hero.txt` 上做了读 / 写 / 删 / 枚举。

### 4.4 线程安全

`std::shared_mutex` 只保护挂载表；每次调用先 `SnapshotMounts()`（把 `shared_ptr` 拷出来）**立刻放锁**，再做 IO。因此 `Unmount` 与在飞的 `ReadFile` 不会互相踩：后端对象由 `shared_ptr` 续命到本次调用结束。三个后端各自的内部状态（`Memory` 的 map、`Pak` 的 TOC）由自己的锁 / 不可变性保证。

---

## 5. `Asset` / `LuaScript` / `Config` 的收口规则（向后兼容矩阵）

三条模块**都不把 `"VFS"` 加进 `Dependencies`**，只在 `Private/` 里 `#include <VFS/IVFS.h>` 并 `PRIVATE_DEPS VFS.Interfaces`，运行期 `GetVFS()` 探测。

| 输入 | `VFS` 未安装 | `VFS` 已安装 |
| --- | --- | --- |
| `"Project/Textures/A.png"`（`IPaths` 别名） | `IPaths::Resolve` → 物理 | **完全一样**（不看 VFS） |
| `"C:\\abs\\file.masset"` | 物理 | **完全一样** |
| `"procedural://Checker"` | scheme 身份 | **完全一样**（`://` 排除在虚拟路径判定之外） |
| `"/Bundle/Assets/Group.masset"` | 物理回退（旧行为） | **VFS 路由** |
| 枚举 / `ScanContentRoot("/Bundle/Assets")` | 目录遍历 | **`VFS->EnumerateFiles` + `ReadFileRange(…, 0, 8192, …)`** |

### 5.1 `Asset`

- **身份**：虚拟路径的槽位 key 就是路径本身（VFS 已规范化），所以「按 guid 加载」与「按路径加载」指向同一个槽位 —— 不会为了同一个资产解出两份。
- **`ScanContentRoot("/...")`**：`EnumerateFiles(dir, recursive)` → 过滤 `.masset` → 每个文件**只读 8 KB 头** → `UnpackMassetHeader` → `UpsertRegistryEntry(Header, VirtualPath, RelativePath)`。**注册表里存的是虚拟路径**，于是 `RequestLoadAsync(Guid)` 直接把这个虚拟路径喂回 `ImportRawAsync`，从归档里读 payload —— **零解压、零临时目录**。
- **`ExportBytesAsync("/...")`**：走 `VFS->WriteFile`（最高优先级可写挂载，`Physical` 后端自己建父目录）。
- **`ReloadAssetAsync`**：槽位记住来源，虚拟路径就重新经 VFS 读 —— 热重载看到的是**当前挂载表**里的那一份（补丁包换掉后重载即生效）。

### 5.2 `LuaScript`

`ReadScriptSource()` 统一了两个分支：`'/'` 开头且 `GetVFS() != nullptr` → `ReadTextFile`；否则老的 `ResolvePath`（`ScriptsDirectory` 相对路径拼接）+ `ifstream`。`OutChunk` 在**失败时也赋值**，所以错误信息仍然带着路径。`ExecuteFile` / `LoadModule` / `ReloadModule` 三个动词共用它。

### 5.3 `Config`

`LoadFile` 用 `FilePath.u8string()` 判定首字符：`'/'` 且 VFS 在装 → `ReadTextFile` + `LoadText`；否则原样的 `ifstream` 分支。`LoadText` 复用同一个解析器，所以 INI 语义（`[Section]`、行内注释、`[ConsoleVariables]` 注入）一行没动。

---

## 6. 验收

### 6.1 `MahoSandbox::TestVFSPlugin()`（108 条断言）

| 组 | 覆盖 |
| --- | --- |
| ① `Physical`（含非 ASCII 中文路径） | 挂载 → `Exists` / `ReadFile` / `ReadTextFile` / `GetFileInfo`（size / `Physical` / `Priority 0` / 非只读）/ 递归枚举 / `WriteFile`（**真落盘**，父目录自动创建）/ `DeleteFile`（物理文件真的消失） |
| ② 路径穿越 | `"/Content/../secret.txt"`（目标**真实存在**，证明拒的是路径不是缺文件）、路径中段 `..`、穿越写、穿越删、`.` 段、空路径、`"/"`、以及「穿越写之后根目录外没有新文件」 |
| ③ `Memory` | 读写删枚举 + `GetFileInfo` 报 `Memory` + **磁盘上不存在对应文件**（零落盘） |
| ④ 优先级（Patch / Mod） | 同挂 `/Game`（base 0 / patch 10）→ 读到 patch；only-base 文件仍可见；枚举**去重成 1 条**且元信息是 patch 的（`Priority 10`、size 10）；`Unmount(patch)` → 回落 base + `Priority 0`；重复 `Unmount` 返回 `false` |
| ⑤ 同优先级 | 后挂载者胜；`WriteFile` 落在最上层；`Unmount` 后回落到先挂载者 |
| ⑥ `.mpak` | `BuildPakFile` 落盘 → `BuildPakBytes` 生成**同尺寸**镜像 → `MountPak` → 全量读 / `ReadFileRange(6,7) == "payload"` / 越界 range 拒绝 / `Pak` 只读拒写 / 枚举 2 条有序 → `MountPakFromBytes` 等价 → **篡改第 40 字节**后重挂：头部与 TOC 仍可解析（挂载成功），但该条目 `ReadFile` / 全长 `ReadFileRange` **都返回 false**，而**同包未受影响的条目照常读出** |
| ⑦ 外部 `IVFSBackend` | 沙盒自己实现 `FVFSProbeBackend`（`Custom`）→ 挂载 / 读 / 枚举（递归 2 条）/ 写回 / `GetFileInfo` 报 `Custom` / `Unmount` 后不可见 |
| ⑧ **跨插件闭环** | 一套 `Group → {LeafA, LeafB} → LeafA` 的**真 `.masset`**（由 Asset 自己的 exporter 写出，再用其字节入包）+ 一份 `.lua` + 一份 `.ini` 打进**同一个** `.mpak`，挂到 `/Bundle`：`Asset->ScanContentRoot("/Bundle/Assets") == 3` → 注册表里 Guid 指向 `/Bundle/Assets/Group.masset`（**在包内**）→ `RequestLoadAsync(GroupGuid)` → `WaitForAll()` → `Total 3 / Ready 3 / Failed 0 / bSucceeded` → Group 与传递依赖 LeafA 的 payload 字段都对 → `LuaScript->LoadModule("/Bundle/Scripts/actor.lua")` + `CallMethod`（含状态保持）→ `Config->LoadFile("/Bundle/Config/game.ini")` 并读回 `Name` / `Lives` / 一条存着虚拟路径的 `[Spawn] Prefab` → 物理 INI 仍走老路（回退验证）→ `ReleaseLoadRequest` 后 `GetAssetCount() == 0` |

其中「篡改 1 字节」用的是**真的把文件第 40 字节 `^ 0x5A` 写回磁盘**，再重新 `MountPak`。

### 6.2 全 5 矩阵（`cmake --preset runtime` / `cmake --preset editor` 显式重新 configure 后全量编译）

| 矩阵 | 结果 |
| --- | --- |
| `runtime` Debug | **0 Error / 0 Warning** |
| `runtime` Release | **0 Error / 0 Warning** |
| `runtime` Shipping | **0 Error / 0 Warning** |
| `editor` Debug | **0 Error / 0 Warning** |
| `editor` Release | **0 Error / 0 Warning** |

### 6.3 真机运行（35 次，全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning）

`runtime/bin/{Debug,Release,Shipping}`：

| 运行 | Debug | Release | Shipping |
| --- | --- | --- | --- |
| `MahoSandbox` | 591 / 0 | 591 / 0 | 590 / 0 |
| `MahoScene3DDemo --feature-level=desktop --frames=30 --test-hotreload --test-resize` | 148 / 0（val 0/0） | 148 / 0（0/0） | 147 / 0（0/0） |
| `MahoScene3DDemo --feature-level=mobile …`（同开关） | 148 / 0（0/0） | 148 / 0（0/0） | 147 / 0（0/0） |
| `MahoScene3DDemo --headless --feature-level=desktop …`（同开关） | 138 / 0（0/0） | 138 / 0（0/0） | 137 / 0（0/0） |
| `MahoRHIDemo --frames=30 --test-resize` | 46 / 0（0/0） | 46 / 0（0/0） | 45 / 0（0/0） |
| `MahoWindowDemo --cli-only` | 20 / 0 | 20 / 0 | 20 / 0 |
| `MahoWindowDemo --frames=10` | 26 / 0 | 26 / 0 | 26 / 0 |

`editor/bin/{Debug,Release}`（**全部 `validationErrors=0 validationWarnings=0`**）：

| 运行 | Debug | Release |
| --- | --- | --- |
| `MahoSandbox` | 591 / 0 | 591 / 0 |
| `MahoEditorApp --feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=…` | 279 / 0（traceEvents 434） | 279 / 0（434） |
| `MahoEditorApp --feature-level=mobile` + 同一组开关 | 259 / 0 | 259 / 0 |
| `MahoEditorApp --headless --feature-level=desktop --frames=40` + 同一组开关 + trace | 267 / 0（434） | 267 / 0（434） |
| `MahoEditorApp --headless --feature-level=mobile --frames=40` + 同一组开关 | 247 / 0 | 247 / 0 |
| `MahoEditorApp --frames=30`（无开关） | 134 / 0（Win32） | 129 / 0（headless） |
| `MahoWindowDemo --cli-only` | 20 / 0 | 20 / 0 |

`EditorApp` 的 4 个 `--dump-trace` 落盘 42 473 ~ 42 576 字节，`[FAIL] Chrome Trace JSON written` 一次未出现。

### 6.4 PE 导入表（`dumpbin /DEPENDENTS`，5 个配置逐个数）

四个 DLL 在**每一格**都只有 `MahoCore.dll` + CRT + `KERNEL32.dll`：

| DLL | Debug | Release / Shipping |
| --- | --- | --- |
| `VFS.dll` | `MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32` | `MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-{runtime,stdio,filesystem,heap,math,locale,string}-l1-1-0, KERNEL32` |
| `Asset.dll` | 同上 | 同上 |
| `LuaScript.dll` | 同上 | 同上（另含 `api-ms-win-crt-{time,environment,convert}`） |
| `Config.dll` | 同上 | 同上 |

零 `Paths.dll` / `Log.dll` / `VFS.dll`（对 `Asset` 而言）/ `MahoLua.lib` / `vulkan-1.dll`。

### 6.5 红线

| 检查 | 结果 |
| --- | --- |
| `Engine/Core` + `Engine/Runtime` SHA256 | **38 个文件，0 差异**（开工前与收工时各对 `Engine/Core` + `Engine/Runtime` 全量算一次 SHA256，逐文件比对全等；本轮改动的文件全部在 `Plugins/` / `Samples/` / `docs/` / `README.md`） |
| `build/runtime/bin` 里的 `*Editor*` / `*Assimp*` | **0 个**（`runtime` 预设仍在 configure 阶段跳过 5 个 Editor-only 插件） |
| `Public/VFS/IVFS.h` 依赖 | 只有 `<Core/Module/ServiceRegistry.h>` + `<cstddef> <cstdint> <memory> <span> <string> <string_view> <vector>` |

---

## 7. 踩坑记录（都是本轮真实发生、已修的）

### 7.1 「静默 0xC0000005」：探针 lambda 捕获了已析构的 `FTaskSystem`

第一版 `TestVFSPlugin` 为了满足 `FModuleManager::SetQuiescenceFence` 建了一个**临时作用域**：

```cpp
{   // ← 错
    Maho::FWorkerPool Pool(4);
    Maho::FTaskSystem System(Pool, 2);
    Modules.SetQuiescenceFence([&System]() { System.Wait(); });
}   // System/Pool 在这里就死了，fence 还攥着它的地址
```

`Uninstall` 时管理器调用 fence → 访问已析构对象 → `exception c0000005`，崩溃栈**全部落在 MahoCore**（`TaskSystem::Wait`），一行都没有出现在测试代码里，看上去像 VFS 自己的 bug。修法：`Pool` / `System` 提到函数作用域，和 `Modules` 同寿命，函数末尾显式 `System.Shutdown()`。

> 教训：**凡是「注册进去、稍后回调」的 lambda，捕获的东西必须比注册表活得久**。这条在引擎里同样成立（`RegisterNativeFunction`、`BlockOn` 的具名形式都是同一类）。

### 7.2 `--dump-trace=build\...json` 的路径是相对 **CWD** 的

在 `bin/Debug` 里跑 `MahoEditorApp --dump-trace=build\trace.json` 会让它去写 `bin/Debug/build/trace.json`（目录不存在）→ `[FAIL] Chrome Trace JSON written` **连带 15 条级联失败**（`checks=279 failures=16`）。这不是回归：从仓库根目录跑（README 的写法）就是 279 / 0。已按仓库根目录复跑 4 次全部通过。

### 7.3 `InstalledCount()` 会把「加了插件」变成红灯

`Scene3DDemo` 断言 `InstalledCount() == 16`、`EditorApp` 断言 `== 24`。把 `"VFS"` 加进 `StartupModules` 后两条立刻 `[FAIL]` —— 这是**测试的硬编码**，不是功能回归。已改成 17 / 25（并同步两条标签与文件头注释），因为这两个断言的本意是「本样本声明的插件一个不少地装上了」。

---

## 8. 复现命令

```powershell
cd Maho

# 1) 五格重新 configure + 编译
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping
cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 2) 沙盒（B1 的 108 条断言在这里）
.\build\runtime\bin\Debug\MahoSandbox.exe          # -> checks=591 failures=0
.\build\editor\bin\Debug\MahoSandbox.exe

# 3) 真机（逐格）
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=30 --test-resize
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only
.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace.json
.\build\editor\bin\Debug\MahoEditorApp.exe --headless --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace_headless.json

# 4) 边界
dumpbin /DEPENDENTS .\build\runtime\bin\Debug\VFS.dll      # 只应有 MahoCore + CRT + KERNEL32
Get-ChildItem .\build\runtime\bin -Recurse -File | Where-Object { $_.Name -match "Editor|Assimp" }   # 应为空
```

---

## 9. 给后续 B 步骤留下的接口约定

1. **新后端**：实现 `IVFSBackend`（9 个纯虚）→ `MountBackend`。**不要**改 `IVFS.h` 已有的函数签名 —— 消费者只链接 `VFS.Interfaces`，签名一变就是二进制不兼容。
2. **新格式**：`.mpak` 的 `Flags` / `CompressionType` 是给未来压缩留的位，v1 读方**拒绝非 0 值**；加格式 = 提 `Version`，别偷偷复用 1。
3. **新消费者**：照抄 `Asset` / `LuaScript` / `Config` 的三条规则 —— `PRIVATE_DEPS <Name>.Interfaces`、运行期 `GetVFS()` 探测、**只把 `'/'` 开头的路径当虚拟路径**。这样任何新插件都能在「没有 VFS 的精简测试」里照常工作。
4. **`'/'` 的语义是租来的**：它现在表示「VFS 命名空间」。任何想用 `'/'` 表示别的东西（比如 URI）的模块，必须先排除 `://`（`Asset` 的 `procedural://` 就是这么保住的）。

---

# B2 — 轻量反射 + 版本化双后端序列化

## 10. TL;DR — B2 一句话结论

**新增 `Reflect.dll`（`Plugins/Common/Reflect`）与 `Archive.dll`（`Plugins/Common/Archive`）：一次 `TReflectTypeBuilder<T>` 声明字段元数据（零宏、零 UHT、零三方、偏移动真机测量且兼容含 `std::string` / `std::vector` 的非标准布局结构体），`Archive` 就能把任意已反射类型写成「`"MARC"` 紧凑二进制」或「RFC-8259 缩进 JSON」两种格式；两种格式都自带 `SchemaVersion` 与按**字段名**自描述的记录，因此**少新字段保默认、多废弃字段安全跳过、乱序字段精确还原**三件事在二进制与 JSON 上同时成立。`StandardAssets` / `GameWorld` 在 `Startup` 把 5 个业务类型注册进反射表、`Shutdown` 反序注销，且**都不把 `"Reflect"` 写进模块依赖** —— 运行期 `GetReflectRegistry()` 探测，没装反射插件的纯 CLI 流程照常工作。**

真机结果：**5 构建矩阵 0 Error / 0 Warning**，**35 次可执行文件运行全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning**（`MahoSandbox` checks 591 → **672**），`Reflect.dll` 与 `Archive.dll` 在**每一格**的 `dumpbin /DEPENDENTS` 都只有 `MahoCore.dll + CRT + KERNEL32.dll`，`Engine/Core` + `Engine/Runtime` **38 个文件在本轮零写入**（`Engine/Core` 逐字节等于 B1 快照）。

---

## 11. 新增 / 修改的文件

### 11.1 新增

| 文件 | 作用 |
| --- | --- |
| `Plugins/Common/Reflect/CMakeLists.txt` | `maho_add_plugin(NAME Reflect TYPE Runtime)`，`PRIVATE_DEPS Log.Interfaces`（只是 include 路径，零 `.lib`、零 `Math`、零 `Asset`） |
| `Plugins/Common/Reflect/Public/Reflect/IReflect.h` | **全部公开契约**：`EReflectFieldType`（15 个值，顺序冻结为二进制线上的 `u8`）、`FReflectEnumEntry` / `FReflectFieldMeta` / `FReflectArrayOps` / `FReflectFieldDesc` / `FReflectTypeDesc`、`IReflectRegistry`、`GetReflectRegistry()`、纯头文件 `TReflectTypeBuilder<T>`。只 include `<Core/Base/TypeToken.h>` + `<Core/Module/ServiceRegistry.h>` + 7 个 std 头 |
| `Plugins/Common/Reflect/Private/ReflectModule.cpp` | `IReflectRegistry` 实现：一张 `std::vector<FReflectTypeDesc>` + `std::shared_mutex`，写入独占、读取共享且**返回值拷贝**；注册前校验「字段不越界 / Struct 有 SubTypeId / Array 有完整 ArrayOps」，同 id 或同名一律拒绝 |
| `Plugins/Common/Archive/CMakeLists.txt` | `maho_add_plugin(NAME Archive)`，`INTERFACE_DEPS Reflect.Interfaces`、`PRIVATE_DEPS Log.Interfaces`（都只是 include 路径） |
| `Plugins/Common/Archive/Public/Archive/IArchive.h` | `EArchiveFormatType { Binary, Json }`、`FArchiveResult`、`IArchiveService`（2 个纯虚 + `Serialize` / `Deserialize` / `SerializeJson` / `DeserializeJson` 模板糖）、`GetArchiveService()` |
| `Plugins/Common/Archive/Private/BinaryCodec.h` | `"MARC"` 编解码：魔数 + FormatVersion + TypeName + SchemaVersion + `FieldCount` + 每字段 `{Name, WireType, ValueByteSize, ValueBytes}`；嵌套 Struct 内嵌**整份子文档**，Array 元素逐个自描述 |
| `Plugins/Common/Archive/Private/JsonCodec.h` | 手写 RFC-8259 输出（2 空格缩进）+ 手写递归下降解析（`\uXXXX` / 代理对 → UTF-8、BOM 容忍、深度上限、拒绝裸控制字符、未知 key 整棵跳过、Enum 名称或整数、Guid 32 hex、`NaN`/`±Infinity` 字符串兜底） |
| `Plugins/Common/Archive/Private/ArchiveModule.cpp` | `IArchiveService` 实现：**调用时**才 `GetReflectRegistry()`，因此 Reflect 装/卸不需要重新接线；失败路径一律 `bSucceeded=false` + 非空 `ErrorMessage`，且 `OutBytes` 被清空 |

### 11.2 修改

| 文件 | 改动 |
| --- | --- |
| `Plugins/Common/CMakeLists.txt` | 追加 `add_subdirectory(Reflect)` 与 `add_subdirectory(Archive)`（Reflect 在前） |
| `Projects/DefaultGame/Plugins/StandardAssets/{CMakeLists.txt,Private/StandardAssetsModule.cpp}` | `PRIVATE_DEPS Reflect.Interfaces`；`Startup` 注册 `FPrefabNode` / `FPrefabAsset` / `FMaterialAsset`（**反序**的注销顺序在 `Shutdown`），日志从「4 of 4」扩成「4 of 4 + 3 of 3」 |
| `Projects/DefaultGame/Plugins/GameWorld/{CMakeLists.txt,Private/GameWorldModule.cpp}` | `PRIVATE_DEPS Reflect.Interfaces`；`Startup` 注册 `FTransformComponent` / `FVelocityComponent`，`Shutdown` 反序注销（在 `IGameWorld` 注销之前） |
| `Samples/Sandbox/{CMakeLists.txt,Private/Main.cpp}` | 新增 `TestReflectAndArchivePlugin()`（**81 条断言**）+ `Reflect.Interfaces` / `Archive.Interfaces` + `add_dependencies(... Reflect Archive)` |
| `Samples/Scene3DDemo/{CMakeLists.txt,Private/Main.cpp}` | `StartupModules` 加入 `"Reflect"` / `"Archive"`（17 → **19** 个插件），`InstalledCount` 断言与注释同步 |
| `Samples/EditorApp/{CMakeLists.txt,Private/Main.cpp}` | `StartupModules` 加入 `"Reflect"` / `"Archive"`（25 → **27** 个插件），`InstalledCount` 断言与注释同步 |
| `README.md` | §9 目录树补 `Common/Reflect` / `Common/Archive`、新增 §12（B2 用法与格式）、沙盒基线 591 → 672 |

---

## 12. `IReflect` 契约（`Public/Reflect/IReflect.h`）

### 12.1 字段类型与描述

```cpp
enum class EReflectFieldType : std::uint8_t {
    Bool=0, Int32=1, UInt32=2, Int64=3, UInt64=4, Float=5, Double=6, String=7,
    Vec2=8, Vec3=9, Vec4=10,      // 2/3/4 个连续 float —— 由「字节布局」描述，不 include Math
    Guid=11,                      // 2 个连续 uint64 (High, Low) —— 不 include Asset
    Enum=12, Struct=13, Array=14,
};
```

- **`Vec2/3/4` 与 `Guid` 是布局约定，不是类型名**：Reflect 因此零 `Math`、零 `Asset`，任何插件都能引用它；`FieldVec2/3/4` / `FieldGuid` 在编译期 `static_assert` 大小（8/12/16/16）与 trivially-copyable。
- **`FReflectFieldMeta`**：`DisplayName` / `Category` / `MinValue` / `MaxValue` / `DragSpeed` / `bHasRange` / `bReadOnly` / `bTransient`。**指定初始化器必须按声明顺序写**（`DragSpeed` 在 `bHasRange` 之前），这是 C++20 的硬规则，编译器不会替你排。
- **`FReflectArrayOps`**：`GetSize` / `Resize` / `GetElement` / `GetElementConst` 四个无状态函数指针，由 `FieldArray<E>` 自动填 `std::vector<E>` 的那一份 —— 描述符因此**不需要模板参数**。
- **`FReflectTypeDesc`**：`TypeId`（`TypeToken<T>()`，跨 DLL 稳定）/ `TypeName`（文件里写的名字）/ `SchemaVersion` / `Size` / `Alignment` / `Fields`，外加 `FindField(name)`。

### 12.2 `IReflectRegistry`（`GetReflectRegistry()`）

| 方法 | 语义 |
| --- | --- |
| `RegisterType(Desc)` | 值拷贝入表；拒绝空 id / 空名 / `Size==0` / 字段越界 / Struct 缺 `SubTypeId` / Array 缺 `ArrayOps`，以及 id 或名字冲突 |
| `UnregisterType(TypeId)` | 移除；没注册过答案 `false` |
| `GetTypeDesc(TypeId, Out)` / `GetTypeDescByName(Name, Out)` | **值拷贝快照**；失败时 `Out` 原样保留 |
| `HasType` / `ListTypes` / `GetTypeCount` | 查询 / 全表快照（按注册顺序，可复现） |

**没有任何 API 交出指向表内的指针**。这是刻意的：`UnregisterType`（或整 DLL 卸载）之后，指针就是悬垂读；值拷贝把这个问题从「调用方的纪律」变成「类型系统的事实」。

### 12.3 `TReflectTypeBuilder<T>`（纯头文件，零宏）

```cpp
Maho::TReflectTypeBuilder<FMaterialAsset>("FMaterialAsset", /*SchemaVersion=*/1)
    .Field("Name", &FMaterialAsset::Name)
    .FieldVec4("BaseColor", &FMaterialAsset::BaseColor)
    .FieldVec3("EmissiveColor", &FMaterialAsset::EmissiveColor)
    .Field("Metallic", &FMaterialAsset::Metallic,
           { .MinValue = 0.0f, .MaxValue = 1.0f, .DragSpeed = 0.01f, .bHasRange = true })
    .Field("bDoubleSided", &FMaterialAsset::bDoubleSided)
    .FieldGuid("AlbedoTextureGuid", &FMaterialAsset::AlbedoTextureGuid)
    .Register(*Reflect);   // 也可以传 IReflectRegistry*（nullptr 时什么都不做）
```

- **偏移是量出来的，不是假定的**：`T Dummy{}; (uint8_t*)&(Dummy.*Member) - (uint8_t*)&Dummy`。空指针 + `reinterpret_cast` 那套写法对**非标准布局**结构体（含 `std::string` / `std::vector` 的 `FMaterialAsset` / `FPrefabAsset` / `FReflectProbeAll`）是 UB，本实现完全避开；代价只有一条要求 —— `T` 必须可默认构造（已 `static_assert`）。
- **类型推导**：`bool / int32 / uint32 / int64 / uint64 / float / double / std::string / enum / std::vector<E>` 全部自动；其它 class 推导成 `Struct`（`SubTypeId = TypeToken<M>()`）；不支持的成员类型在**实例化点**报一条说得清的 `static_assert`。
- `FieldArray<E>` 顺带填 `ElementType` / `ElementSize` / `ArrayOps`，元素是 struct 时再填 `SubTypeId`；`std::vector<bool>` 被拒（它是 bitset，不是数组）。

---

## 13. `Archive` 契约与两种线上格式

### 13.1 `IArchiveService`

```cpp
FArchiveResult SerializeRaw  (const void* Instance, const void* TypeId, EArchiveFormatType, std::vector<std::byte>& Out) const;
FArchiveResult DeserializeRaw(void* OutInstance,  const void* TypeId, EArchiveFormatType, std::span<const std::byte>) const;

template <typename T> ... Serialize / Deserialize / SerializeJson / DeserializeJson   // 模板糖（TypeToken<T>() 自动带上）
```

`FArchiveResult`：`bSucceeded` / `SourceVersion`（**从载荷里读出来的** schema 版本）/ `FieldsRead` / `FieldsSkipped` / `ErrorMessage`。

### 13.2 `"MARC"` 紧凑二进制

```text
"MARC" | FormatVersion u32=1 | TypeName(len+utf8) | SchemaVersion u32 | FieldCount u32
每字段： FieldName(len+utf8) | WireFieldType u8 | ValueByteSize u32 | ValueBytes[ValueByteSize]
```

- **每个字段自带名字 + 字节长度**，于是：废弃/未知字段 = `Offset += ValueByteSize`（**O(1)**，连类型都不用知道）；新字段不在流里 = 目标结构体的 C++ 默认值原样保留；字段顺序随便换 = 按名字精确匹配。
- 取值编码：`Bool` 1B；`Int32/UInt32/Float` 4B；`Int64/UInt64/Double` 8B；`String` = `u32 len + UTF-8`；`Vec2/3/4` = N × `f32`（显式小端）；`Guid` = `High u64 + Low u64`；`Enum` = 底层 1/2/4/8 字节原样；`Struct` = `u32 len + 一份完整的嵌套文档`；`Array` = `u32 count + count × 元素`（元素编码与标量完全一致，`Struct` 元素再内嵌自己的文档）。
- **嵌套 Struct 走递归文档，不走 `memcpy`**：`FPrefabNode` / `FReflectProbeNested` 里都有 `std::string`，逐字节拷贝会直接把堆指针写进文件并二次释放。这是本格式与「POD 快照」的分水岭。

### 13.3 RFC-8259 JSON

```json
{
  "$type": "FMaterialAsset",
  "$version": 1,
  "Name": "M_B2",
  "BaseColor": [0.25, 0.5, 0.75, 1],
  "Metallic": 0.5,
  "AlbedoTextureGuid": "11111111111111112222222222222222"
}
```

| 规则 | 说明 |
| --- | --- |
| `$type` / `$version` | `$` 前缀 = 元数据，读方不当字段、也不计入 `FieldsSkipped` |
| 数字 | 写方用 `std::to_chars` 的最短往返表示；读方用 `from_chars` **按字面文本**重解析，所以 `int64` / `uint64` / `float` / `double` 都是**逐位**往返，而不是「看起来差不多」 |
| 非有限值 | RFC 8259 没有 `NaN` / `Inf` 字面量，这里写成字符串 `"NaN"` / `"Infinity"` / `"-Infinity"`（合法 JSON），读回还原 |
| `Enum` | 写出枚举**名字**；读入**名字或整数**都接受，未知名字报错（不静默变 0） |
| `Guid` | 32 位小写 hex（High 在前、Low 在后，与 `GuidToString` 完全一致）；读入容忍 `-` 分隔 |
| `Vec2/3/4` | JSON 数组，元素个数必须精确匹配 |
| `bTransient` | 两个方向都跳过：不写、也不覆盖目标内存 |
| 畸形输入 | 截断 / 错类型 / 未知枚举名 / 尾随字符 / 裸控制字符 / 超深嵌套 → `false` + 命名到字段的消息，绝不崩 |

---

## 14. 项目侧挂接（运行期探测，零硬依赖）

| 插件 | `Startup` 注册 | `Shutdown` 反序注销 | 模块依赖 |
| --- | --- | --- | --- |
| `StandardAssets` | `FPrefabNode`（7 字段）→ `FPrefabAsset`（Name + Nodes 数组）→ `FMaterialAsset`（10 字段） | `FMaterialAsset` → `FPrefabAsset` → `FPrefabNode` | `{ "Asset", "Log" }`，**不含 "Reflect"** |
| `GameWorld` | `FTransformComponent`（3 × Vec3）→ `FVelocityComponent`（2 × Vec3） | `FVelocityComponent` → `FTransformComponent` | `{ "ECS","Asset","StandardAssets","Log" }`，**不含 "Reflect"** |

两条硬约束解释了为什么必须这么做：

1. **`Reflect.dll` 不能是它们的模块依赖**：`TestStandardAssetsHubStreaming` / `TestGameWorldAndSceneMirror` 都在**没有 `Reflect.dll`** 的进程里安装这两个插件，探测失败就什么都不注册 —— 既有 591 条断言因此零改动。
2. **注销必须发生在卸载之前**：`FPrefabAsset::Nodes` 的 `ArrayOps` 是**指向 `StandardAssets.dll` 代码段**的函数指针，表项比 DLL 活得久就是「调用已卸载镜像」，而不是泄漏。

**安装顺序为什么天然安全**（不需要额外声明依赖）：`Reflect` 只依赖 `Log`，而 `StandardAssets` 依赖 `Asset` + `Log`、`Asset` 又依赖 `Paths` + `Name` + `Log`，即 `deps(Reflect) ⊆ deps(Asset) ⊆ deps(StandardAssets)`。`InstallBatch` 的 Kahn 拓扑排序里，`Reflect` **不会晚于** `Asset` 就绪，而 `StandardAssets` 只有在 `Asset` **被启动之后**才会就绪 —— 所以无论列表怎么写，`Reflect.Startup` 一定先于 `StandardAssets.Startup`。真机上把 `"StandardAssets"` 排在 `"Reflect"` 前面（沙盒测试就是这么写的）依然 3/3 注册成功。

---

## 15. 验收

### 15.1 `MahoSandbox::TestReflectAndArchivePlugin()`（81 条断言，591 → 672）

| 组 | 覆盖 |
| --- | --- |
| ① 服务探测 | 安装前 `GetReflectRegistry()` / `GetArchiveService()` 都是 `nullptr`；乱序 `InstallBatch`（`StandardAssets` 在 `Reflect` 之前）后三者全部解析成功 |
| ② 项目侧自动注册 | `StandardAssets` 三个类型 + `GameWorld` 两个类型在列表里（共 5 个）；`FMaterialAsset` 按**名字**查到 10 个字段 + schema 1 + `Size == sizeof`；`FPrefabAsset::Nodes` 是「元素为 `FPrefabNode` 的反射数组」且 `ArrayOps.GetElementConst != nullptr` |
| ③ Builder 偏移 | 17 个字段；`Text` / `Guid` / `Items` 的 `Offset` 与**真实实例**上量出来的一致（非标准布局也成立）；类型推导出 String / Guid / Array |
| ④ 注册表语义 | `ListTypes` 条数 == `GetTypeCount`；`GetTypeDescByName` 往返；未知名字 `false` 且不动调用方快照；空名字被拒；`nullptr` id 被拒；空描述符被拒；注销未注册类型 `false`；同名重复注册被拒 |
| ⑤ 全类型往返（Binary & JSON 各一遍） | `Bool / Int32(负) / UInt32(4e9) / Int64(近 INT64_MIN) / UInt64(UINT64_MAX) / Float / Double / String(含 CJK + 引号 + 反斜杠 + 制表符) / Vec2 / Vec3 / Vec4 / Guid(两个半字都给满) / Enum / 嵌套 Struct(含 std::string) / vector<int32> / vector<嵌套 Struct>` —— 写 16 个（17 减 1 个 `bTransient`）、读 16 个、`FieldsSkipped==0`，逐字段精确相等；二进制首 4 字节是 `"MARC"`；JSON 含 `$type`/`$version`、2 空格缩进、`"Color": "Green"`、32 hex guid、`"V3": [0.5, 0.25, 8]`，且**不含** `TransientValue` |
| ⑥ `bTransient` | JSON 文档里没有这个 key；反序列化后目标里预置的 `777.0f` 原样保留 |
| ⑦ Schema 演进（Binary & JSON 各一遍，双向） | V1（`A`,`B`,`OldRemoved`，schema 1）→ 用 V2（`B`,`A`,`NewAdded=42`，schema 2）读：`bSucceeded` / `SourceVersion==1` / `FieldsRead==2` / `FieldsSkipped==1` / `A==11` / `B==22` / `NewAdded==42`（**乱序还原 + 保默认 + 跳废弃**一次验完）；反向 V2 → V1：`SourceVersion==2`、跳过 `NewAdded`、`OldRemoved` 保持 0 |
| ⑧ 畸形输入 | 错魔数二进制 / 截断二进制 / 截断 JSON / JSON 字段类型错 / 未知枚举名 / 未注册类型 / 空输入 —— 7 种全部 `false` + 非空消息，无崩溃 |
| ⑨ 并发 | 3 个读线程各 300 次 `GetTypeDescByName` + `ListTypes`，主线程同时 150 次注册/注销 —— 900 次查询全部看到完整描述符 |
| ⑩ VFS 联测 | 内存挂载 `/B2Memory`：`FMaterialAsset` → JSON → `WriteFile` → `ReadTextFile`（逐字节相等）→ `DeserializeJson` 10 字段全等（guid 半字也比）；同一材料走二进制 → `WriteFile` → `ReadFile`（逐字节相等）→ 反序列化全等；`FPrefabAsset`（2 个节点，`Nodes` 的 `ArrayOps` 在 `StandardAssets.dll` 里）→ JSON → 读回后节点名 / `ParentIndex` / 缩放 / 两个 guid 全等 |
| ⑪ 卸载安全 | 单独 `Uninstall("GameWorld")` → 两个组件类型消失；单独 `Uninstall("StandardAssets")` → 三个资产类型消失、表里只剩探针类型（无残留）；卸载后 `Archive` 仍能序列化探针类型；探针类型反序注销；`UninstallAll` 后三个服务全部 `nullptr` |

### 15.2 全 5 矩阵（显式重新 configure + 编译）

| 矩阵 | 结果 |
| --- | --- |
| `runtime` Debug | **0 Error / 0 Warning** |
| `runtime` Release | **0 Error / 0 Warning** |
| `runtime` Shipping | **0 Error / 0 Warning** |
| `editor` Debug | **0 Error / 0 Warning** |
| `editor` Release | **0 Error / 0 Warning** |

### 15.3 真机运行（35 次，全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning）

`runtime/bin/{Debug,Release,Shipping}`：

| 运行 | Debug | Release | Shipping |
| --- | --- | --- | --- |
| `MahoSandbox` | 672 / 0 | 672 / 0 | 671 / 0 |
| `MahoScene3DDemo --feature-level=desktop --frames=30 --test-hotreload --test-resize` | 149 / 0（val 0/0） | 149 / 0（0/0） | 148 / 0（0/0） |
| `MahoScene3DDemo --feature-level=mobile …`（同开关） | 149 / 0（0/0） | 149 / 0（0/0） | 148 / 0（0/0） |
| `MahoScene3DDemo --headless --feature-level=desktop …`（同开关） | 139 / 0（0/0） | 139 / 0（0/0） | 138 / 0（0/0） |
| `MahoRHIDemo --frames=30 --test-resize` | 46 / 0（0/0） | 46 / 0（0/0） | 45 / 0（0/0） |
| `MahoWindowDemo --cli-only` | 20 / 0 | 20 / 0 | 20 / 0 |
| `MahoWindowDemo --frames=10` | 26 / 0 | 26 / 0 | 26 / 0 |

`editor/bin/{Debug,Release}`：

| 运行 | Debug | Release |
| --- | --- | --- |
| `MahoSandbox` | 672 / 0 | 672 / 0 |
| `MahoEditorApp --feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=…` | 280 / 0（traceEvents 434，val 0/0） | 280 / 0（434，0/0） |
| `MahoEditorApp --feature-level=mobile` + 同一组开关 | 260 / 0（0/0） | 260 / 0（0/0） |
| `MahoEditorApp --headless --feature-level=desktop --frames=40` + 同一组开关 + trace | 268 / 0（434，0/0） | 268 / 0（434，0/0） |
| `MahoEditorApp --headless --feature-level=mobile --frames=40` + 同一组开关 | 248 / 0（0/0） | 248 / 0（0/0） |
| `MahoEditorApp --frames=30`（无开关） | 135 / 0（0/0） | 135 / 0（0/0） |
| `MahoWindowDemo --cli-only` | 20 / 0 | 20 / 0 |

### 15.4 PE 导入表（`dumpbin /DEPENDENTS`，5 个配置逐个查）

两个新 DLL 在**每一格**都只有 `MahoCore.dll` + CRT + `KERNEL32.dll`：

| DLL | Debug | Release / Shipping |
| --- | --- | --- |
| `Reflect.dll` | `MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32` | `MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-{runtime,heap,(math,locale,)string}-l1-1-0, KERNEL32` |
| `Archive.dll` | 同上 | 同上（另含 `api-ms-win-crt-stdio`，`to_chars` / `snprintf` 需要） |

零 `Log.dll` / `Reflect.dll`（对 `Archive` 而言）/ `nlohmann` / `Math.dll` / `Asset.dll`。

### 15.5 红线

| 检查 | 结果 |
| --- | --- |
| `Engine/Core` + `Engine/Runtime` SHA256 | **38 个文件，本轮零写入**：`Engine/Core` 的 31 个文件逐字节等于 B1 快照；`Engine/Runtime` 有 3 个文件（`CMakeLists.txt` / `EngineRuntime.{h,cpp}`）与 B1 快照不同，但它们的 mtime 是 **14:20:17 / 14:44:24**，早于本轮开工（15:51），属 B1 之后、B2 之前的既有改动；`Engine/` 下最新 mtime 就是 14:44:24，**晚于 15:51 的文件数为 0**。本轮新快照见 `build/redline_b2_after.sha256`（38 行，相对路径） |
| `build/runtime/bin` 里的 `*Editor*` / `*Assimp*` | **0 个**（runtime 预设仍在 configure 阶段跳过 5 个 Editor-only 插件） |
| 三方依赖 | `Plugins/Common/{Reflect,Archive}` 的源码只 include 标准库 + `<Core/...>` + `<Log/ILog.h>`（+ 彼此的 Public 头）；`Archive` 的 JSON 与二进制编解码器全部手写 |

---

## 16. 踩坑记录（本轮真实发生、已修的）

### 16.1 Shipping 的 `C4189`：日志一编译掉，变量就「没用」了

`MAHO_LOG_INFO` 在 Shipping 里展开成 `((void)0)`，于是 `const std::size_t TypeCount = GetTypeCount();` 与 `const bool bTransform = ...;` 变成「已初始化但未引用」。三条 `C4189`（`Archive` 1 条、`GameWorld` 2 条）让「0 Warning」直接失守。修法不是删日志，而是把值**继续用一次**：`(void)TypeCount;` / `const std::size_t Published = ...; (void)Published;`。

> 教训：**任何只在日志里出现的局部变量，都要为 Shipping 留一条 `(void)` 引用**。这也解释了为什么 `MahoSandbox` 在 Shipping 里是 671 而不是 672 —— 有一条断言本身写在日志开关里。

### 16.2 指定初始化器必须按**声明顺序**写

`FReflectFieldMeta` 的声明顺序是 `… MinValue, MaxValue, DragSpeed, bHasRange, bReadOnly, bTransient`。第一版写成 `{ .MinValue, .MaxValue, .bHasRange, .DragSpeed }` —— `DragSpeed` 在 `bHasRange` 之前声明，于是 C++20 直接报错（不是警告）。修法：把 `DragSpeed` 写在 `bHasRange` 前面。

### 16.3 「嵌套 Struct 直接 `memcpy`」会把 `std::string` 的堆指针写进文件

`FPrefabNode` / `FMaterialAsset` 都是**非 trivially copyable**（有 `std::string`）。第一版二进制格式对 `Struct` 用 `Size` 字节原样拷贝，思路是「反正我们自己读回来」。问题在于：跨进程读回来是一个**指向别人堆的指针**，析构时二次释放。最终实现里 `Struct` 与「数组里的 Struct 元素」都编码成**一份完整的嵌套文档**（`u32 len + 子文档`），于是嵌套类型也自带版本与字段名，也能独立演进。

### 16.4 数组计数不能直接 `resize`

畸形载荷里 `count = 0xFFFFFFF0` 会让 `std::vector::resize` 直接吞掉整个进程内存。修法：**元素至少占 1 字节**，所以 `count > Reader.Remaining()` 一定是坏头，先拒再 `Resize`。

### 16.5 数字要走「字面文本」往返，不要中途转 `double`

`int64` / `uint64` 一旦先转 `double` 就丢低位（`18446744073709551615` → `1.8446744e19`）。实现里 JSON 值同时保存**原始字面文本**与「精确整数幅值 + 符号」，写方用 `to_chars` 最短往返，读方用 `from_chars` 按文本重解析 —— 这才是 `U64 == UINT64_MAX` 与 `F32` 逐位相等的来源。

### 16.6 B1 的 `redline_after.sha256` 不是 B2 的基线

该快照写于 **11:03**，而 `Engine/Runtime/{CMakeLists.txt,EngineRuntime.h,EngineRuntime.cpp}` 在 **14:20 / 14:44** 被改过（B1 之后、B2 之前）。B2 开工时若直接拿它当基线，会得到「3 个文件被改」的假警报。本轮的判定标准改成两条都成立：**①`Engine/Core` 与基线逐字节相同；②`Engine/` 下没有任何文件的 mtime 晚于开工时间**，并另存 `build/redline_b2_after.sha256` 供 B3 使用。

---

## 17. 复现命令

```powershell
cd Maho

# 1) 五格重新 configure + 编译（每格都看 "0 Error / 0 Warning"）
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping
cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 2) 沙盒（B2 的 81 条断言在这里）
.\build\runtime\bin\Debug\MahoSandbox.exe          # -> checks=672 failures=0
.\build\editor\bin\Debug\MahoSandbox.exe

# 3) 真机（逐格；editor 的 --dump-trace 必须从仓库根目录跑）
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=30 --test-resize
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only
.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace.json
.\build\editor\bin\Debug\MahoEditorApp.exe --headless --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace_headless.json

# 4) 边界
dumpbin /DEPENDENTS .\build\runtime\bin\Debug\Reflect.dll   # 只应有 MahoCore + CRT + KERNEL32
dumpbin /DEPENDENTS .\build\runtime\bin\Debug\Archive.dll   # 同上（多 api-ms-win-crt-stdio）
Get-ChildItem .\build\runtime\bin -Recurse -File | Where-Object { $_.Name -match "Editor|Assimp" }   # 应为空
```

---

## 18. 给后续 B 步骤留下的接口约定

1. **加一个可反射类型**：在拥有该类型的插件里写 `TReflectTypeBuilder<T>(Name, SchemaVersion)` → `.Register(*GetReflectRegistry())`，并在 `Shutdown` **反序** `UnregisterType`。**不要**把 `"Reflect"` 写进模块依赖 —— 探测 `nullptr` 就行，否则「没有反射插件的精简测试」会集体装不上。
2. **加字段 / 删字段**：只改 builder 与 `SchemaVersion`，**不要**改线上格式。字段名是契约（文件里存的是名字），所以**重命名 = 删一个 + 加一个**，老文件里的旧名字会被安全跳过。
3. **不要给 `FReflectFieldDesc` 加带堆存储的字段**而不想清楚跨 DLL 生命周期：描述符是值类型，构造/析构发生在**注册方**的模块里，这正是「卸载前必须注销」的来源。
4. **`Structure` 与 `Array<Struct>` 的元素类型必须各自注册**：编码器按 `SubTypeId` 反查描述符，查不到就报错（而不是悄悄退化成裸字节）。`bTransient` 是「暂时不想注册」的合法出路。
5. **`EReflectFieldType` 的数值顺序是线上协议**：只能往后追加，不能插入或重排；真要改语义就提 `KBinaryFormatVersion`（`"MARC"` 的第二字段），读方已经会拒掉不认识的版本。
6. **JSON 是给人/AI 看的**：字段名、枚举名、`$type` / `$version`、2 空格缩进都是承诺。想加注释性字段就往 `$` 前缀里加 —— 读方按元数据跳过，不计入 `FieldsSkipped`。

---

# B3 — 确定性双层内存底座 + 全进程 `operator new` 接管

## 19. TL;DR — B3 一句话结论

**`Engine/Core/Memory` 建立了一套三层、零三方、零递归分配的确定性内存体系：底层 `FMemory`（`MahoCore.dll` 导出唯一真源，可插拔 `IMalloc` + 线程本地 Tag 记账 + 每 Tag 原子字节/峰值/计数）；上层 `FFrameArena`（每帧 O(1) 归零、稳态零系统分配）与 `FPoolAllocator`（O(1) 定长自由链表、100% 复用）；并通过 `maho_attach_global_new()` 给**全进程 28 / 35 个自研模块**（每个 DLL + 每个 EXE，STATIC 库跳过）统一编译同一份 `GlobalNewOverride.cpp`，把 C++ 的 `new / new[] / delete / delete[]`（含 `nothrow`、sized delete、`std::align_val_t` 对齐全家）全部转发到 `FMemory` —— 于是 `Render.dll` 里静态链接的 `shaderc_combined`、`AssimpImporter.dll` 里静态链接的 `assimp` 与 EXE / 其它 DLL 共享**同一个堆**，Windows 多 DLL 跨边界 `new/delete` 错配在结构上不可能发生。每帧开头 `FEngineRuntime` 自动 `FrameArena.Reset()`，`GetFrameArena()` 对宿主公开。**

真机结果：**全 5 矩阵 `--clean-first` 全量编译 0 Error / 0 Warning**，**77 次可执行文件运行全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning**（含 `MahoEditorApp` 的 Assimp + shaderc + Lua + ImGui 全链路、`DragResizeStress.ps1` 1800 帧两格），`dumpbin /DEPENDENTS` 逐个数**零跨插件导入**（DLL 只有 `MahoCore` + CRT + `KERNEL32`，EXE 只有 `MahoRuntime` + `MahoCore` + CRT），`build/runtime/bin` 零 `*Editor*` / `*Assimp*`。

---

## 20. 新增 / 修改的文件

### 20.1 新增

| 文件 | 作用 |
| --- | --- |
| `Engine/Core/Public/Core/Memory/Memory.h` | **底层契约**：`EMemoryTag`（15 个 + `Count`）/ `FMemoryTagStats` / `FMemorySnapshot` / `IMalloc` / `FMemory`（`Malloc` / `Realloc` / `Free` / `GetAllocSize` / `GetTotalAllocSize` / `GetCurrentTag` / `SetCurrentTag` / `CaptureSnapshot` / `GetTagName` / `SetAllocator` / `GetAllocator`）/ `FScopedMemoryTag` / `MAHO_MEMORY_SCOPE`。只 include `<array>` + `<atomic>` + `<cstddef>` + `<cstdint>` + `Core/Base/Export.h` |
| `Engine/Core/Public/Core/Memory/FrameArena.h` | `FFrameArena`（多页线性分配 + O(1) `Reset()` + `New<T>`）+ 标准 C++20 分配器 `TFrameAllocator<T>`（`allocate` / `deallocate` no-op / rebind / `operator==`） |
| `Engine/Core/Public/Core/Memory/PoolAllocator.h` | `FPoolAllocator`（定长 O(1) 自由链表 + 按 Chunk 扩容 + `Owns` 越界自检）+ `TPoolAllocator<T>`（`Create(args...)` / `Destroy`） |
| `Engine/Core/Private/Memory/Memory.cpp` | **唯一真源**：`FAllocHeader` 布局、OS 后端（`_aligned_malloc` / `posix_memalign`）、函数内 `static` 默认后端、`std::atomic_ref` 统计表、`Realloc` 保留原 Tag、`SetAllocator` 热切换 |
| `Engine/Core/Private/Memory/FrameArena.cpp` | 页链表 + 对齐 bump 分配 + `Reset` / `ReleaseAll`；所有页块经 `FMemory::Malloc` |
| `Engine/Core/Private/Memory/PoolAllocator.cpp` | Chunk 映射 + 侵入式自由链表 + `Reset` / `ReleaseAll`；所有 Chunk 经 `FMemory::Malloc` |
| `Engine/Core/Private/Memory/GlobalNewOverride.cpp` | C++17/20 **全套**全局 `operator new / new[] / delete / delete[]`（普通 / `nothrow` / sized / `align_val_t` 四族共 18 个入口），全部转发 `FMemory`；`new(0)` 非空、`delete(nullptr)` no-op、非 nothrow 抛 `std::bad_alloc` |

### 20.2 修改

| 文件 | 改动 |
| --- | --- |
| `Engine/Core/CMakeLists.txt` | 加入 3 个新头 + 3 个新实现；`GlobalNewOverride.cpp` **故意不列**（由 `maho_add_plugin()` 自动附加，列两次就是同一目标里两份 `operator new` → `LNK2005`） |
| `cmake/MahoPlugin.cmake` | 新增 `maho_attach_global_new(<target>)`（幂等、STATIC/INTERFACE 自动跳过、源文件缺失直接 `FATAL_ERROR`）；`maho_add_plugin()` 新增 `NO_GLOBAL_NEW` 开关，默认给所有非 `STATIC` 目标自动附加 |
| `Engine/Core/Public/Core/MahoCore.h` | 聚合 `<Core/Memory/{Memory,FrameArena,PoolAllocator}.h>` |
| `Engine/Runtime/Public/Runtime/EngineRuntime.h` | `FFrameArena FrameArena` 成员 + `GetFrameArena()`（const / 非 const 两个重载，带「非线程安全、指针只活到下一帧」的 `@warning`） |
| `Engine/Runtime/Private/EngineRuntime.cpp` | `Run()` 每次回调前 `FrameArena.Reset()`；`Shutdown()` 末尾 `FrameArena.ReleaseAll()` |
| `Samples/{Sandbox,WindowDemo,RHIDemo,Scene3DDemo,EditorApp}/CMakeLists.txt` | 每个 EXE 显式 `maho_attach_global_new(<exe>)` |
| `Samples/SandboxPlugin/Private/SandboxPlugin.cpp` | 新增 3 个 `extern "C"` 跨 DLL 堆探针：`SandboxPluginMakeBuffer` / `SandboxPluginFreeBuffer` / `SandboxPluginReleaseAlien` |
| `Samples/Sandbox/Private/Main.cpp` | 新增 `TestMemoryFoundation()`（**606 条断言**，沙盒总数 **672 → 1279**）；并修掉并发夹具的前置状态竞态（见 §27.3） |
| `Samples/WindowDemo/Private/Main.cpp` | CLI 模式每帧从 `Host.GetFrameArena()` 取 4 KB 对齐 scratch，断言「回调里看到的使用量 == 0」（即运行时真的在回调前归零）+ 页数预热后不再增长（+3 条断言，20 → 23） |
| `README.md` | 沙盒基线 `672 → 1279`、红线 6 条 → 7 条、目录树补 `Memory/`、新增 §13 |

---

## 21. `FMemory` 契约（`Public/Core/Memory/Memory.h`）

### 21.1 值类型

```cpp
enum class EMemoryTag : std::uint8_t   // 只能追加：Untagged/Core/Runtime/ECS/Asset/Render/RHI/UI/
{ ... };                               //   Script/VFS/Reflect/Archive/Editor/FrameArena/Pool/Count
struct FMemoryTagStats { CurrentBytes, PeakBytes, AllocCount, FreeCount };     // 每 Tag 实时账本
struct FMemorySnapshot { Tags[Count], TotalCurrentBytes, TotalPeakBytes, TotalAllocCount, TotalFreeCount };
class  IMalloc { Malloc(Size, Alignment) / Free(Ptr) / GetName() };           // 纯字节后端
```

### 21.2 `FMemory` 静态接口

| 接口 | 语义 |
| --- | --- |
| `Malloc(Size, Alignment = 16)` | `Size == 0` 也返回非空（记 1 字节）；对齐非 2 的幂会自动向上取 2 的幂，最小 16；失败返回 `nullptr`，**从不抛** |
| `Realloc(Ptr, NewSize, Alignment = 0)` | `Ptr == nullptr` → `Malloc`；`NewSize == 0` → `Free` + `nullptr`；**保留原 Tag**（换 Tag 会让两边账本永久错）；失败返回 `nullptr` 且**原块原封不动** |
| `Free(Ptr)` | 只读 `Ptr` 前 48 字节的头部：校验魔数 → 按**当初**记下的 Tag 扣账 → 把 `RawBlock` 还给**当初**那个 `IMalloc* Owner`。`nullptr` no-op，野指针报错而**不解引用释放** |
| `GetAllocSize` / `GetTotalAllocSize` | 请求字节 / 整块成本（含头部与对齐填充） |
| `GetCurrentTag` / `SetCurrentTag` | 线程本地；`SetCurrentTag` 返回被替换的旧值（`FScopedMemoryTag` 靠它还原） |
| `CaptureSnapshot` | 每 Tag + 全局的 relaxed 原子读；**Shipping 返回全零** |
| `GetTagName` | 稳定名字（越界返回 `"Invalid"`，永不为 null） |
| `SetAllocator` / `GetAllocator` | 换后端，返回旧后端；`nullptr` 表示回到内置 OS 后端 |

### 21.3 分配布局（「free 不需要 size」的全部秘密）

```text
RawBlock ────────────────────────────────┐          （IMalloc 返回的整块）
                                         │
   [ FAllocHeader 48 B ][ padding 0..Align-1 ][ 用户数据 RequestedSize B ]
                         ▲                    ▲
                         └── UserPtr - 48 ────┘  UserPtr（对齐到 Alignment）
```

`FAllocHeader = { Magic(8) | RawBlock(8) | Owner(8) | RequestedSize(8) | BlockSize(8) | Alignment(4) | Tag(1) }`
（`alignas(16)`，48 字节整）。`BlockSize = RequestedSize + Alignment + 48`，因此「Raw + 48 向上取整到
Alignment」永远落在块内。头部紧贴用户指针，`sizeof(Header)` 是 16 的倍数，所以 16 对齐的用户指针前面的头部
本身也 16 对齐。

**`Owner` 那 8 字节是热切换安全的关键**：运行期 `SetAllocator(&Custom)` 之后，之前分配的对象在之后任意时刻
被 `delete`，仍然精准归还给当初那个后端 —— 这不是「测试里恰好没崩」，而是布局保证。

### 21.4 静态初始化 / 递归分配为什么不会炸

- 统计表是**命名空间作用域的裸 `std::uint64_t` 数组**（静态零初始化，早于任何模块的动态初始化），并发用
  `std::atomic_ref`，没有构造函数、没有析构顺序问题、没有一次堆分配；
- 当前 Tag 是 `thread_local EMemoryTag = Untagged`（常量初始化）；
- 默认 OS 后端是**函数内 `static`**（首次调用才构造），所以别的模块在静态初始化期调用 `FMemory::Malloc`
  也不会碰未初始化的 vtable；
- 后端只调 `_aligned_malloc` / `_aligned_free`，**从不调 `new`**，所以「`operator new` → `FMemory` → 后端」
  的链条只有一跳，不可能递归。

---

## 22. `FFrameArena` + `TFrameAllocator<T>`

- 页块链表（默认 256 KiB/页），`Current + Offset` 是唯一的写游标；`Allocate(Size, Alignment)` 只做一次
  对齐 + 前移 + 边界检查，**O(1)**；当前页装不下就走到下一页，走到尾就按 `max(PageSize, Size + Alignment)`
  映射一页（所以一次超大分配只会多一页，且**下一帧仍然复用这一页**）；
- 页块**一律记在 `EMemoryTag::FrameArena` 名下**（`AppendPage` 内部 push 一个 `FScopedMemoryTag`）：
  页是 arena 的基础设施、比映射它的那一帧活得更久，绝不能因为「某个资产加载器先借了 scratch」就记到
  `Asset` 头上；
- `Reset()` 是**真的 O(1)**：`Current = Head; Offset = 0; BytesUsed = 0; AllocationCount = 0;` 四条赋值，
  页块一个都不还（下一帧 0 次系统分配）；`ReleaseAll()` 才逐页 `FMemory::Free`；
- `TFrameAllocator<T>` 满足 C++20 Allocator 契约（`value_type` / `allocate` / `deallocate`(no-op) /
  跨类型构造 / `operator==` 比 Arena 指针 / `is_always_equal = false_type`），`std::vector<T, TFrameAllocator<T>>`
  可以直接落在 Arena 上；
- 每帧的线性性由「一帧一 Reset」保证：指针只活到下一次 `Reset()`，销毁时机由容器自己负责（`deallocate` 是 no-op）。

## 23. `FPoolAllocator` + `TPoolAllocator<T>`

- `(BlockSize, BlockAlignment = 16, BlocksPerChunk = 256)`；块步长 `Stride = align_up(max(BlockSize, sizeof(void*)), BlockAlignment)`，
  Chunk 内的第 N 块因此天然满足 `BlockAlignment`；Chunk 一律记在 `EMemoryTag::Pool` 名下（与 Arena 同理：
- `Allocate()`：自由链表非空 → 弹一个（O(1)）；否则 bump 当前 Chunk；耗尽 → 映射新 Chunk；
- `Free()`：`Debug/Release`（`MAHO_DO_CHECK`）先 `Owns(Ptr)` 校验「是本站的、恰好对齐到块边界」，野指针/
  重复释放只报错不入链；`Shipping` 里这段整段编译掉，`Free` 就是一次 push；
- `Reset()` 把所有块重新串回自由链表但**不还 Chunk**，所以「每帧全部创建 + 全部销毁」的工作负载只映射一次；
- `TPoolAllocator<T>::Create(args...)` 是 placement new，`Destroy` 先跑 `~T()` 再还块；`Create` 返回
  `nullptr` 时构造函数根本没跑，不会漏出半成品对象。

---

## 24. 全进程 `operator new` 接管（CMake）

### 24.1 `maho_attach_global_new(<target>)`

```cmake
maho_attach_global_new(MahoSandbox)   # 样板 EXE 显式调用
# maho_add_plugin(...) 里对所有非 STATIC 目标自动调用（NO_GLOBAL_NEW 可显式豁免）
```

它做三件防错事：**① 幂等**（目标属性 `MAHO_GLOBAL_NEW_ATTACHED` + `SOURCES` 里已有同名文件就直接返回，
否则同一目标编两份 `operator new` = `LNK2005`）；**② STATIC / INTERFACE 目标自动跳过**（静态库会被吸进
一个已经带接管的 DLL）；**③ 源文件不存在直接 `FATAL_ERROR`** —— 「悄悄少编一个模块」正是跨 DLL 堆错配
的来源，必须变成 configure 期的红灯。

### 24.2 实测覆盖（每个都数过 `.obj`）

| 矩阵 | 模块数（DLL + EXE） | 带 `GlobalNewOverride.obj` 的模块数 |
| --- | --- | --- |
| `runtime` Debug / Release / Shipping | 24 + 4 = **28** | **28 / 28**（三格各 28） |
| `editor` Debug / Release | 30 + 5 = **35** | **35 / 35**（两格各 35） |

`MahoLua`（`Plugins/LuaScript` 的私有静态库，Lua 5.4.7 的 C 源码）**故意不编**：它是纯 C，没有 C++ `new`，
而且会被吸进已经带接管的 `LuaScript.dll`。

### 24.3 为什么敢接管 / 为什么安全

1. **只重载 C++ 的 `new/delete`，`malloc/free` 一行没动**：三方库自己成对走 `malloc`/`free` 的路径
   （`shaderc` 的部分分配、CRT 内部缓冲）完全不受影响；只有真正走 `new` 的路径被 reroute 到 `FMemory`；
2. **静态链接进 DLL 的三方代码跟着这个 DLL 走**：MSVC `/MD` 下，`AssimpImporter.dll` 里 assimp 的
   `operator new` 解析到**本模块**的定义 → `MahoCore` 的 `FMemory`；`Render.dll` 里 shaderc 同理。因为
   **每个**自研模块都编了同一份桩，全进程只有一个堆；
3. **不导出 `operator new`**：它没有 `__declspec(dllexport)`，所以每个模块用自己的那份、各自转发到同一个
   `FMemory`，不存在「谁覆盖谁」的链接歧义；
4. **契约细节**：`new(0)` 分配 1 字节（返回非空）、`delete(nullptr)` 所有重载都是 no-op、throwing 版失败
   抛 `std::bad_alloc`、`nothrow` 版返回 `nullptr`、sized delete 与 `align_val_t` delete 都不需要参数
   （头部里已经记了对齐与大小）。

---

## 25. `FEngineRuntime` 每帧归零的 `GetFrameArena()`

```cpp
bool FEngineRuntime::Initialize(...)   // FrameArena 是成员，随运行时构造/析构
void FEngineRuntime::Run(FFrameCallback OnFrame)
{
    while (!bExitRequested)
    {
        FrameArena.Reset();            // ← 每次回调之前，上一帧的 scratch 全部作废（O(1)）
        Clock.Tick();
        const FFrameAdvance Adv = TaskSystem->Advance(Clock.GetFrameNumber());
        if (OnFrame) { OnFrame(*this, Adv, Clock.GetDeltaTime()); }
        ...
    }
}
void FEngineRuntime::Shutdown()        // 归位时 FrameArena.ReleaseAll()，页块还给 FMemory
```

`WindowDemo` 的 CLI 模式每帧从 `Host.GetFrameArena()` 取 4 KB / 64 对齐 scratch，并在回调里断言
「`GetAllocationCount() == 0 && GetBytesUsed() == 0`」——这就是「运行时真的在回调前归零」的真机证据，
不靠读代码相信。

---

## 26. 验收

### 26.1 `MahoSandbox::TestMemoryFoundation()`（606 条断言，672 → 1279）

| 组 | 覆盖 |
| --- | --- |
| ① Tag 管路 | 新线程默认 `Untagged`；`GetTagName` 每个 Tag 都有答案且永不为 null（越界 `"Invalid"`）；默认后端名字是 `"System"`；`MAHO_MEMORY_SCOPE` 三层嵌套逐层还原，最外层之后回到 `Untagged` |
| ② 多对齐 + 精确记账 | 16/64/256 三档 `Malloc`：指针真的对齐、`GetAllocSize` 不用调用方记大小、`GetTotalAllocSize > GetAllocSize`；`Realloc` 长到 4000 后对齐不变、size 更新、**前 1000 字节逐字节保留**；`Malloc(0)` 非空；`Free(nullptr)` no-op；结束时该 Tag 的 `CurrentBytes` **精确回落到基线**、`AllocCount` 增量 > 6 |
| ③ 全局 `new` 真接管 | `MAHO_MEMORY_SCOPE(Asset)` 内：`new int` / `std::vector<int>` 从 0 长到 4096（多次几何扩容）/ `std::make_unique<double>` / `alignas(64)` 结构体 `new`；`Asset` 的 `AllocCount` 与 `CurrentBytes` 真实增长（≥ 4096×4）；作用域结束后 `CurrentBytes` **回到基线（精确 0 增量）** |
| ④ 跨 DLL 堆安全（双向） | `SandboxPlugin.dll` 里 `new vector<uint64_t>(2048)` 出来（由 DLL 的 `operator new` 分配）→ **在 EXE 里 `delete`**；EXE `::operator new(512)` → **在 DLL 里 `::operator delete`**；再来一发正常 DLL 自产自销；查询 `Owns`/内容全部正确，卸载后 `InstalledCount == 0` |
| ⑤ 自定义 `IMalloc` 热切换 | 装 `FTestCountingMalloc`：`FMemory::Malloc` 与全局 `new` 各命中一次（计数 +1/+1）；切回默认后端后新分配**不再碰**自定义后端（计数不变）；`Free` 切换前的块 **恰好还给自定义后端**（`Frees` +1）、`delete` 切换前的 `new` 同样（再 +1）；切换后的块还给默认后端（自定义计数不变）；结束时 `GetAllocator()->GetName() == "System"` |
| ⑥ `FFrameArena` + `TFrameAllocator<T>` | 4 帧各写 10,000 个 `uint64`：内容逐元素相等、8 字节对齐、**至少一次**（Debug 另有 16 B 容器代理）、字节数 ≥ 80,000 且 < 80,256（开销是常量级不是每元素）、首帧 1 页；每帧 `Reset()` 后 `BytesUsed == 0 && AllocationCount == 0`；**第 2 帧之后页数不再增长**；256 字节对齐可行；1 MB 超大分配只多 1 页且**下一帧复用**；`ReleaseAll()` 后页数/容量/用量全 0 |
| ⑦ Pool / TypedPool | 1,000 个块来自 **8 个 Chunk**；隔一个释放一半（active 500）；再分配 500 个 **Chunk 数不变**（100% 自由链表复用）；每个块 `Owns == true`、互不别名；全释放后 active 0、capacity == chunks × blocks；`Reset()` 保留 Chunk；`TPoolAllocator<FPoolProbe>` 500 个对象：`Create` 转发构造参数（0…499）、活体计数 500、**8 个 Chunk**（64/块）、`Destroy` 后活体 0 且 active 0 |
| ⑧ 8 线程并发 | 8 线程 × 5,000 次：混合尺寸（16…527）/ 混合对齐（16、64）`FMemory::Malloc` + `memset` + `Free`、`new/delete` 标量、每 97 次嵌套 `FMemoryTag::Pool` 里 `new int[64]`/`delete[]`；线程内 Tag 各自独立；结束后 `Script` 与 `Pool` 两个 Tag 的 `CurrentBytes` **精确回到基线**、总分配次数增量 ≥ 40,000、8 个线程的校验和全部非零 |

### 26.2 全 5 矩阵（显式重新 configure + `--clean-first` 全量编译）

| 矩阵 | 结果 |
| --- | --- |
| `runtime` Debug | **0 Error / 0 Warning** |
| `runtime` Release | **0 Error / 0 Warning** |
| `runtime` Shipping | **0 Error / 0 Warning** |
| `editor` Debug | **0 Error / 0 Warning** |
| `editor` Release | **0 Error / 0 Warning** |

判据：5 份构建日志里 **0 条** `warning C####` / `error C####` / `error LNK####` / `warning LNK####`
（`editor` 那两格连带 250 个 assimp 目标文件一起重编，没有一条 LNK4099 之外的三方噪声）。

### 26.3 真机运行（77 次，全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning）

`runtime/bin/{Debug,Release,Shipping}`（每格 7 条，共 21 次）：

| 运行 | Debug | Release | Shipping |
| --- | --- | --- | --- |
| `MahoSandbox` | **1279 / 0** | **1279 / 0** | **1278 / 0** |
| `MahoScene3DDemo --feature-level=desktop --frames=30 --test-hotreload --test-resize` | 149 / 0（val 0/0） | 149 / 0（0/0） | 148 / 0（0/0） |
| `MahoScene3DDemo --feature-level=mobile …`（同开关） | 149 / 0（0/0） | 149 / 0（0/0） | 148 / 0（0/0） |
| `MahoScene3DDemo --headless --feature-level=desktop …`（同开关） | 139 / 0（0/0） | 139 / 0（0/0） | 138 / 0（0/0） |
| `MahoRHIDemo --frames=30 --test-resize` | 46 / 0（0/0） | 46 / 0（0/0） | 45 / 0（0/0） |
| `MahoWindowDemo --cli-only` | **23 / 0** | **23 / 0** | **23 / 0** |
| `MahoWindowDemo --frames=10` | 26 / 0 | 26 / 0 | 26 / 0 |

`editor/bin/{Debug,Release}`（每格 12 条，共 24 次）：

| 运行 | Debug | Release |
| --- | --- | --- |
| `MahoSandbox` | **1279 / 0** | **1279 / 0** |
| `MahoEditorApp --feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=…` | 280 / 0（traceEvents 434，val 0/0） | 280 / 0（434，0/0） |
| `MahoEditorApp --feature-level=mobile` + 同一组开关 | 260 / 0（0/0） | 260 / 0（0/0） |
| `MahoEditorApp --headless --feature-level=desktop --frames=40` + 同一组开关 + trace | 268 / 0（434，0/0） | 268 / 0（434，0/0） |
| `MahoEditorApp --headless --feature-level=mobile --frames=40` + 同一组开关 | 248 / 0（0/0） | 248 / 0（0/0） |
| `MahoEditorApp --frames=30`（无开关） | 135 / 0（0/0） | 135 / 0（0/0） |
| `MahoWindowDemo --cli-only` | 23 / 0 | 23 / 0 |

`Scripts/DragResizeStress.ps1`（真窗口拖拽 + 模态 size loop，1800 帧，2 次）：

| 配置 | checks / failures | validation E/W | 最大帧间隔 | 结束窗口 / swapchain / viewport | 结论 |
| --- | --- | --- | --- | --- | --- |
| `editor` Debug | **209 / 0** | 0 / 0 | 109.2 ms | 1280×720 / 1280×720 / 1181×632 | **PASS** |
| `editor` Release | **211 / 0** | 0 / 0 | 160.8 ms | 1280×720 / 1280×720 / 1181×632 | **PASS** |

> 这两个 checks 数会随「本轮拖拽实际产生多少次 resize 通知」浮动（断言里有一条 per-resize 的），
> 195–211 都是正常区间；判据是 `failures=0` + `validation E/W = 0/0` + `RESULT: PASS`。

另有 **30 次** `MahoSandbox` 稳定性复跑（5 格 × 6 轮）全部 `failures=0`，用于覆盖 §27.3 修掉的那条并发竞态。

### 26.4 PE 导入表（`dumpbin /DEPENDENTS`，5 个配置逐个查，含全部 154 个二进制）

判定规则（脚本逐个数）：**DLL 的自研依赖集合 ⊆ {`MahoCore.dll`}；EXE 的自研依赖集合 ⊆ {`MahoCore.dll`, `MahoRuntime.dll`}** ——
即任何插件都不可能被别的插件「链接进来」（`NONE` = 零违规）。

| 二进制 | 依赖 |
| --- | --- |
| `MahoCore.dll` | `KERNEL32` + CRT（**零工程内依赖**：它是唯一的根） |
| `MahoRuntime.dll` | `MahoCore.dll` + `KERNEL32` + CRT |
| `Render.dll` | `MahoCore.dll` + `KERNEL32` + CRT（`shaderc_combined(d)` 静态吸进来，**没有** `shaderc*.dll`） |
| `AssimpImporter.dll` | `MahoCore.dll` + `KERNEL32` + CRT（`assimp` + `zlibstatic` 静态吸进来，**没有** `assimp*.dll`） |
| `MahoScene3DDemo.exe` / `MahoEditorApp.exe` | `MahoRuntime.dll` + `MahoCore.dll` + `KERNEL32` + CRT（**没有**任何业务插件 DLL） |

### 26.5 红线

| 检查 | 结果 |
| --- | --- |
| `build/runtime/bin` 里的 `*Editor*` / `*Assimp*` | **0 个**（runtime 预设仍在 configure 阶段跳过 6 个 Editor-only 插件，`AssimpImporter` 连 `add_subdirectory(ThirdParty/assimp)` 都不进） |
| `build/editor/bin` 里的 `*Editor*` / `*Assimp*` | 正常存在（`AssimpImporter.dll` + 6 个 Editor 插件 + `MahoEditorApp.exe`） |
| 每个自研模块都带 `GlobalNewOverride.obj` | **runtime 28/28 × 3 格，editor 35/35 × 2 格**（逐 `.obj` 数过） |
| 跨插件 `.lib` 导入 | 全 5 格 **0 条**（154 个二进制逐个 `dumpbin`：DLL 132 + EXE 22） |
| `Engine/Core`+`Engine/Runtime` 体量 | **45 个文件**（原 38 + 7 个 B3 新文件）；本轮基线见 `build/redline_b3_after.sha256`（45 行，相对路径，供 B4 对比） |
| 三方依赖 | `Engine/Core/Memory/*` 只 include 标准库 + `<Core/Base/{Export,Fatal}.h>`；**零 `Windows.h`**（`_aligned_malloc` 走 `<malloc.h>`），零三方 |

---

## 27. 踩坑记录（本轮真实发生、已修的）

### 27.1 Shipping 的 `C4189`：B2 记过的坑，B3 又踩了一次

`Free()` 里 `const EMemoryTag Tag` / `const std::size_t Requested` 只在 `#if MAHO_WITH_STATS` 分支里被
`RecordRelease` 用到；Shipping 把它编译掉，变量立刻变成「已初始化但未引用」，两条 `C4189` 让「0 Warning」
失守。修法与 B2 §16.1 完全一致：在 `#else` 里补 `(void)Tag; (void)Requested;`。
> 教训：**任何只被统计/日志使用的局部量，都要给 `#else` 留一条 `(void)` 引用**。

### 27.2 「arena 恰好一次分配、恰好 80000 字节」是假的（Debug 的容器代理）

`std::vector<uint64_t, TFrameAllocator<uint64_t>>` 一次 `reserve(10000)` 在 Release 里确实只有一次
`allocate(10000)`；但 **Debug（`_ITERATOR_DEBUG_LEVEL == 2`）会让每个容器额外分配一个 16 字节
`_Container_proxy`，而它是 through 同一个 allocator 分配的**。所以「恰好一次 / 恰好 80000」在两格 Debug 里
必然失败（实测 `allocs=2`、`used=80016`）。
> 修法不是放宽成 `>= 0`，而是把断言改成三句更本质的话：**至少一次**分配 / 字节数 ≥ 负载 /
> 字节数 < 负载 + 256（开销是常量级、不是每元素），再加一句「**每一帧复用后字节数完全相同**」——
> 后者比原来的「恰好一次」更强，因为它在三种配置里都成立且覆盖了「每帧形状一致」。

### 27.3 `TestUIPluginStandalone` 的并发夹具有个前置状态竞态（1/12 概率）

现象：跑 `MahoSandbox` 十几次会偶发 2 条失败 —— `UI: 4 writers + 4 readers over 200 iterations never
produced a torn snapshot` 与 `every concurrent snapshot succeeded`。
根因**不在 `UI.dll`**（它的读写都在同一把 `std::shared_mutex` 下，快照是整树拷贝）：读者的断言要求
「每个快照都是一棵 1…8 个 `row` 节点的纯文本树」，但并发段开始时视图里还留着前面发布的 **7 节点混合树**
（`Button`/`Checkbox`/`CollapsingHeader`…）。4 个写线程里只要有一个抢在第一个读者之前完成第一次
`UpdateViewTree` 之前，读者就会看到一个「合法但不满足本断言前提」的初始树 → 判为 torn。
> 修法：在起线程**之前**发布一棵与写者同形状的种子树（1 个 `row` 节点），于是断言重新只描述「写者会不会
> 撕裂」这件事。修完 12 + 30 次复跑 0 失败。**这类「夹具的初始状态不满足断言语义」的偶发失败，靠加锁是修不掉的。**

### 27.4 `GlobalNewOverride.cpp` 绝对不能在同一个目标里出现两次

`target_sources()` 加两次（或者既在 `Engine/Core/CMakeLists.txt` 的 `SOURCES` 里列一遍、又被
`maho_add_plugin()` 自动附加一遍）会让同一个目标编出两份 `operator new`，链接期直接
`LNK2005: operator new already defined`。所以：**Core 的 CMakeLists 故意不列这个文件**（只留注释），
并且 `maho_attach_global_new()` 自己做了幂等判断（目标属性 + `SOURCES` 扫描）。

### 27.5 验收脚本自己的坑：PowerShell 里 `$Args` 是自动变量

第一次写的矩阵脚本用 `param([string]$Args)` 接收命令行，结果 `Start-Process` 收到的是空参数 —— 于是
`--frames=30 / --frames=10` 全都没传进去，窗口模式的 demo 变成「无限帧循环」，看起来像「B3 把引擎跑挂了」，
白等了 20 分钟。改名 `$Arguments`、并改用 `System.Diagnostics.Process`（异步读流 + `WaitForExit(ms)` 超时）
后，同一批用例 1–8 秒就跑完。
> 教训：**先确认"参数真的传进去了"**（把命令行打印出来），再怀疑引擎。

---

## 28. 复现命令

```powershell
cd Maho

# 1) 五格重新 configure + 全量 --clean-first 编译（每格都看 "0 Error / 0 Warning"）
cmake --preset runtime
cmake --build --preset runtime-debug    --clean-first
cmake --build --preset runtime-release  --clean-first
cmake --build --preset runtime-shipping --clean-first
cmake --preset editor
cmake --build --preset editor-debug     --clean-first
cmake --build --preset editor-release   --clean-first

# 2) 沙盒（B3 的 606 条断言在这里；Debug/Release 1279，Shipping 1278）
.\build\runtime\bin\Debug\MahoSandbox.exe          # -> checks=1279 failures=0
.\build\runtime\bin\Shipping\MahoSandbox.exe       # -> checks=1278 failures=0（统计编译掉）

# 3) 真机（逐格；editor 的 --dump-trace 必须从仓库根目录跑）
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=30 --test-resize
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only      # -> checks=23（含 3 条 frame-arena 断言）
.\build\runtime\bin\Debug\MahoWindowDemo.exe --frames=10
.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace.json
.\build\editor\bin\Debug\MahoEditorApp.exe --headless --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace_headless.json

# 4) 真窗口拖拽压力（1800 帧，编辑器 Debug / Release 各一次）
pwsh -File Scripts\DragResizeStress.ps1
pwsh -File Scripts\DragResizeStress.ps1 -Exe build\editor\bin\Release\MahoEditorApp.exe

# 5) 边界
dumpbin /DEPENDENTS .\build\runtime\bin\Debug\MahoCore.dll          # 只有 CRT + KERNEL32
dumpbin /DEPENDENTS .\build\runtime\bin\Debug\Render.dll           # MahoCore + CRT + KERNEL32（无 shaderc*.dll）
dumpbin /DEPENDENTS .\build\editor\bin\Debug\AssimpImporter.dll     # MahoCore + CRT + KERNEL32（无 assimp*.dll）
Get-ChildItem .\build\runtime\bin -Recurse -File | Where-Object { $_.Name -match "Editor|Assimp" }   # 应为空
(Get-ChildItem .\build\runtime -Recurse -Filter GlobalNewOverride.obj).Count    # 28（每个模块一份）
```

---

## 29. 给后续 B 步骤留下的接口约定

1. **拿裸内存一律走 `FMemory`，不要直接 `_aligned_malloc` / `malloc`**：只有 `FMemory` 会记账、会在
   `SetAllocator` 热切换时保证「谁分配谁释放」。`Engine/Core` 里的 `FFrameArena` / `FPoolAllocator` 就是范例。
2. **一帧内用完就扔的东西放 `Host.GetFrameArena()`**：它每帧在回调前被 `Reset()`，稳态 0 次系统分配。
   但**指针只活到下一帧**，所以不要把它存进跨帧对象；跨线程时更不要共享（Arena / Pool 都是单所有者）。
3. **需要「每帧创建+销毁固定尺寸对象」就用 `TPoolAllocator<T>`**：`Create`/`Destroy` 是 O(1)，
   `Reset()` 会在不还 Chunk 的前提下回收全部块。
4. **新增可执行文件必须 `maho_attach_global_new(<exe>)`**：`maho_add_plugin()` 的自动附加只覆盖插件，
   EXE 是手写的 `add_executable`。少一个模块 = 一个模块的 C++ 堆和别人的不同 = 静默堆损坏。
5. **不要试图 hook `malloc/free`**：三方库里 `malloc`/`free` 成对出现的路径本来就没问题，接管它们只会把
   CRT 自己的内部分配卷进来。B3 的经验是「只接管 C++ 的 new/delete 就够」。
6. **统计是有代价的**：需要看 `CaptureSnapshot()` 就用 `Debug`/`Release`；`Shipping` 里它按设计返回全零
   （零原子开销）。因此任何「断言统计真的动了」的测试都必须用 `!KMemoryStatsEnabled || ...` 括起来。
7. **`EMemoryTag` 只能追加**：它是 `FMemorySnapshot::Tags` 的下标，插一个值就等于把历史账本整体错位。

---

# B4 — RHI / Render 工业上限补完（可释放几何池 + Compute / SSBO / StorageImage + GPU Timestamp）

## 30. TL;DR — B4 一句话结论

**`RHI` 与 `Render` 一次性补齐了现代 GPU 渲染底座缺失的三块能力，且 Desktop（Vulkan 1.3 + Synchronization2 + DynamicRendering）与 Mobile（Vulkan 1.1 legacy `vkCmdPipelineBarrier` + `VkRenderPass`）两档同步实现：①「可释放几何句柄池」`DestroyMeshGeometry` + 代次安全槽位复用，让 `RenderKit::ReleaseAssetMirror` 在资产 `Unloading` 时真正销毁 Vertex/Index 显存缓冲（这是 Step 4.4 遗留的唯一真泄漏）；② Compute Shader 全链路 —— `FRHIComputePipelineHandle` 独立句柄类型 + SSBO + Storage Image + `Dispatch` + `PushComputeConstants` + `BufferBarrier` / `CopyBuffer` / `ReadbackBuffer`，Set 0 四个固定分组（UBO 0..3 / 采样 4..7 / SSBO 8..11 / 存储图像 12..15）在图形与计算管线上共用同一张布局；③ GPU Timestamp 剖析 —— 每 Ring Slot 一个 `VkQueryPool(TIMESTAMP)`，RDG 每个 Pass 写一对 Start/End（End 用 `bottomOfPipe`），上一轮该 Slot 的 Fence 等完后 `vkGetQueryPoolResults` 读回，`IRenderService::GetLastFrameGpuTimings` 输出每个 Pass 的真实 GPU 毫秒耗时（零 `vkDeviceWaitIdle`）。**

真机结果：`MahoRHIDemo` 的一段真实 GLSL Compute Shader（`local_size_x = 64`，读输入 SSBO + PushConstant 乘加、写输出 SSBO 与 StorageImage）经 `CreateComputePipeline → Bind* → Dispatch → BufferBarrier → CopyBuffer → WaitIdle → ReadbackBuffer` 后 **256 个 float 与 CPU 期望值逐位相等**；`MahoEditorApp` 在 `--test-assets` 结束处断言**几何池计数真实下降**（`GetLiveMeshGeometryCount()`）且**被释放的 `MeshId` 解析为空几何**，同时 `GetLastFrameGpuTimings` 返回 **37 帧 × 253 个 Pass** 的真实耗时（总 ~0.73–1.03 ms）；全 5 矩阵 `--clean-first` 全量编译 **0 Error / 0 Warning**，全部真机运行 **0 Failures / 0 Validation Error / 0 Validation Warning**。

---

## 31. 新增 / 修改的文件

### 31.1 RHI（`Plugins/RHI/`）

| 文件 | 改动 |
| --- | --- |
| `Public/RHI/IRHI.h` | `ERHITextureUsage::Storage = 1u << 5`；`ERHITextureState::StorageWrite`（`VK_IMAGE_LAYOUT_GENERAL`）；新 `ERHIBufferState { Undefined, TransferDst, TransferSrc, ShaderRead, StorageReadWrite, VertexInput, IndexInput, UniformRead }`；新 `FRHIComputePipelineTag` + `FRHIComputePipelineHandle`（**独立 8 字节句柄类型**，编译期杜绝把 Compute 管线绑到图形管线）；`FRHIComputePipelineDesc`；Set 0 四个固定分组与 `KMaxUniformBindings / KMaxSampledTextureBindings / KMaxStorageBufferBindings / KMaxStorageImageBindings`；命令列表新增 `BindComputePipeline` / `BindStorageBuffer` / `BindStorageTexture` / `PushComputeConstants` / `Dispatch` / `BufferBarrier` / `CopyBuffer` / `ResetTimestampQueries` / `WriteTimestamp`；`IRHI` 新增 `CreateComputePipeline` / `DestroyComputePipeline` / `ReadbackBuffer` / `GetTimestampPeriodNs` / `GetMaxTimestampQueriesPerSlot` / `ReadFrameTimestamps` |
| `Private/VulkanTypes.h` | `KMaxTimestampQueriesPerSlot = 128`；`ERHITextureUsage::Storage → VK_IMAGE_USAGE_STORAGE_BIT`、`ERHIBufferUsage::Storage → VK_BUFFER_USAGE_STORAGE_BUFFER_BIT`；`ERHITextureState::StorageWrite → GENERAL` 的访问掩码；`FVulkanBufferStateMapping`（**一个 buffer 状态到两套同步方言的映射表**） |
| `Private/VulkanResources.{h,cpp}` | Set 0 描述符布局缓存改成「**四维计数 → `VkDescriptorSetLayout`**」（`u | s<<8 | sb<<16 | si<<24` 的 64 位 key），一把锁只护 `unordered_map`，`vkCreateDescriptorSetLayout` 在锁外建、插入采用 insert-if-absent（输家销毁自己那份） |
| `Private/VulkanCommandList.{h,cpp}` | `BindComputePipeline` + 延迟描述符写（`FlushPendingComputeDescriptors`）、`BindStorageBuffer` / `BindStorageTexture`、`PushComputeConstants`、`Dispatch`、`BufferBarrier`、`CopyBuffer`、`ResetTimestampQueries`（**Mobile 1.1 走 `vkCmdResetQueryPool`**）、`WriteTimestamp`；描述符池配额补 `STORAGE_BUFFER` / `STORAGE_IMAGE` |
| `Private/VulkanRHIModule.cpp` | 每 Ring Slot 一个 `VkQueryPool(VK_QUERY_TYPE_TIMESTAMP, KMaxTimestampQueriesPerSlot)`（队列族 `timestampValidBits == 0` 时留空）；`GetTimestampPeriodNs` 来自 `VkPhysicalDeviceLimits::timestampPeriod`；`ReadFrameTimestamps` 在 `BeginFrameSlot` 等完该 Slot 的 Fence 后 `vkGetQueryPoolResults`（CPU 只读，零 GPU stall） |

### 31.2 Render / RenderKit / 测试

| 文件 | 改动 |
| --- | --- |
| `Plugins/Render/Public/Render/IRender.h` | `EShaderStageType { Vertex, Fragment, Compute }`；`FRDGPassGpuTiming { PassName, DurationMs }`；`IRenderService` 新增 `DestroyMeshGeometry(MeshId)` / `GetLiveMeshGeometryCount()` / `GetOrCreateComputePipeline(Desc)` / `GetLastFrameGpuTimings(vector<FRDGPassGpuTiming>&)` |
| `Plugins/Render/Private/ShaderCompiler.{h,cpp}` | `CompileGlslStageToSpirv(Source, EShaderStageType, OutSpirv)`（`glslc` 语义的 stage 参数化，`CompileGlslToSpirv` 保留为兼容包装） |
| `Plugins/Render/Private/RDGBuilder.{h,cpp}` | 每个 Pass 分配一对 query（`Start = 2*PassIdx`、`End = 2*PassIdx+1`）；帧内**第一条**命令列表开头 `ResetTimestampQueries(0, Capacity)`（**不能 host reset**）；`Begin()` 后 `WriteTimestamp(Start, false)`、`End()` 前 `WriteTimestamp(End, true)`；`CollectGpuTimings` 把 ticks × `TimestampPeriodNs / 1e6` 折算成毫秒 |
| `Plugins/Render/Private/RenderModule.cpp` | 几何池：`FreeMeshIds` 代次安全复用、`DestroyMeshGeometry` 销毁全部 Vertex Stream + Index Buffer 并把 id 归还空闲表（`GetMeshGeometry` 之后返回空几何）；`GetOrCreateComputePipeline` 的内容哈希缓存 + `Shutdown` 统一回收；`PublishGpuTimings` / `GetLastFrameGpuTimings`（读回任务挂在 `Render.ReadGpuTimings`，依赖 Admission） |
| `Projects/DefaultGame/Plugins/RenderKit/Private/RenderKitModule.cpp` | `ReleaseAssetMirror` / `ReleaseAssetMirrors` 在释放网格镜像时**真正调用 `Render->DestroyMeshGeometry(MeshId)`**（内置网格 0/1/2 永不被误删） |
| `Samples/RHIDemo/Private/Main.cpp` | 新增真实 Compute 天花板测试：内嵌 GLSL + 预编译 SPIR-V（343 words，`--target-env=vulkan1.1`）、2 个 SSBO + 1 张 StorageImage + PushConstant、`Dispatch(4,1,1)`、`BufferBarrier`、`CopyBuffer` 到 `GpuToCpu` 缓冲、`ReadbackBuffer` 逐位断言 **256 个 float**、Timestamp 对读回（46 → **59** 条断言） |
| `Samples/EditorApp/Private/Main.cpp` | `--test-assets` 收尾新增几何池断言（释放后 `GetLiveMeshGeometryCount()` 真实下降、释放的 `MeshId` 解析为空几何、内置 0/1/2 存活）；帧循环后新增每 Pass GPU 耗时断言（非空、名字齐全、无 NaN/负值、含 `MeshFeature.DrawMeshes` 与 `UIFeature.DrawUI`、单 Pass < 1 s） |

---

## 32. `IRHI` 新增契约（`Public/RHI/IRHI.h`）

### 32.1 Compute 管线与 Set 0 绑定表

```cpp
using FRHIComputePipelineHandle = TRHIHandle<FRHIComputePipelineTag>;   // 独立类型，8 字节

struct FRHIComputePipelineDesc
{
    std::span<const std::uint32_t> ComputeSpirv;                  // Vulkan 1.1 可接受的 SPIR-V 1.3
    std::uint32_t PushConstantBytes          = 0;
    std::uint32_t UniformBindingCount        = 0;                 // binding 0 .. 3
    std::uint32_t SampledTextureBindingCount = 0;                 // binding 4 .. 7
    std::uint32_t StorageBufferBindingCount  = 0;                 // binding 8 .. 11
    std::uint32_t StorageImageBindingCount   = 0;                 // binding 12 .. 15
    std::string_view DebugName;
};
```

Set 0 是**一张**布局：四个固定分组、每个上限 4，`stageFlags` 同时包含 Vertex / Fragment / Compute，因此同一张 `VkDescriptorSetLayout` 在图形管线与计算管线上都合法 —— 计算 Pass 不需要第二套反射/描述符体系，图形 Pass 也可以直接读写 SSBO。

### 32.2 Buffer 状态与显式屏障

`BufferBarrier(Buffer, OldState, NewState)` 是 buffer 版的屏障：buffer 没有 layout，但**stage/access 依赖不能省**（Compute 写完 SSBO 必须与随后的 `CopyBuffer` 同步，否则在 tile-based 硬件上会读到旧字节）。`ERHIBufferState` 的 8 个值各自带 Sync2 与 legacy 1.1 两套拼写，调用方只写一次。

### 32.3 GPU Timestamp

| 接口 | 语义 |
| --- | --- |
| `GetTimestampPeriodNs()` | `VkPhysicalDeviceLimits::timestampPeriod`（设备不支持时为 0） |
| `GetMaxTimestampQueriesPerSlot()` | 每 Ring Slot 的 query 预算（`128` = 64 个 Pass 的 Start/End） |
| `ResetTimestampQueries(First, Count)` | 在**当前 Slot** 的 query pool 上复位；**Desktop 1.2+ 也走命令流**（见 §37.1） |
| `WriteTimestamp(QueryIndex, bBottomOfPipe)` | `true` 表示等此前记录的命令全部完成后写（Pass 的真实 GPU 驻留时间） |
| `ReadFrameTimestamps(Slot, OutTicks)` | 在 `BeginFrameSlot` 等完该 Slot 的 Fence 后读回**上一轮** ticks；零额外 GPU stall |

---

## 33. Vulkan 后端：Desktop 1.3 与 Mobile 1.1 双档

### 33.1 描述符布局缓存（四维 key）

```cpp
const std::uint64_t Key = static_cast<std::uint64_t>(Uniforms)
    | (static_cast<std::uint64_t>(Sampled) << 8)
    | (static_cast<std::uint64_t>(Storage) << 16)
    | (static_cast<std::uint64_t>(Images) << 24);
```

任何一维都是 0..4，四维各自占一个字节、互不串位。缓存命中走共享锁；未命中时在锁外 `vkCreateDescriptorSetLayout`，再 insert-if-absent（并发输家销毁自己那份）—— 于是「同一形状只有一个布局对象」与「创建不在锁内串行」同时成立。

### 33.2 QueryPool 与复位（Mobile 1.1 的硬约束）

`vkResetQueryPool` 是 **Vulkan 1.2** 的入口，需要 `hostQueryReset` 特性；Mobile 档是 1.1，**只能**在命令流里复位。因此 RDG 把复位放在该帧**第一条**命令列表的开头（`ResetTimestampQueries(0, Capacity)`），既满足 1.1，又保证「复位先于本帧所有时间戳写入」。每 Slot 一个 pool，`BeginFrameSlot` 等 Fence 后 `vkGetQueryPoolResults` 读上一轮 —— 没有 `vkDeviceWaitIdle`。

### 33.3 Buffer 屏障的两套拼写

`FVulkanBufferStateMapping` 每个状态带 `(SrcStage, SrcAccess, DstStage, DstAccess)` 的 Sync2 版与 legacy 版；Desktop 档走 `vkCmdPipelineBarrier2`，Mobile 档走 `vkCmdPipelineBarrier`。上层只有 `BufferBarrier` 一个动词，两档不会分叉。

---

## 34. `IRenderService`：几何池 / Compute PSO / 每 Pass GPU 耗时

```cpp
virtual bool        DestroyMeshGeometry(std::uint32_t MeshId) = 0;                 // 真释放 VRAM
[[nodiscard]] virtual std::size_t GetLiveMeshGeometryCount() const noexcept = 0;   // 显存账本
virtual FRHIComputePipelineHandle GetOrCreateComputePipeline(const FRHIComputePipelineDesc&) = 0;
virtual bool GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const = 0;
```

三条设计点：

1. **`MeshId` 仍是外部轻量 `uint32_t`**（兼容 `EBuiltinMesh::Cube=0/Plane=1/Sphere=2` 与 ECS `FMeshRenderComponent::MeshId`），但内部是「id → 槽位」的代次安全池：销毁把 id 放进 `FreeMeshIds`，下一次 `UploadMeshGeometry` 复用而不是增长；**已释放的 id 解析为空几何**，不会指向已被下一个网格复用的缓冲。
2. **`GetOrCreateComputePipeline` 按内容哈希缓存**（SPIR-V + 四个计数 + 推送常量大小），`Shutdown` 统一回收 —— 一个 Compute Pass 每帧调用它也不会重建 PSO。
3. **`GetLastFrameGpuTimings` 每 Ring 周期发布一帧**（刚被回收的那个 Slot），所以读它永远拿到「一帧前」的完整 Pass 列表，而不是半帧。

---

## 35. `RenderKit`：`Unloading` → 真释放显存

`ReleaseAssetMirror` / `ReleaseAssetMirrors` 在网格镜像上调用 `Render->DestroyMeshGeometry(MeshId)`；内置网格 `0/1/2` 由 RenderKit 自己持有，**永不**被资产事件释放。这条把 Step 4.4 的「只丢映射、显存留到进程退出」变成「引用计数归零 → 顶点/索引缓冲真的销毁」。

---

## 36. 验收

### 36.1 真机断言

| 程序 | 断言 | 结果 |
| --- | --- | --- |
| `MahoRHIDemo`（Desktop 1.3 & Mobile 1.1） | 46 → **59** 条（+13 条 B4）：SPIR-V 合法、GLSL 声明 64 宽工作组、2 SSBO + Readback + StorageImage 创建、输入上传、`CreateComputePipeline` 有效、`timestampPeriod > 0`、每 Slot query 预算 ≥ 2、命令列表获取、compute-only 提交被接受、`ReadbackBuffer` 成功、**256 个 float 逐位相等**、Timestamp 对被读回、耗时为有限非负 | **全部通过**，`computeGpuMs` Desktop 0.0063–0.0122 ms / Mobile 0.0058–0.0068 ms |
| `MahoEditorApp`（4 种开关组合） | 几何池计数在 `ReleaseLoadRequest` + `SyncAssetMirrors` 之后**真实下降**、释放的 `MeshId` 解析为空几何、内置 0/1/2 存活；`GetLastFrameGpuTimings` 非空、每 Pass 有名且有限非负、含 `MeshFeature.DrawMeshes` 与 `UIFeature.DrawUI` | **全部通过**；37 帧 × 253 Pass，总 GPU 0.73–1.03 ms（逐次复跑波动属正常），最慢 Pass 0.0126–0.2617 ms |

### 36.2 全 5 矩阵

| 矩阵 | 结果 |
| --- | --- |
| `runtime` Debug / Release / Shipping | **0 Error / 0 Warning**（`--clean-first` 全量） |
| `editor` Debug / Release | **0 Error / 0 Warning**（`--clean-first` 全量） |

### 36.3 真机数据（本轮与 B5 同一轮回归，完整 48 用例表见 §45.2）

| 运行 | Debug | Release | Shipping |
| --- | --- | --- | --- |
| `MahoRHIDemo --feature-level=desktop --frames=30 --test-resize` | 59 / 0（val 0/0，compute 0.0122 ms） | 59 / 0（0/0，0.0066 ms） | 58 / 0（0/0，0.0119 ms） |
| `MahoRHIDemo --feature-level=mobile …` | 59 / 0（0/0，0.0065 ms） | 59 / 0（0/0，0.0058 ms） | 58 / 0（0/0，0.0062 ms） |
| `MahoEditorApp --feature-level=desktop --frames=40 … --test-assets` | 292 / 0（0/0，37×253 Pass，~0.73 ms） | 292 / 0（0/0，~0.75 ms） | —（editor 无 Shipping 格） |

### 36.4 PE 与红线

- `RHI.dll` 的导入表只有 `vulkan-1.dll + MahoCore.dll + CRT + KERNEL32.dll`；`Render.dll` / `RenderKit.dll` 只有 `MahoCore.dll + CRT + KERNEL32.dll`（逐格数过）。
- `Plugins/RHI/Public/` 与 `Plugins/Render/Public/` **零 `vulkan.h` / 零 `Vk*` 类型**。
- `Engine/Core` + `Engine/Runtime` 45 文件 SHA256 与 `build/redline_b3_after.sha256` **0 差异**。
- `build/runtime/bin` 零 `*Editor*` / `*Assimp*`。

---

## 37. 踩坑记录

### 37.1 Mobile 1.1 没有 `hostQueryReset`，复位必须进命令流

`vkResetQueryPool` 是 1.2 入口。第一版在 `BeginFrameSlot` 里 host reset，Desktop 通过、Mobile 直接 VUID 报错。最终实现：**复位永远在命令流里**（该帧第一条命令列表的开头），两档同一条路径 —— 这同时解决了「复位先于本帧所有时间戳」的排序问题。

### 37.2 描述符布局缓存少一维，Compute 就会拿到「没有 SSBO」的布局

缓存 key 必须是 `(U, S, SB, SI)` 四维。两维（只按 UBO/采样）会让一个 `StorageBufferBindingCount == 2` 的 Compute 管线命中图形管线的旧布局，绑定 SSBO 时是 `VUID-VkWriteDescriptorSet-descriptorType` 而不是「画错」。四维各占一字节后，稀疏组合（如 `(1,0,2,1)`）也各有一份精确布局。

### 37.3 StorageImage 必须显式转 `StorageWrite`（GENERAL）

`VK_IMAGE_LAYOUT_GENERAL` 是唯一允许「同一个 dispatch 里读写同一张图」的布局。省略 `TransitionTexture(..., StorageWrite)` 不会崩，但校验层会报 layout 不符，且部分驱动读出旧内容。Dispatch 之后回读同样要显式屏障。

### 37.4 几何池释放后，`GetMeshGeometry` 必须变空

只把 `MeshId` 放回空闲表、却仍返回旧缓冲，会让下一次 `GetMeshGeometry` 读到「已被销毁的 VkBuffer」—— 一个静默的 use-after-free。实现里 `DestroyMeshGeometry` 清空槽位并让 `GetMeshGeometry(id)` 返回空几何；测试断言的就是这一条（`!IsValid()`）。

### 37.5 内置网格绝不能被资产事件释放

`0/1/2` 由 RenderKit 自己持有（UI 的矩形、地面、天空盒都靠它们）。`ReleaseAssetMirror` 只释放由 `UploadMeshGeometry` 分配出来的 id；测试里专门断言释放后三个内置网格仍然有效。

---

## 38. 给后续 B 步骤留下的接口约定

1. **新 Compute Pass**：`GetOrCreateComputePipeline` 拿句柄 → `BindComputePipeline` → `BindStorageBuffer` / `BindStorageTexture`（注意先 `TransitionTexture(StorageWrite)`）→ `PushComputeConstants` → `Dispatch`；读回前必须 `BufferBarrier(StorageReadWrite → TransferSrc)` + `CopyBuffer` + `TransferDst → ShaderRead`（回读缓冲）。
2. **新增 descriptor 分组**：只往 Set 0 的尾部追加（`KStorageImageBindingBase + KMaxStorageImageBindings` 之后），四个计数各占 key 的一个字节 —— 超过 4 个就要换 key 布局并同步改 `KSet0BindingCount`。
3. **时间戳预算**：`GetMaxTimestampQueriesPerSlot()` 是每 Slot 的总量（128），RDG 按 `2 * PassIdx` 分配；新增「非 Pass」的时间戳要自己拿一段不冲突的区间。
4. **几何 id 生命周期**：`DestroyMeshGeometry` 之后该 id 可以立刻被下一次 `UploadMeshGeometry` 复用，因此调用方**不能缓存**跨帧的 `MeshId` 而不重新查 `GetMeshGeometry`。
5. **两档同步的判据**：任何新屏障都写进 `VulkanTypes.h` 的映射表（一个状态一条），不要在两档各写一份 `if`。

---

# B5 — 纯机制事务撤销框架 + Win32 原生异步目录监视器（M5 底座收官）

## 39. TL;DR — B5 一句话结论

**新增 `Transaction.dll`（`Plugins/Common/Transaction`）与 `FileWatch.dll`（`Plugins/Common/FileWatch`）两块纯机制底座，零三方、零 `Delegate`、零跨插件 `.lib`：`Transaction` 既接受调用方手写的 `FTransactionAction { DoFn, UndoFn }`，也接受**任意已反射结构体的 Before/After 二进制快照差量**——Undo 用 `Archive` 把 Before 反序列化回活对象、Redo 写 After，因此 `FTransformComponent` / `FMaterialAsset` / 测试结构体无需一行手写 Undo 代码就获得多步撤销、嵌套事务合并、`Redo` 栈自动清空、`MaxHistory` 裁剪、无变化差量自动忽略、`Cancel` 逆序回滚、`FScopedTransaction` RAII 未提交自动回滚，以及人类/AI 可审计的 `ExportHistoryJson()`；`FileWatch` 用 Win32 `ReadDirectoryChangesW` + `OVERLAPPED` + 手动重置 `StopEvent` + `CancelIoEx` 在独立轻量线程上异步监听目录（零轮询），路径全程 UTF-8 `char8_t`（非 ASCII 中文目录真机通过），内置按路径防抖（同一文件短时间连写合并成一条 `Modified`，创建后的首写仍报 `Added`），事件带全局单调序号、多消费者各自游标 `ReadEvents` 互不窃取，`Unwatch` / `UnwatchAll` 实测 **0.13–0.33 ms** 返回（5 格逐格测量：`Unwatch` 0.130 / 0.178 / 0.209 / 0.217 / 0.326 ms，`UnwatchAll` 0.065 / 0.097 / 0.120 / 0.121 / 0.205 ms）。两者在沙盒里拼成端到端自动热重载闭环：监听中文目录 → 覆盖磁盘 `.lua` 与 `.masset` → `FileWatch` 捕获 `Modified` → 按捕获到的路径调用 `Script->ReloadModule` 与 `Asset->ReloadAssetAsync` → Lua 返回值 `100 → 200`、资产载荷 `leaf-v1 → leaf-v2` 且收到 `Reloaded` 生命周期事件。**

真机结果：**全 5 矩阵 `--clean-first` 全量编译 0 Error / 0 Warning**，**48 个矩阵用例 × 2 轮 = 96 次可执行文件运行全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning**（沙盒 Debug/Release **1412** 条、Shipping **1411** 条，其中 B5 新增 **133** 条），`dumpbin /DEPENDENTS` 逐格核查 `Transaction.dll` / `FileWatch.dll` **只有 `MahoCore.dll + CRT + KERNEL32.dll`**，`Engine/Core` + `Engine/Runtime` **45 个文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异**，`build/runtime/bin` 零 `*Editor*` / `*Assimp*`。

---

## 40. 新增 / 修改的文件

### 40.1 新增

| 文件 | 作用 |
| --- | --- |
| `Plugins/Common/Transaction/CMakeLists.txt` | `maho_add_plugin(NAME Transaction TYPE Runtime)`；`INTERFACE_DEPS Reflect.Interfaces Archive.Interfaces`、`PRIVATE_DEPS Log.Interfaces`（全是 header-only INTERFACE 目标，零 `.lib`） |
| `Plugins/Common/Transaction/Public/Transaction/ITransaction.h` | **全部公开契约**：`FTransactionAction` / `FTransactionSummary` / `ITransactionService`（19 个纯虚 + 2 个模板糖）/ `FScopedTransaction`（RAII）/ `GetTransactionService()`。只 include `<Reflect/IReflect.h>` + `<Archive/IArchive.h>` + `<Core/Base/TypeToken.h>` + `<Core/Base/UniqueFunction.h>` + 6 个 std 头；**零 `Delegate`、零 `Windows.h`、零 `Kind`** |
| `Plugins/Common/Transaction/Private/TransactionModule.cpp` | `ITransactionService` 实现：两张历史栈 + 显式嵌套层栈；`Cancel` 逆序回滚当前层；提交最外层才入栈并清空 redo；`MaxHistory` 裁剪；反射差量字节相等即忽略；`ExportHistoryJson()`（手写 JSON 转义） |
| `Plugins/Common/FileWatch/CMakeLists.txt` | `maho_add_plugin(NAME FileWatch TYPE Runtime)`；`PRIVATE_DEPS Paths.Interfaces Log.Interfaces`（header-only，零 `.lib`） |
| `Plugins/Common/FileWatch/Public/FileWatch/IFileWatch.h` | **全部公开契约**：`EFileWatchEventType` / `FFileWatchHandle` / `FFileWatchEvent` / `IFileWatchService` / `GetFileWatchService()`。**零 `<Windows.h>`**（只有 `<Core/Module/ServiceRegistry.h>` + 5 个 std 头） |
| `Plugins/Common/FileWatch/Private/FileWatchModule.cpp` | Win32 异步实现：每目录一个线程 + `ReadDirectoryChangesW` + `OVERLAPPED`（`hEvent` = 完成事件）+ `WaitForMultipleObjects(完成, Stop, 防抖超时)` + `CancelIoEx` + 有界事件环；UTF-8 `char8_t` 路径；按路径防抖合并；`Renamed` 的 OLD/NEW 配对 |

### 40.2 修改

| 文件 | 改动 |
| --- | --- |
| `Plugins/Common/CMakeLists.txt` | 追加 `add_subdirectory(Transaction)` 与 `add_subdirectory(FileWatch)`（在 `Archive` 之后，因为 `Transaction` 的公开头 include `<Archive/IArchive.h>`） |
| `Samples/Sandbox/CMakeLists.txt` + `Private/Main.cpp` | 新增 `TestTransactionAndFileWatchPlugin()`（**133 条断言**，1279 → **1412**）；链接 `Transaction.Interfaces` / `FileWatch.Interfaces`；`add_dependencies` 追加两个插件 |
| `Samples/EditorApp/Private/Main.cpp` | `StartupModules` 加入 `"Transaction"` / `"FileWatch"`（**27 → 29**），`InstalledCount` 断言与文件头注释同步 + 2 条新安装断言 |
| `Samples/Scene3DDemo/Private/Main.cpp` | `StartupModules` 加入 `"Transaction"` / `"FileWatch"`（**19 → 21**），`InstalledCount` 断言与文件头注释同步 + 1 条新安装断言 |
| `docs/M5_FOUNDATION_HANDOFF.md` + `README.md` | 补录 B4 章节、新增 B5 章节、B1–B5 五大底座收官总览与沙盒基线 |

---

## 41. `ITransaction` 契约（`Public/Transaction/ITransaction.h`）

### 41.1 值类型

```cpp
struct FTransactionAction
{
    std::string             Description;    // 审计标签
    TUniqueFunction<void()> DoFn;           // 执行 / 重做
    TUniqueFunction<void()> UndoFn;         // 撤销
};

struct FTransactionSummary
{
    std::uint64_t Id = 0;                   // 进程单调，永不复用
    std::string   Label;
    std::size_t   ActionCount = 0;          // 合并了多少条动作
};
```

### 41.2 `ITransactionService`

| 接口 | 语义 |
| --- | --- |
| `BeginTransaction(Label)` | 开启一层；**最外层**才新建事务并取 id / Label，内层只把起始下标压栈 |
| `RecordAction(Action, bExecuteNow = false)` | 记录一条通用命令；`bExecuteNow` 为真时先跑 `DoFn`；**不在事务中则自动作为「一条动作的事务」立即入栈** |
| `RecordReflectedChangeRaw(Target, TypeId, Before, After, FieldHint)` | 记录反射差量；**Before 与 After 字节相等 → 忽略并返回 `false`**；`Reflect`/`Archive` 不在装 → 拒绝（否则会留下一条永远撤销不了的记录） |
| `CommitTransaction()` | 关闭一层；内层只关层，最外层且非空才入栈 + 清空 redo + 裁剪；**空事务丢弃并返回 `false`** |
| `CancelTransaction()` | 关闭**当前层**并按逆序执行该层动作的撤销（外层动作保留） |
| `IsInTransaction()` / `GetNestingDepth()` | 嵌套状态 |
| `Undo()` / `Redo()` | 弹出/压入事务，撤销按**逆序**、重做按**顺序**执行 |
| `CanUndo` / `CanRedo` / `GetUndoCount` / `GetRedoCount` | 栈状态 |
| `SetMaxHistory(N)` / `GetMaxHistory()` | `N == 0` 表示不限制；设置时立即裁剪 |
| `ClearHistory()` | 清空两张已提交栈（未提交事务不受影响） |
| `ListUndoStack()` / `ListRedoStack()` | 值拷贝摘要，**最旧在前**（即 `Undo` 逆序走的方向） |
| `ExportHistoryJson()` | UTF-8 JSON：`maxHistory` / `nestingDepth` / `inTransaction` / `nextTransactionId` / `undoCount` / `redoCount` / `undoStack` / `redoStack` |

### 41.3 模板糖（与 `Reflect` + `Archive` 联动）

```cpp
template <typename T> bool CaptureReflectedBefore(const T& Object, std::vector<std::byte>& OutBefore) const;
template <typename T> bool RecordReflectedChange(T& Object, std::span<const std::byte> BeforeBinary,
                                              std::string_view FieldHint = {});
```

`CaptureReflectedBefore` = `Archive->SerializeRaw(&Object, TypeToken<T>(), Binary, Out)`；`RecordReflectedChange` 现场再序列化一次 After 并转交 `RecordReflectedChangeRaw`。因此「一条命令自动获得多步撤销」的全部代码就是：

```cpp
std::vector<std::byte> Before;
Transaction->CaptureReflectedBefore(Component, Before);
Component.Position = NewPosition;
Transaction->BeginTransaction("Move");
Transaction->RecordReflectedChange(Component, Before, "Position");
Transaction->CommitTransaction();
```

### 41.4 `FScopedTransaction`（RAII）

构造即 `BeginTransaction`（`nullptr` 服务时整体惰性、不报错）；析构时**未 `Commit()` 就自动 `CancelTransaction()`**；`Commit()` / `Cancel()` 后自动解除武装；`IsActive()` 可查询。

---

## 42. 事务语义与实现要点（`Private/TransactionModule.cpp`）

### 42.1 两层结构：显式层栈 + 一张活动事务

```text
Levels          = [0, 2]        // 外层从 0 开始、内层从 2 开始
Open.Actions    = [A, B, C, D]  // 全部动作都在同一张活动事务里（合并）
```

- `BeginTransaction` 只在 `Levels.empty()` 时分配 id / Label —— **内层改名不会污染历史条目**。
- `CommitTransaction` 弹一层；**只要还剩层就只是合并**；只有最外层才 `UndoStack.push_back(Open)`。
- `CancelTransaction` 弹一层，把 `[LevelStart, size)` 的动作**从后往前 move 出来**再执行 —— 外层动作原封不动。

### 42.2 闭包在锁外执行（可重入）

`Undo` / `Redo` / `Cancel` 都是「持锁把动作 move 到局部容器 → 放锁执行 → 再持锁把事务放回另一张栈」。因此撤销回调里再调用本服务（例如「撤销触发的重建又记录了一条」）不会自锁；唯一契约是**不要多线程并发写**（编辑器从 UI 线程驱动），读接口任意线程安全。

### 42.3 反射差量 = 两个二进制快照

```cpp
const bool bUnchanged = (Before.size() == After.size())
    && (Before.empty() || std::memcmp(Before.data(), After.data(), Before.size()) == 0);
```

`Archive` 的二进制后端按字段声明顺序写、字段自带名字与长度，所以「同一个对象两次序列化」是逐字节相同的 —— 用字节相等判「无变化」既准确又零成本。**Undo 永远是「反序列化 Before 进活对象」**，所以含 `std::string` / `std::vector` 的结构体不会被 `memcpy` 出二次释放；`RecordReflectedChangeRaw` 在记录时就要求 `Reflect` 与 `Archive` 都在装（否则将来撤不掉），`Undo`/`Redo` 在**弹出前**再验一次 `Archive` 存在，避免半应用。

### 42.4 `ExportHistoryJson`（AI 可审计）

```json
{
  "maxHistory": 16,
  "nestingDepth": 0,
  "inTransaction": false,
  "nextTransactionId": 18,
  "undoCount": 3,
  "redoCount": 0,
  "undoStack": [{"id": 14, "label": "Move probe", "actions": 1}, ...],
  "redoStack": []
}
```

手写转义（`"` / `\` / 控制字符 → `\u00XX`），不依赖任何 JSON 库；`label` 是唯一来自调用方的字符串，也是审计里最重要的字段。

---

## 43. `IFileWatch` 契约与 Win32 异步实现（`Public/FileWatch/IFileWatch.h`）

### 43.1 值类型

```cpp
enum class EFileWatchEventType : std::uint8_t { Added, Modified, Removed, Renamed };
struct FFileWatchHandle { std::uint64_t Id = 0; /* IsValid() == Id != 0 */ };
struct FFileWatchEvent
{
    std::uint64_t       Sequence = 0;   // 进程单调、> 0
    FFileWatchHandle    WatchHandle{};
    EFileWatchEventType Type = EFileWatchEventType::Modified;
    std::string         Path;           // UTF-8 绝对路径，'/' 分隔
    std::string         OldPath;        // 仅 Renamed
};
```

### 43.2 `IFileWatchService`

`WatchDirectory(VirtualOrPhysicalDir, bRecursive = true, DebounceMs = 30)` / `Unwatch` / `UnwatchAll` / `GetWatchCount` / `ReadEvents(cursor, out)`。目录先经 `GetPaths()->Resolve()`（`Paths` 在装时），再 `std::filesystem::absolute()` + `lexically_normal()`；不存在 → 无效句柄（不抛）。

### 43.3 Win32 异步监听：一个线程、两个事件、零轮询

```text
线程循环：
  ResetEvent(完成事件); Overlapped = {}; Overlapped.hEvent = 完成事件;
  ReadDirectoryChangesW(dir, 64 KB buffer, recursive, filter, &Overlapped)
  WaitForMultipleObjects({StopEvent, 完成事件}, FALSE, 待防抖剩余毫秒 / INFINITE)
    ├─ StopEvent      → CancelIoEx(dir, &Overlapped); GetOverlappedResult(..., TRUE); break
    ├─ 完成事件       → GetOverlappedResult(..., FALSE) → 解析 FILE_NOTIFY_INFORMATION 链 → 合并进防抖表
    └─ WAIT_TIMEOUT   → 防抖窗口到期
  FlushDue(防抖表)   // 到期的按路径发布一条事件
```

四条硬约束：

1. **`OVERLAPPED::hEvent` 必须就是被等待的那个事件**：内核完成时信号的是 `lpOverlapped->hEvent`，另建一个事件去 `WaitForMultipleObjects` 永远不会醒（本轮真实踩过，见 §46.1）。
2. **停止路径必须先 `CancelIoEx` 再 `GetOverlappedResult(..., TRUE)`**：`OVERLAPPED` / 缓冲区在取消的 IO 真正完成后才可以释放，否则是内核还会写的一块已释放内存。
3. **句柄/事件的关闭只在 `join` 之后**：`Stop()` 的顺序是 `SetEvent → CancelIoEx → join → CloseHandle`，所以「退出时挂起」与「释放后内核回调」两头都堵住。
4. **`ReadDirectoryChangesW` 每次完成后重新发起**：一条缓冲区一次完成链，`NextEntryOffset` 走完后重新挂起，事件不丢。

### 43.4 UTF-8 与中文目录

- 打开目录：`CreateFileW(path.wstring(), FILE_LIST_DIRECTORY, FILE_SHARE_READ|WRITE|DELETE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OVERLAPPED)` —— 永远走宽字符，绝不让 `std::filesystem::path(std::string)` 按 ANSI 代码页解释 `中文目录`。
- 通知里的 `WCHAR` 名：`std::wstring → std::filesystem::path → u8string()`，再把 `\` 折成 `/`。
- 事件路径是**绝对路径**（`root / relative` 再 `lexically_normal`），所以消费者可以直接拿它去 `ReloadModule` / `ReloadAssetAsync`。

### 43.5 防抖合并（`Modified` 是最弱信号）

每个监听目录一张 `unordered_map<绝对路径, FPendingEvent{Type, OldPath, FirstSeen}>`：

| 已挂起 | 新到 | 结果 | 理由 |
| --- | --- | --- | --- |
| — | `Modified` | `Modified` | 普通保存 |
| `Added` | `Modified` | **`Added`** | 新建文件的首写不该变成「修改」 |
| `Renamed` | `Modified` | `Renamed` | 改名后的写不改身份 |
| `Added` / `Modified` | `Removed` | `Removed` | 删除是终态 |
| `Removed` | `Added` | `Added` | 删除后重建 = 新文件 |

规则一句话：**只有新事件不是 `Modified` 时才替换挂起类型**。超时取「最老一条的剩余窗口」，窗口内没有新事件就发布一条合并事件 —— 因此没有额外的定时器线程，也没有轮询。

### 43.6 多消费者事件环

容量 `4096`，每条事件在发布时分配 `Sequence = NextSequence++`。`ReadEvents(cursor, out)` 在锁内复制所有 `Sequence > cursor` 的事件并把 `cursor` 推到最后一条 —— 两个消费者各自持有一个 `std::uint64_t`，读到的是同一批事件、同一顺序，谁也吃不掉谁的。

---

## 44. `MahoSandbox::TestTransactionAndFileWatchPlugin()`（133 条断言，1279 → 1412）

| 组 | 覆盖 |
| --- | --- |
| ① 服务探测 + 乱序安装 | 安装前两个服务都是 `nullptr`；`{ "FileWatch", "Transaction", "LuaScript", "Script", "Asset", "Archive", "Reflect", "Name", "Log", "Config", "Paths" }` 的乱序批次被拓扑排序后全部装上；`Asset->Initialize()` 起 IO 线程 |
| ② 通用命令 | 三条命令（隐式一条动作事务）→ 三次 `Undo` 回落、两次 `Redo` 复原；`Undo` 后新提交**清空 redo**；`SetMaxHistory(3)` 后 5 次提交只剩最新 3 条且摘要 `id/label/actions` 正确、id 单调；空历史 `Undo/Redo` 返回 `false` |
| ③ 嵌套 + RAII | 外层 + 内层各记录一条 → **内层 `Commit` 不入栈**、外层 `Commit` 只产生 **1 条** `ActionCount == 2` 的历史；一次 `Undo` 逆序回滚两条、一次 `Redo` 正序重放；`FScopedTransaction` 未 `Commit` 离开作用域 → **自动回滚且不留下历史条目**、`IsInTransaction() == false`；显式 `Commit` 的作用域保留改动；空事务 `Commit` 返回 `false` |
| ④ 反射差量 | 沙盒自己 `TReflectTypeBuilder<FTransactionProbe>` 注册（含 2×`Vec3`、`float`、`std::string`）；两次编辑（Position / Scale+Label+Speed）分别 `CaptureReflectedBefore` + `RecordReflectedChange`；两次 `Undo` 逐字段复原、两次 `Redo` 逐字段重放；**无变化差量被忽略**且不增长历史；`ExportHistoryJson()` 合法非空、含 counts / depth / 每条 label 与 action 数；`ClearHistory` 后两张栈都空；探针类型反注册 |
| ⑤ FileWatch Added + 双游标 | 真机在 `Saved/SandboxTest/B5Watch/<non-ascii>/WatchTest`（**中文目录**）上 `WatchDirectory`；写 `.lua` + 导出 `.masset` → 3 秒内两个**独立游标**都拿到两个 `Added`，游标序列一致、事件数一致；游标已最新的再次 `ReadEvents` 返回空；每条事件 `Sequence > 0`；不存在的目录返回无效句柄 |
| ⑥ 端到端自动热重载 | `LoadModule` 拿到 100；`ScanContentRoot` 索引 1 个 `.masset` + `RequestLoadAsync(Guid)` 得到 `leaf-v1/1`；**磁盘原地覆盖** `.lua`（100→200）与 `.masset`（`leaf-v2/42`）→ 轮询 3 秒内捕获 **`Modified`**（两条路径都用捕获到的路径，不是自己重算的）→ `Script->ReloadModule(捕获路径)` 后脚本返回 **200**、`Asset->ReloadAssetAsync` 后载荷变 **leaf-v2/42** 且收到 `Reloaded`（同一 handle/guid）、`GetState == Ready` |
| ⑦ Removed + 退出时延 | 删除两个文件 → 3 秒内捕获两个 `Removed`；新建第二个监视后 `Unwatch` 实测 **< 20 ms**（5 格实测 0.130–0.326 ms）、重复 `Unwatch` 返回 `false`、`GetWatchCount()` 递减；`UnwatchAll` **< 200 ms**（5 格实测 0.065–0.205 ms）后计数为 0 |
| ⑧ 卸载顺序 | `ReleaseModule` / `ReleaseLoadRequest` / `UnregisterAssetType` / `Asset->Shutdown()` 之后槽位数与 codec 数都为 0；`UninstallAll` 后两个服务与 `Reflect` / `Archive` 全部 `nullptr`；临时目录（含非 ASCII 中文目录）被删除 |

---

## 45. 验收

### 45.1 全 5 矩阵（`cmake --preset runtime` / `cmake --preset editor` 重新 configure + `--clean-first` 全量编译）

| 矩阵 | 结果 |
| --- | --- |
| `runtime` Debug | **0 Error / 0 Warning** |
| `runtime` Release | **0 Error / 0 Warning** |
| `runtime` Shipping | **0 Error / 0 Warning** |
| `editor` Debug | **0 Error / 0 Warning** |
| `editor` Release | **0 Error / 0 Warning** |

### 45.2 真机运行（48 个矩阵用例 × 2 轮 = 96 次，全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning）

> 每个配置的 8 个 runtime 用例（`Sandbox` / `Scene3DDemo` ×3 / `RHIDemo` ×2 / `WindowDemo` ×2）在
> `runtime` 三格各跑一遍 = 24；editor 两格再各跑一遍同一组 8 个 + 4 个 `EditorApp` 组合 = 24 —— 一轮
> **48 次**。首轮验证与 `--clean-first` 重建后的复跑各一轮，共 **96 次**，下表为复跑数据（与首轮完全一致）。

`runtime/bin/{Debug,Release,Shipping}`：

| 运行 | Debug | Release | Shipping |
| --- | --- | --- | --- |
| `MahoSandbox` | **1412 / 0** | **1412 / 0** | **1411 / 0**（统计断言编译掉 1 条） |
| `MahoScene3DDemo --feature-level=desktop --frames=30 --test-hotreload --test-resize` | 150 / 0（val 0/0） | 150 / 0（0/0） | 149 / 0（0/0） |
| `MahoScene3DDemo --feature-level=mobile …`（同开关） | 150 / 0（0/0） | 150 / 0（0/0） | 149 / 0（0/0） |
| `MahoScene3DDemo --headless --feature-level=desktop …`（同开关） | 140 / 0（0/0） | 140 / 0（0/0） | 139 / 0（0/0） |
| `MahoRHIDemo --feature-level=desktop --frames=30 --test-resize` | 59 / 0（0/0） | 59 / 0（0/0） | 58 / 0（0/0） |
| `MahoRHIDemo --feature-level=mobile …` | 59 / 0（0/0） | 59 / 0（0/0） | 58 / 0（0/0） |
| `MahoWindowDemo --cli-only` | 23 / 0 | 23 / 0 | 23 / 0 |
| `MahoWindowDemo --frames=10` | 26 / 0 | 26 / 0 | 26 / 0 |

`editor/bin/{Debug,Release}`：

| 运行 | Debug | Release |
| --- | --- | --- |
| `MahoSandbox` | **1412 / 0** | **1412 / 0** |
| `MahoEditorApp --feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=…` | 292 / 0（0/0，traceEvents **474**，GPU 37×253 Pass ~0.73 ms） | 292 / 0（0/0，~0.75 ms） |
| `MahoEditorApp --feature-level=mobile` + 同一组开关 | 272 / 0（0/0，~0.82 ms） | 272 / 0（0/0，~0.79 ms） |
| `MahoEditorApp --headless --feature-level=desktop --frames=40` + 同一组开关 + trace | 280 / 0（0/0，traceEvents 474，~0.74 ms） | 280 / 0（0/0，~0.81 ms） |
| `MahoEditorApp --headless --feature-level=mobile --frames=40` + 同一组开关 | 260 / 0（0/0，~0.88 ms） | 260 / 0（0/0，~0.84 ms） |
| `MahoScene3DDemo`（editor 格，三种开关组合） | 150 / 150 / 140，全部 0 失败（0/0） | 同左 |
| `MahoRHIDemo`（editor 格，Desktop + Mobile） | 59 / 59，0 失败（0/0） | 59 / 59（0/0） |
| `MahoWindowDemo --cli-only` / `--frames=10` | 23 / 26，0 失败 | 23 / 26 |

`--dump-trace` 两份落盘 **46 221 / 46 298 字节**，`[FAIL] Chrome Trace JSON written` 一次未出现。

### 45.3 PE 导入表（`dumpbin /DEPENDENTS`，5 个配置逐个查）

| DLL | Debug | Release / Shipping |
| --- | --- | --- |
| `Transaction.dll` | `MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32` | `MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-{runtime,heap,math,locale,string}-l1-1-0, KERNEL32` |
| `FileWatch.dll` | 同上 | 同上（Shipping 少 `heap` / `locale`） |

零 `Reflect.dll` / `Archive.dll` / `Paths.dll` / `Log.dll` —— 两个插件的所有跨插件能力都走 `GetService<T>()` 运行期解析。

### 45.4 红线

| 检查 | 结果 |
| --- | --- |
| `Engine/Core` + `Engine/Runtime` SHA256 | **45 个文件，0 差异**（与 `build/redline_b3_after.sha256` 逐文件比对；`Engine/` 下最新 mtime 为 17:29:28，早于本轮开工 20:51） |
| `build/runtime/bin` 里的 `*Editor*` / `*Assimp*` | **0 个** |
| 三方依赖 | 两个新插件只 include 标准库 + `<Core/...>` + `<Log/ILog.h>` / `<Paths/IPaths.h>` / `<Reflect/IReflect.h>` / `<Archive/IArchive.h>`；`FileWatch` 的 `Windows.h` 只出现在 `Private/*.cpp`，`Public/FileWatch/IFileWatch.h` 里 **0 次** |
| 命名 | 两个插件的公开头文件与实现**零 `Kind`**（一律 `Type`）、零 `Delegate`、零宏 |

---

## 46. 踩坑记录（本轮真实发生、已修的）

### 46.1 `OVERLAPPED::hEvent` 不是你随便建的那个事件 —— 监听「成功启动但一条事件都没有」

第一版把完成事件单独 `CreateEvent` 并 `WaitForMultipleObjects` 等它，`ReadDirectoryChangesW` 也返回成功，监听日志正常，但**永远收不到 `Added`**（沙盒里 6 条相关断言全红）。原因：内核完成时信号的是 `lpOverlapped->hEvent`，不是「另一个你顺手传进等待数组的事件」。修法就一行 —— 每次发起读之前 `Overlapped.hEvent = OverlapEvent`（并且 `Overlapped = {}` 后再赋值，别把它清零了）。

> 教训：**异步 IO 的完成信号属于 `OVERLAPPED`，不属于调用者。** 任何「我把句柄/事件传进去就行」的直觉，在 Win32 overlapped 模型里都要重新对一遍文档。

### 46.2 `Log` 的模块依赖里还有 `Config`

第一版沙盒批次写的是 `{ FileWatch, Transaction, LuaScript, Script, Asset, Archive, Reflect, Name, Log, Paths }`，`InstallBatch` 直接报 `module 'Log' missing dependency 'Config'` —— `KLogDependencies = { "Paths", "Config" }`。补上 `Config` 就好。

> 教训：**批次里要装谁，就去读它的 `K*Dependencies` 数组**，不要按「它只依赖 Log」这种印象写。

### 46.3 防抖的合并方向决定 `Added` 会不会被吃掉

一次「创建 + 首写」会在一个完成链里给出 `FILE_ACTION_ADDED` + `FILE_ACTION_MODIFIED`。若按「后到者胜」合并，消费者只会看到 `Modified`，`Added` 永远不出现。最终规则是「**`Modified` 是最弱信号**」：新事件是 `Modified` 时保留已挂起类型，其它事件才替换。

### 46.4 撤销回调必须能重入 —— 动作要在锁外执行

第一版 `Undo()` 在持有 `std::mutex` 时直接调用调用方的 `UndoFn`。只要那个回调（例如「撤销触发的属性重建」再 `RecordAction` 一条）就会自锁。最终实现把动作 `move` 到局部容器、**放锁执行**、再持锁把事务放到另一张栈上；`Cancel` 同理（每层的动作先整段 move 出来再逆序执行）。

### 46.5 反射差量必须在「弹出前」验证 `Archive` 还在

`Undo` 先弹栈再执行，若此时 `Archive` 已被卸载，事务就「弹出了但没有撤销」—— 历史永久错位。实现里在**弹出之前**检查 `ContainsReflectedAction(entry) && GetArchiveService() == nullptr` → 直接 `false` 返回，栈保持原样。

### 46.6 Shipping 里日志一编译掉，`(void)` 就又要补

`Startup` 里的 `bReflect` / `bArchive` 只用于日志，Shipping 下 `MAHO_LOG_INFO` 展开成 `((void)0)`，因此两条 `(void)` 是必须的（B2/B3 同一个坑第三次踩到）。

### 46.7 `InstalledCount()` 断言再次成为红灯

`EditorApp` 断言 27、`Scene3DDemo` 断言 19。加两个插件后立刻失败 —— 这依旧是**测试硬编码**，不是功能回归；已同步为 29 / 21，并各补一条「两个新插件确实在装」的断言（这样断言的本意才成立）。

---

## 47. 复现命令

```powershell
cd Maho

# 1) 五格重新 configure + --clean-first 全量编译（每格都应 0 Error / 0 Warning）
cmake --preset runtime
cmake --build build/runtime --config Debug    --clean-first
cmake --build build/runtime --config Release  --clean-first
cmake --build build/runtime --config Shipping --clean-first
cmake --preset editor
cmake --build build/editor  --config Debug    --clean-first
cmake --build build/editor  --config Release  --clean-first

# 2) 沙盒（B5 的 133 条断言在这里；Debug/Release 1412，Shipping 1411）
.\build\runtime\bin\Debug\MahoSandbox.exe          # -> checks=1412 failures=0
.\build\editor\bin\Debug\MahoSandbox.exe

# 3) 真机（逐格；editor 的 --dump-trace 必须从仓库根目录跑）
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=desktop --frames=30 --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=mobile  --frames=30 --test-resize
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only
.\build\runtime\bin\Debug\MahoWindowDemo.exe --frames=10
.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace.json
.\build\editor\bin\Debug\MahoEditorApp.exe --headless --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace_headless.json

# 4) 边界
dumpbin /DEPENDENTS .\build\runtime\bin\Debug\Transaction.dll   # 只应有 MahoCore + CRT + KERNEL32
dumpbin /DEPENDENTS .\build\runtime\bin\Debug\FileWatch.dll     # 同上
Get-ChildItem .\build\runtime\bin -Recurse -File | Where-Object { $_.Name -match "Editor|Assimp" }   # 应为空
```

---

## 48. B1–B5 五大底座总览（M5 收官）

| 步骤 | 交付物 | 一句话机制 | 对外接口 | 依赖纯度 | 验收基线 |
| --- | --- | --- | --- | --- | --- |
| **B1** | `Plugins/Common/VFS`（`VFS.dll`） | 优先级挂载表 + `Physical` / `Memory` / `.mpak` / `Custom` 四后端；路径穿越在进后端前拒绝；`.mpak` 每次全量读做 FNV-1a64 校验 | `IVirtualFileSystem`（`GetVFS()`） | `Paths` / `Log` include-only | 沙盒 `TestVFSPlugin` 108 条 |
| **B2** | `Plugins/Common/Reflect` + `Archive`（`Reflect.dll` / `Archive.dll`） | 零宏 `TReflectTypeBuilder<T>` 声明字段（偏移实测、兼容非标准布局）；`"MARC"` 二进制 + RFC-8259 JSON 双后端，按字段名自描述、`SchemaVersion` 演进 | `IReflectRegistry` / `IArchiveService` | `Reflect` 只依赖 `Log`；`Archive` 只 include `Reflect` 头 | 沙盒 `TestReflectAndArchivePlugin` 81 条 |
| **B3** | `Engine/Core/Memory` + 全进程 `operator new` | `FMemory`（可插拔 `IMalloc` + Tag 记账）+ 每帧 O(1) 归零 `FFrameArena` + O(1) 复用 `FPoolAllocator`；每个自研 DLL/EXE 编译同一份 `GlobalNewOverride.cpp` | `FMemory` / `FFrameArena` / `TPoolAllocator<T>` / `Host.GetFrameArena()` | 引擎内核，零三方 | 沙盒 `TestMemoryFoundation` 606 条 |
| **B4** | `Plugins/RHI` + `Plugins/Render` 工业上限 | 可释放几何句柄池（真释放 VRAM）+ Compute / SSBO / StorageImage 全链路 + 每 Ring Slot `VkQueryPool(TIMESTAMP)` 的每 Pass GPU 耗时（Desktop 1.3 & Mobile 1.1 同步） | `IRHI`（Compute / BufferBarrier / Timestamp）/ `IRenderService`（`DestroyMeshGeometry` / `GetLastFrameGpuTimings`） | 零 `vulkan.h` 泄漏到公开头；`Render` 只 include `RHI` 头 | `RHIDemo` 46 → 59 条；`EditorApp` 几何池 + GPU 耗时 |
| **B5** | `Plugins/Common/Transaction` + `FileWatch`（`Transaction.dll` / `FileWatch.dll`） | 通用命令 + 任意已反射对象的 Before/After 差量（`Archive` 快照）+ 嵌套合并 / 逆序回滚 / RAII / 历史裁剪 / JSON 审计；Win32 `ReadDirectoryChangesW` + `OVERLAPPED` 异步目录监听 + 按路径防抖 + 多消费者游标 | `ITransactionService`（+ `FScopedTransaction`）/ `IFileWatchService` | 两插件都只有 `MahoCore + CRT + KERNEL32`；`IFileWatch.h` 零 `Windows.h` | 沙盒 `TestTransactionAndFileWatchPlugin` 133 条（含端到端自动热重载） |

**五步共同的四条纪律**（后续 B 步骤重复适用）：

1. **引擎核心零业务**：`Engine/Core` 与 `Engine/Runtime` 在本轮**一行未改**（45 文件 SHA256 0 差异）。
2. **插件之间只共享头文件**：跨插件能力一律经 `GetService<T>()` 在**调用时**解析，`.cplugin` / `maho_add_plugin` 的依赖只提供 include 路径，因此 `dumpbin /DEPENDENTS` 永远只有 `MahoCore + CRT + KERNEL32`。
3. **可选即探测**：`GetVFS()` / `GetReflectRegistry()` / `GetArchiveService()` / `GetPaths()` 返回 `nullptr` 是**合法状态**，消费者必须有一条「没装也照常工作」的路径（这也是沙盒里所有精简安装测试的前提）。
4. **可观测性即接口**：多消费者游标（VFS 的事件、`Asset` 生命周期、`Transaction` 的 JSON、`FileWatch` 的事件环）代替 `Delegate`，任何下游都能自己决定读多少、什么时候读。