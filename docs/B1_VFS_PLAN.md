# Maho — 架构底座 B1 执行文档（虚拟文件系统 `Plugins/Common/VFS` + `.mpak` 打包挂载 + `Asset`/`LuaScript`/`Config` 收口）

> **目标**：打造纯机制、零三方依赖的虚拟文件系统插件 **`Plugins/Common/VFS/`（`VFS.dll` + `VFS.Interfaces`）**，支持多挂载点优先级覆盖（`Physical` 物理目录、`Memory` 内存文件系统、`Pak` 只读 `.mpak` 归档包、`Custom` 外部自定义后端）与路径穿越防护，并将 `Asset`、`LuaScript`、`Config` 透明接入 VFS（保留 100% 物理路径向后兼容），打通 **「直接从 `.mpak` 包扫描 `.masset` 依赖树并按 GUID 异步加载 + 直接从 `.mpak` 加载 Lua 脚本」** 的工业级发包闭环。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**（SHA256 逐文件校验 0 差异）；
2. **`Plugins/Common/VFS/` 零三方依赖、零跨插件 `.lib` 导入**：
   - `Public/VFS/IVFS.h` 仅包含 `<Core/Module/ServiceRegistry.h>` 与标准库头（零 `Windows.h`、零 `Delegate`、零 `Kind`）；
   - `CMakeLists.txt`：`PRIVATE_DEPS Paths.Interfaces Log.Interfaces`（均纯头文件）；
   - `dumpbin /DEPENDENTS VFS.dll` 仅含 `MahoCore.dll + CRT + KERNEL32.dll`；
3. **可选依赖不破坏精简测试**：
   - `Asset`、`LuaScript`、`Config` 仅将 `VFS.Interfaces` 加入 `PRIVATE_DEPS`，**不把 `"VFS"` 加入强制模块依赖数组**，运行期通过 `GetVFS()` 探测：当路径以 `'/'` 开头且 `GetVFS() != nullptr` 时走 VFS，否则走原有 `IPaths` / 物理文件系统，既有零 VFS 测试 100% 兼容！
4. **全 UTF-8 路径安全**：所有物理文件路径转换一律走 `char8_t` 区间构造 + `u8string()`（完美支持含非 ASCII 中文路径 路径）；
5. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 构建矩阵（`runtime` D/R/S + `editor` D/R）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Plugins/Common/VFS/CMakeLists.txt`
2. `Plugins/Common/VFS/Public/VFS/IVFS.h`
3. `Plugins/Common/VFS/Private/PakFormat.h`（`.mpak` v1 二进制归档格式读写与 FNV-1a64 完整性校验）
4. `Plugins/Common/VFS/Private/VFSModule.cpp`（`Physical`、`Memory`、`Pak` 三大内置后端 + 多挂载优先级路由 + 去重枚举 + 线程安全 `std::shared_mutex`）

### 修改文件
1. `Plugins/Common/CMakeLists.txt`：追加 `add_subdirectory(VFS)`
2. `Plugins/Asset/CMakeLists.txt` & `Private/AssetModule.cpp`：接入可选 `GetVFS()`（以 `'/'` 开头的虚拟路径支持 `ReadFile`、`WriteFile`、以及 `ScanContentRoot("/...")` 用 `VFS->EnumerateFiles` + `VFS->ReadFileRange` 只读 `.masset` 头索引！）
3. `Plugins/LuaScript/CMakeLists.txt` & `Private/LuaScriptModule.cpp`：接入可选 `GetVFS()`（以 `'/'` 开头的脚本路径支持 `ExecuteFile` / `LoadModule` / `ReloadModule` 直接从 VFS / `.mpak` / `Memory` 读取源码！）
4. `Plugins/Common/Config/CMakeLists.txt` & `Private/ConfigModule.cpp`：接入可选 `GetVFS()`（以 `'/'` 开头的 `.ini` 路径支持 `LoadFile("/Config/...")` 从 VFS 读取！）
5. `Samples/Sandbox/CMakeLists.txt` & `Private/Main.cpp`：新增 `TestVFSPlugin()` 完整单测与 `VFS + Asset + LuaScript + Config` 跨插件 `.mpak` 集成测试
6. `Samples/EditorApp/Private/Main.cpp` & `Samples/Scene3DDemo/Private/Main.cpp`：在 `StartupModules` 加入 `"VFS"`（验证全量安装无冲突、0 回归）
7. `docs/M5_FOUNDATION_HANDOFF.md`（新建，记录 B1→B5 底座交付总账）与 `README.md` 更新。

---

## 2. 精确接口与 `.mpak` 格式设计

### 2.1 `Plugins/Common/VFS/Public/VFS/IVFS.h`

```cpp
enum class EVFSMountType : std::uint8_t
{
	Physical = 0,
	Memory   = 1,
	Pak      = 2,
	Custom   = 3,
};

struct FVFSMountHandle
{
	std::uint64_t Id = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FVFSMountHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FVFSMountHandle&) const noexcept = default;
};

struct FVFSFileInfo
{
	std::string   VirtualPath; ///< 规范化虚拟路径，总是以 '/' 开头、用 '/' 分隔
	std::uint64_t SizeBytes  = 0;
	bool          bReadOnly  = false;
	EVFSMountType SourceType = EVFSMountType::Physical;
	std::int32_t  Priority   = 0;
};

struct FVFSPakEntryInput
{
	std::string            RelativePath; ///< 包内相对路径（不含前导 '/'，如 "Meshes/SM_Cube.masset"）
	std::vector<std::byte> Bytes;
};
```

- **`class IVFSBackend`**（可扩展自定义后端接口）：
  - `GetBackendType() const noexcept -> EVFSMountType`
  - `IsReadOnly() const noexcept -> bool`
  - `Exists(std::string_view RelativePath) const -> bool`
  - `ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const -> bool`
  - `ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes, std::vector<std::byte>& OutBytes) const -> bool`
  - `WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) -> bool`
  - `DeleteFile(std::string_view RelativePath) -> bool`
  - `GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const -> bool`
  - `EnumerateFiles(std::string_view RelativeDir, bool bRecursive, std::vector<std::string>& OutRelativePaths) const -> void`
- **`class IVirtualFileSystem`**（`GetVFS()`）：
  - 挂载管理（高 `Priority` 优先；同 `Priority` 后挂载优先，方便 Patch/Mod 覆盖！）：
    - `MountPhysical(std::string_view MountPoint, std::string_view PhysicalDir, std::int32_t Priority = 0, bool bReadOnly = false) -> FVFSMountHandle`
    - `MountMemory(std::string_view MountPoint, std::int32_t Priority = 0) -> FVFSMountHandle`
    - `MountPak(std::string_view MountPoint, std::string_view PakPhysicalPath, std::int32_t Priority = 0) -> FVFSMountHandle`
    - `MountPakFromBytes(std::string_view MountPoint, std::vector<std::byte> PakBytes, std::int32_t Priority = 0) -> FVFSMountHandle`
    - `MountBackend(std::string_view MountPoint, std::shared_ptr<IVFSBackend> Backend, std::int32_t Priority = 0) -> FVFSMountHandle`
    - `Unmount(FVFSMountHandle Handle) -> bool`
    - `UnmountAll() -> void`
    - `GetMountCount() const noexcept -> std::size_t`
  - 统一虚拟路径读写与枚举（所有虚拟路径自动规范化为 `/a/b/c`，**任何含 `..` 段或空路径直接安全拒绝返回 `false`**，严防路径穿越！）：
    - `Exists(std::string_view VirtualPath) const -> bool`
    - `ReadFile(std::string_view VirtualPath, std::vector<std::byte>& OutBytes) const -> bool`
    - `ReadFileRange(std::string_view VirtualPath, std::uint64_t Offset, std::size_t MaxBytes, std::vector<std::byte>& OutBytes) const -> bool`
    - `ReadTextFile(std::string_view VirtualPath, std::string& OutText) const -> bool`
    - `WriteFile(std::string_view VirtualPath, std::span<const std::byte> Bytes) -> bool`（命中最高优先级的可写挂载点；若无匹配可写挂载点返回 `false`）
    - `DeleteFile(std::string_view VirtualPath) -> bool`
    - `GetFileInfo(std::string_view VirtualPath, FVFSFileInfo& OutInfo) const -> bool`
    - `EnumerateFiles(std::string_view VirtualDir, bool bRecursive, std::vector<FVFSFileInfo>& OutFiles) const -> void`（合并所有匹配挂载点并按规范化虚拟路径去重，高优先级覆盖低优先级）
  - `.mpak` 打包工具：
    - `BuildPakFile(std::string_view DestinationPhysicalPath, std::span<const FVFSPakEntryInput> Entries) const -> bool`
    - `BuildPakBytes(std::span<const FVFSPakEntryInput> Entries, std::vector<std::byte>& OutPakBytes) const -> bool`

### 2.2 `.mpak` v1 二进制归档格式（零三方、O(1) 定位 + 完整性校验）
```text
[Header]
  Magic[4]       = "MPAK"
  Version (u32)  = 1
  Flags (u32)    = 0 (预留未来压缩标志，v1 存原始字节)
  EntryCount(u32)
  TocOffset (u64)
  TocBytes  (u64)

[Payload Region]
  各条目连续原始字节流（8 字节对齐或紧密排列）

[TOC Region at TocOffset]
  重复 EntryCount 次：
    PathLen (u32) + UTF-8 RelativePath
    DataOffset (u64)
    DataSize (u64)
    CompressionType (u32) = 0 (None，为未来 zstd 留接口)
    ChecksumFNV1a64 (u64)
```
- `MountPak` 打开文件后只解析 Header + TOC 常驻内存，读文件时按 `DataOffset + DataSize` 精准 `seekg/read` 并校验 `ChecksumFNV1a64`（任意 1 字节被篡改立刻校验失败拒绝返回！）；`ReadFileRange` 只读 `[DataOffset + Offset, ...)` 区间，供 `Asset::ScanContentRoot` 毫秒级扫包内 `.masset` 头！

---

## 3. 验收清单（全部本机实测）

1. **`MahoSandbox` 新增 `TestVFSPlugin()`（5 矩阵全绿）**：
   - 物理目录挂载（含非 ASCII 中文目录）读写删枚举 + 路径穿越 `"/Content/../secret.txt"` 被拒；
   - `Memory` 挂载点读写删枚举 + 零落盘；
   - **优先级覆盖（Patch / Mod）**：底座 `Priority=0` + 补丁 `Priority=10` 挂载到同一 `"/Game"`，验证同名文件读到补丁内容、枚举去重且保留高优先级元信息、卸载补丁后自动回落底座内容！
   - **`.mpak` 打包、挂载与防篡改**：`BuildPakFile` 生成真实 `.mpak` → `MountPak("/Pak", ...)` 读全量与 `ReadFileRange` 片段校验 → 篡改 `.mpak` 中 1 字节后 `ReadFile` 校验失败返回 `false`；
   - **自定义外部 `IVFSBackend`** 挂载与注销；
   - **跨插件端到端 `.mpak` 集成闭环**：
     - 将一套 `Group -> Leaf` `.masset` 资产树 + 一份 `.lua` 行为脚本 + 一份 `.ini` 配置打进同一个 `.mpak` 并挂载到 `"/Bundle"`；
     - `Asset->ScanContentRoot("/Bundle/Assets")` → `Asset->RequestLoadAsync(GroupGuid)` → `WaitForAll()` 断言**直接从 `.mpak` 零解压加载整棵依赖树成功**；
     - `LuaScript->LoadModule("/Bundle/Scripts/actor.lua")` → `CallMethod` 断言**直接从 `.mpak` 加载并执行 Lua 成功**；
     - `Config->LoadFile("/Bundle/Config/game.ini")` 断言**直接从 `.mpak` 加载配置成功**！
2. **全 5 矩阵重新 configure + 编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
3. **PE 导入表与红线核查**：
   - `VFS.dll`、`Asset.dll`、`LuaScript.dll`、`Config.dll` 均仅 `MahoCore.dll + CRT + KERNEL32.dll`（零跨插件 `.lib`）；
   - `Engine/Core/` 与 `Engine/Runtime/` SHA256 零改动；`build/runtime/bin` 零 `*Editor*` / `*Assimp*`；
4. **全量真机回归**：`MahoSandbox`（×5）、`MahoEditorApp`（Desktop/Mobile/Release/Headless 全开关）、`MahoScene3DDemo`（Desktop/Mobile/Shipping）、`MahoRHIDemo`、`MahoWindowDemo` 全部 **0 Failures / 0 Validation Error / 0 Validation Warning**；
5. 新建 `docs/M5_FOUNDATION_HANDOFF.md` 记录 B1 交付明细并更新 `README.md`。
