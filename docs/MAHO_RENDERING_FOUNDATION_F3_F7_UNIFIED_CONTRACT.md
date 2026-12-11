# 渲染地基 F3–F7 终局统一契约与修正单（无过渡壳版）

> **状态**：权威契约（Supersedes F3 v0 / F4 / F6 / F7 既有设计稿中的冲突与过渡性条款，2026-12-10）。
> **目标**：按 `AGENTS.md` 的 **R0 固化原则**，一次性把 F3（编译收口）、F4（变体模型）、F6（Runtime/Compiler 拆分）、F7（离线 Cook + Ship SPIR-V-Only）对齐到**同一套终局骨架**。
> **核心纪律**：绝不为"先交差"造将来必删的过渡 API（不在 `IRenderService` 加 5 个注定删掉的虚函数；不放行 Runtime 依赖 `*.Compiler.Interfaces`；不建 21 个碎片 `*Compiler.dll`；不把材质离线 cook 与 PSO 打包留到空白区）。

---

## 零、为什么需要这份统一契约

前四份单阶段设计稿各自做了扎实的 UE 5.6 蒸馏，但拼到一起暴露了 **5 处跨阶段"甩锅/过渡壳"** 与 **3 处口径冲突**：

1. **F3 先塞 `Render`、F6 再全量重迁**：F3 在 `IRenderService` 新加 5 个虚函数、把 130 个调用点迁到 `Render->AcquireShaderProgram(...)`，F6 又要删掉这 5 个虚函数、再把 130 个调用点改第二遍成 `IShaderProgramLibrary`。
2. **F6 门禁开后门**：允许 Runtime target 依赖 `*.Compiler.Interfaces`，导致业务插件满仓写 `if (GetShaderProgramCompiler())`。
3. **21 个生产者的 GLSL 与程序注册表互相踢皮球**：F7 要全局程序注册表（甩给 F2），F6 只拆 `Render`/`Material` 两个单体、把其余 21 个 `maho_embed_shaders` 甩给 F7 且提议拆成 21 个 `*Compiler.dll` + 手工 `StartupModules`。
4. **`.mmat → FMaterialCooked` 掉进真空带**：F6 证明没有材质 cook 工厂场景跑不了 ship、把活划给 F7a；但 F7 设计稿没有定义 `FMaterialCooked` 二进制格式、序列化校验与 `MahoShaderCook` 材质烘焙路径。
5. **F4 没沉成引擎级通用框架、F7 退化为录制驱动**：F4 只做 `GPUDriven` 私有 draw 家族并把其余 6 个变体家族拖到 F4.1，导致 F7 不得不把 `--keyset`（录制）当主路径而非全量推导；同时 F7 把 `F5` PSO 打包/预热从 `maho ship` 漏掉，给 G6 留了降级后门。

本文把以上 5 项 + 3 项跨文档冲突 + 4 项门禁漏洞一次性拍平，作为后续所有 F3/F4/F6/F7 执行器任务单的**最高约束**。

---

## 一、终局模块拓扑与依赖反转（零后门）

### 1.1 全仓只有 3 个核心新增插件 + 1 个聚合 Shader Catalog 机制

**废除**"21 个 `<Name>Compiler.dll`"与"先塞 `Render` 再搬走"的过渡方案。终局模块结构如下：

| Target | 目录 | `TYPE` | 进 Ship | 职责 | 严禁出现 |
|---|---|---|---|---|---|
| `ShaderProgram` | `Plugins/ShaderProgram/` | `Runtime` | ✅ | `FContentHash128`（唯一 SHA-256）、`EShaderStageType`、`EShaderPlatformType`、`FProgramKey`、`FShaderDefine`（内联 token）、通用变体框架 `ShaderVariantDomain.h`、`FShaderLibrary`（`MHSL` 读写格式与只读加载）、`IShaderProgramLibrary`、`IShaderFallbackCompiler` 回调契约 | GLSL 文本、shaderc、`FShaderProgramDesc` 装配实现、`Render`、`Material` |
| `ShaderProgramCompiler` | `Plugins/ShaderProgramCompiler/` | `Compiler` | ❌ | `FShaderProgramDesc` 装配实现、唯一 `shaderc` TU、内存 LRU + 磁盘 DDC（`/Saved/ShaderDDC`）+ in-flight 去重、`MahoShaderLibrary` 写出器、`ShaderCatalog` 聚合注册表；启动时向 `IShaderProgramLibrary` 注册 fallback | 任何运行期渲染/业务状态 |
| `Material` | `Plugins/Material/` | `Runtime` | ✅ | `MaterialId` / instance / 参数 SSBO 环 / bindless / PSO / `RegisterCookedMaterial(FMaterialCooked)` / `.mcmat` 只读解码 | emitter / analyzer / template / 源 `.mmat` codec / DDC / `<Render/IRender.h>` |
| `MaterialCompiler` | `Plugins/MaterialCompiler/` | `Compiler` | ❌ | 源 `.mmat` 解析、静态分析、布局冻结、置换枚举、GLSL 发射、调用 `IShaderProgramCompiler` 编译并产出 `FMaterialCooked`（`.mcmat`） | 运行期注册表、参数上传、PSO 创建 |
| `Render` | `Plugins/Render/` | `Runtime` | ✅ | RDG、命名 RT、顶点工厂、PSO 录制/回放（`< 1.5 MB`） | shaderc、任何 `CompileGlsl*`、`K<X>Glsl` |

### 1.2 依赖反转规则（一刀切，无例外）

```
MahoCore
   ▲
  RHI
   ▲
ShaderProgram (Runtime)  ◄──────────────  ShaderProgramCompiler (Compiler)
   ▲                                          ▲         ▲
   ├── Render (Runtime)                       │         │ (对象/静态聚合 21 个生产者的 ShaderCatalog)
   ├── GPUDriven / VSM / WorldFX / ...        │    EngineShaderCatalog / ProjectShaderCatalog
   └── Material (Runtime)  ◄──────────────────┼──  MaterialCompiler (Compiler)
```

**强约束（configure 期 `MahoPlugin.cmake` 硬报错，无豁免）**：
1. **任何 `TYPE Runtime` target 禁止将任何 `TYPE Compiler` target 或其 `*.Interfaces` 列入 `DEPS` / `INTERFACE_DEPS` / `PRIVATE_DEPS`。**（废除原 F6 §4.1 "允许 Runtime 引用 `*.Compiler.Interfaces`"的后门。）
2. **Runtime 业务代码只面对一个入口**：`GetShaderProgramLibrary()->AcquireProgram(Id, Stage, Defines, OutBlob)`（以及 `Resolve` / `Acquire(Key)`）。业务代码**永远不写** `if (GetShaderProgramCompiler())`、**永远不传** GLSL 文本或 `FShaderProgramDesc`。
3. **开发期现编回退采用依赖反转**：
   - `ShaderProgram` 公共头仅暴露极简纯虚回调 `IShaderFallbackCompiler`（声明在 `ShaderProgram.Interfaces`，零 Compiler 依赖）：
     ```cpp
     // Plugins/ShaderProgram/Public/Shader/IShaderProgramLibrary.h
     class IShaderFallbackCompiler
     {
     public:
         virtual ~IShaderFallbackCompiler() = default;
         [[nodiscard]] virtual bool ResolveAndCompile(
             FProgramId Id,
             EShaderStageType Stage,
             std::span<const FShaderDefine> Defines,
             EShaderPlatformType Platform,
             FProgramKey& OutKey,
             FShaderBlobView& OutBlob,
             std::string* OutDiagnostic = nullptr) = 0;
     };
     ```
   - Dev/Editor 宿主加载 `ShaderProgramCompiler` 后，其 `Startup()` 调 `GetShaderProgramLibrary()->RegisterFallbackCompiler(this)`，`Shutdown()` 注销。
   - 材质同理：`Material` 公共头定义 `IMaterialFallbackCompiler`，Dev/Editor 加载 `MaterialCompiler` 时反向注册；Ship 宿主没有安装任何 Compiler，回调指针天然为 `nullptr`。
   - **Ship 下（`MAHO_SPIRV_ONLY=1`）**：`RegisterFallbackCompiler` 与回退分支被 `#if !MAHO_SPIRV_ONLY` 彻底裁掉，任何 miss 直接 `MAHO_FATAL`。

### 1.3 21 个生产者的 Shader Catalog：CMake 声明式聚合（零手工列表、零碎片 DLL）

**废除**"建 21 个 `<Name>Compiler.dll` + 手工维护 21 行 `StartupModules`"的方案。改为 CMake 原生声明式机制 `maho_register_shader_catalog`：

```cmake
# 例：Plugins/GPUDriven/CMakeLists.txt
maho_register_shader_catalog(
    OWNER   GPUDriven
    LAYER   Engine                               # Engine | Project（严格遵守 R2 五层边界）
    GLSL_DIRS Private/Shaders                    # 自动走 maho_embed_shaders，仅暴露给 Catalog Compiler TU
    CATALOG_SOURCES Private/GPUDrivenShaderCatalog.cpp
    CATALOG_DEPS    GPUDriven.Interfaces ShaderProgram.Interfaces
)
```

工作原理：
1. **源级归属清晰**：每个生产者仍在自己目录维护 `Private/Shaders/*.glsl` 与 `Private/*ShaderCatalog.cpp`（里面实现 `void Register<OWNER>ShaderCatalog(IShaderProgramRegistry&)`，登记该模块全部 `FShaderProgramDesc` 与变体枚举器）。
2. **构建期自动聚合**：
   - CMake 全局收集所有 `LAYER Engine` 的 catalog，生成单个自动注册文件 `Generated/RegisterEngineShaderCatalogs.generated.cpp` 并编入 `ShaderProgramCompiler`（或其唯一伴生 `EngineShaderCatalog` 静态/对象库）；
   - 所有 `LAYER Project`（如 `Projects/DefaultGame/Plugins/*`）聚合到 `ProjectShaderCatalog`（单个 `TYPE Compiler` DLL，不反向污染 Engine 层，遵守 R2）。
   - **永远不需要手工维护 21 个 DLL 和 21 行 `StartupModules`**；新插件调用一次 `maho_register_shader_catalog` 即自动进入 dev fallback 与 `MahoShaderCook` 全量枚举。
3. **编译期物理隔离（G-C 升级）**：
   - `maho_register_shader_catalog` 生成的 `.glsl.h` **只**加入对应 Compiler Catalog 的 PRIVATE include 路径，**根本不加入 Runtime target 的 include 路径**；
   - 迁移期未迁完的旧目标继续用 `maho_embed_shaders` + `#if !MAHO_BUILD_SHIPPING || defined(MAHO_COMPILER_MODULE)`；迁完一个删一个，终局 `maho_embed_shaders` 在 Runtime target 上调用数归零。

---

## 二、唯一 Key 体系、唯一哈希与唯一磁盘缓存

彻底消除 F3 / F6 / F7 三份文档中关于 `ProgramKey`、`MaterialKey`、`MaterialDDC`、`ToolchainId` 的分歧。

### 2.1 全仓唯一 128-bit 哈希与完整性校验

- 把 `Plugins/Material/Public/Material/MaterialShaderABI.h` 里的 SHA-256 实现上提至 `Plugins/ShaderProgram/Public/Shader/ContentHash.h`（`FContentHash128` / `FContentHasher` / `FContentHash256`）。
- `FMaterialHash128` / `FMaterialHasher` 变为 `using` 别名（零 ABI 破坏）。
- **`ShaderLibrary.bin` 与 `.mcmat` 的头校验与节校验统一使用 SHA-256 截断 64-bit（`Hash64`）**，不再用 32-bit FNV-1a 校验几十 MB 二进制资产。

### 2.2 唯一 `FProgramKey` 公式（内容寻址、Compiler 侧计算、Runtime 只查表）

```cpp
// Plugins/ShaderProgram/Public/Shader/ShaderProgramKey.h (Runtime header-only)
struct FProgramKey { std::uint64_t High = 0, Low = 0; /* ==, <, IsValid, ToHex */ };
inline constexpr std::uint32_t KProgramKeySchemaVersion = 1u;

// 仅由 ShaderProgramCompiler（含 cook）调用：喂给 shaderc 的同一份装配字节直接决定 Key
// SourceDigest = SHA256_128(AssembledGlslBytes)
// ProgramKey   = SHA256_128(
//     "Maho.ShaderProgram/1"
//   ‖ KProgramKeySchemaVersion (u32)
//   ‖ Stage                    (u8)
//   ‖ Platform                 (u8)   // Vulkan11(SPIR-V 1.3) | Vulkan12(SPIR-V 1.5)
//   ‖ CompilerAbi              (u32)  // shadercVersion(0xMMmmpp) << 8 | optFlagsVersion
//   ‖ ToolchainDigest64        (u64)  // shaderc_combined.lib SHA-256 高 64 位（缓存 mtime/size，换 SDK 自动失效）
//   ‖ SourceDigest             (16 B) // 装配后的 GLSL 字节摘要（已包含全部 Defines 与 .block 文本）
// )
```

**关键定案（拍平三方分歧）**：
1. **不重复哈希 `Defines` 或 `EnvironmentHash`**：装配后的 GLSL 字节已经包含所有 `#define`、`layout(binding/offset)` 与材质模板头；直接对喂给 `shaderc` 的同一份字节算 `SourceDigest`，在数学上杜绝 "Defines 与装配文本漂移"。
2. **Runtime 绝不复算 `FProgramKey`**：`FProgramKey` 的计算函数放在 `ShaderProgramCompiler`；Runtime 仅在 `ShaderProgram` 里持有 `FProgramKey` 值类型、并从 `ShaderLibrary.bin` 查表。
   - **内置程序**（引擎/项目固定程序）：运行期调 `Resolve(Id, Stage, Defines) → Key`（查库内目录段），再 `Acquire(Key) → FShaderBlobView`。
   - **材质程序**：**废除 F7 §5.4 另造 `MaterialKey` 的设计**。`FMaterialCooked` 的每条 `FMaterialPassProgram` 直接存储 cook 算出的 `VertexKey` / `FragmentKey` / `ComputeKey`（均为标准 `FProgramKey`），运行期材质拿到 cooked 记录后直接 `Acquire(Key)`，**不走目录、不维护第二套 key**。
3. **目录键补齐 `Stage`**（修补 F7 §4.1 漏洞）：
   ```cpp
   // 32 B / 条，按 (IdHash, DefinesHash, Stage) 严格升序；cook 期强制断言无哈希碰撞
   struct FShaderLibraryCatalogEntry
   {
       std::uint64_t IdHash;       // SHA256_64("MahoProgramId", Id)
       std::uint64_t DefinesHash;  // SHA256_64("MahoDefines", sorted (Name, Value))
       FProgramKey   Key;          // 16 B
       // Stage 进排序键：由于 IdHash+DefinesHash 占 16 B + Key 16 B = 32 B，
       // 直接把 Stage(u8) 混入 IdHash 的输入："MahoProgramId" ‖ Stage(u8) ‖ Id，
       // 或扩展条目至 40 B 显式存 Stage(u8)+Reserved[7]（优先后者：40 B 显式可审计，Python 可直接打印 Stage）。
   };
   ```
   **定案**：`FShaderLibraryCatalogEntry` 采用 **40 B 显式字段**（`IdHash(u64) + DefinesHash(u64) + Key(16B) + Stage(u8) + Reserved[7]`），按 `(IdHash, Stage, DefinesHash)` 严格升序，零隐式编码，A11 Python 脚本可直接完整审计。

### 2.3 唯一磁盘缓存（ShaderDDC）：只属于 `ShaderProgramCompiler`

- 沿用 `MSPV` 容器（v2，校验和升级为 SHA-256 截断 64-bit），目录 `/Saved/ShaderDDC/<32-hex>.mspirv`，带内存 LRU（默认 256 MiB）+ **in-flight 同 key 去重** + 坏块自动重编自愈。
- **彻底删除 `MaterialDDC`**，不再保留两套磁盘缓存（推翻 F7 §5.4 "保留 `MakeStageDdcKey`"）。
- **dev 现编与 `MahoShaderCook --reuse` 共享同一套 ShaderDDC 后端**：cook 增量复用无需另写一套缓存读写，既可 `--reuse=<prev.bin>` 也可直接挂载 `--ddc-dir=<dir>`。
- **`MahoGamePlayer`（Ship）永不写 ShaderDDC**：挂载 `/Saved` 仅服务于游戏存档与 F5 PSO Cache，不作为 F3 的 "ship 跑 ShaderDDC" 验收项。

---

## 三、引擎级通用变体框架与全变体覆盖（F4 终局形态）

**废除**"F4 只做成 `GPUDriven` 私有头文件，把 Decal / MegaLights / VG / SurfaceCache / Water / Foliage 推给 F4.1"的偷懒切法。

### 3.1 沉淀到 `ShaderProgram` 层的通用机制（满足 R0 自检 #3）

新增 `Plugins/ShaderProgram/Public/Shader/ShaderVariantDomain.h`（header-only，Runtime 可编，零 GLSL 依赖）：

- **通用声明式轴表**：`FAxisDesc{ AxisIndex, Name, ValueCount, bInterface }` + `consteval MakeAxisTable(...)`（校验完整、连续、无重复）。
- **通用 `consteval MakeAxisUsageTable(...)`**：强制每个 `ShaderType` 声明对全部轴的 `Consumed` / `NotApplicable(Why)`，新增轴漏填直接编译失败（G4）。
- **通用合法性结果**：`EVariantLegalityType{ Legal, IllegalByDesign, IllegalOnPlatform }` + `Reason` 静态字符串。
- **通用混合基数枚举器**：`EnumerateVariantDomain(Domain, OnCandidate)`，严格固定顺序，供 Sandbox 覆盖测试与 `MahoShaderCook --enumerate` 共用。
- **通用强门禁测试模板（补齐 G4 漏洞）**：
  - **单轴覆盖断言**（G5a）：每条轴的每个取值至少出现在一个合法组合中；
  - **单轴敏感性断言**（G5b，**新增硬门禁**）：凡在 `AxisUsageTable` 标为 `Consumed` 的轴，全合法集中必须存在至少一对"仅该轴取值不同"的组合，其产出（`Defines` / `Layout` / `PipelineState` / `Legality`）确实不同；否则测试直接失败（彻底封死"填了 `Consumed` 但函数压根没读"的造假）。
  - **组合上限断言**（G8）：每个 Domain 强制绑定静态上限常量。

### 3.2 全变体家族接入计划（在 F7 Ship 前 100% 收齐，零野生 `#define`）

| 批次 | 接入家族 | 说明 |
|---|---|---|
| **F4a** | `GPUDriven` Draw 家族（14 轴：DrawVertex / DrawFragment / DepthVertex） | 按原 F4 计划完成 16,384 位型逐字节对账与 `KDrawVariant*` 清零；并在 P0 可达性审计后，在 **F4a.2** 收敛动态顺延 binding slot 与 `ShadowAtlas`/`SunShadow` 双轨历史债务（标注明确收敛点，不无限期搁置） |
| **F4b** | 其余全部含编译期变体的内置家族：`GPUDriven.Decal`、`GPUDriven.MegaLights`、`GPUDriven.VgClosedLoop`、`SurfaceCache.Relight`、`WorldFX.Water`、`WorldFX.Foliage`、`WorldFX.Terrain`、`VSM.Allocator` 等 | 复用同一套 `ShaderVariantDomain.h` 逐插件接入；完成后**全仓所有内置 shader 100% 可由裁决器枚举**，全仓业务 `.cpp` 中手写 `#define` 拼接归零 |

> **关键收益**：F4b 完成后，`MahoShaderCook` 对引擎内置 shader **100% 走 `--enumerate` 推导驱动**，`--keyset` 降级为**覆盖率对账与回归审计工具**（断言 `RecordedKeySet ⊆ EnumeratedLibrary`），彻底消除"录像没走到就 ship 崩溃"的结构隐患。

---

## 四、补齐真空带：材质离线 Cook（`.mmat → FMaterialCooked`）

补全原 F6 与 F7 之间缺失的材质烘焙链路。

### 4.1 产物格式：`FMaterialCooked`（`.mcmat` 容器，magic `MHMC`，version 1）

落盘位置：作为普通内容资产随内容打包进 `Content.mpak`（与源 `.mmat` 同路径同主名，扩展名 `.mcmat`，如 `Materials/M_Metal.mcmat`；**ship 包的 `Content.mpak` 中禁止包含任何源 `.mmat` 文本，仅含 `.mcmat` 与实例 `.mmatinst`**）。

```cpp
// Plugins/Material/Public/Material/MaterialCookedFormat.h (header-only, 逐字段定宽读写，禁 memcpy struct)
// Header (64 B):
//   Magic = 'MHMC' (u32), Version = 1 (u16), HeaderBytes = 64 (u16),
//   MaterialAbiVersion (u32), PlatformCount (u32),
//   ContentHash (16 B = FContentHash128),
//   PayloadBytes (u64), PayloadHash64 (u64 = SHA256_64), Reserved[16]
//
// Body:
//   - FMaterialStaticMeta: BlendMode, ShadingModel, bTwoSided, bMasked, Analysis flags, GlobalConstants
//   - FMaterialParamLayout: 参数名/类型/偏移/默认值/贴图槽（按偏移升序，确定性编码）
//   - PlatformTable[PlatformCount]: 按 EShaderPlatformType 升序，每平台一组 PassPrograms：
//       { EVertexFactoryType, EMaterialPassType, bBindless,
//         VertexKey(FProgramKey), FragmentKey(FProgramKey), ComputeKey(FProgramKey),
//         UniformBindings, SampledBindings, StorageBindings }
```

装载校验（任一失败在 ship 下 `MAHO_FATAL`）：
1. `Magic / Version / MaterialAbiVersion / PayloadBytes / PayloadHash64` 校验；
2. 当前运行平台必须存在于 `PlatformTable` 中；
3. 每一条非空 `VertexKey` / `FragmentKey` / `ComputeKey` **必须在启动时已加载的 `ShaderLibrary.bin` 中存在**（`Acquire(Key)` 校验），把"材质与 ShaderLibrary 不同步"提前到加载即炸，绝不拖到首帧绘制。

### 4.2 `MahoShaderCook` 统一 CLI（内置程序 + 材质资产一站式烘焙）

补全 F7 §9.1 缺失的材质参数，一份工具、一次构建产出两类关联产物：

```text
MahoShaderCook
  --platform=Vulkan11[,Vulkan12]                必填（可多值）
  --revision-file=<build>/Generated/MahoShaderRevision.txt   必填
  --out-library=<ShaderLibrary.bin>             必填（内置程序 + 全部材质 SPIR-V 统一入库、统一去重）
  --out-manifest=<ShaderVariant.manifest.jsonl> 默认 <out-library>.manifest.jsonl
  --enumerate                                   主路径：枚举全部已注册内置 ShaderCatalog + F4 变体域
  --content-dir=<World/ProjectDir>              可选（项目出包必填）：扫描全部 .mmat / 世界清单，
                                                调用 MaterialCompiler 生成 .mcmat 并将材质 SPIR-V 并入库
  --out-cooked-materials=<dir>                  配合 --content-dir 输出 .mcmat 镜像树（供打入 Content.mpak）
  --verify-keyset=<ShaderKeySet.txt>            可选审计：断言录制集合 ⊆ 本次产出的 ShaderLibrary
  --ddc-dir=<dir> / --reuse=<prev.bin>          增量复用（共用 ShaderDDC 后端）
  --jobs=<N>                                    并行编译（输出严格确定性排序）
```

### 4.3 `ProjectImporter` 双路径收口

`Projects/DefaultGame/Plugins/ProjectImporter/Private/WorldAssets.cpp`：
- **Ship 构建（`MAHO_SPIRV_ONLY=1`）**：只读 `.mcmat`，调用 `IMaterialService::RegisterCookedMaterial(...)`；遇到缺失 `.mcmat` 或只剩源 `.mmat` → `MAHO_FATAL`。
- **Dev/Editor 构建**：优先读 `.mcmat`（若存在且内容哈希匹配源 `.mmat`），否则经由 `IMaterialService` 的反向注册 fallback（`IMaterialFallbackCompiler`）从源 `.mmat` 即时编译并注册。`ProjectImporter` 自身**零处** include `MaterialCompiler.Interfaces`。

---

## 五、补齐 G6 闭环：F5 PSO Cache 接入 `maho ship`（零降级后门）

**废除** F7 §12 "若回放未开，A6 退化为‘零编译’"的后门。`maho ship` 流水线终局必须同时闭环 **G5（SPIR-V-Only）** 与 **G6（首帧零编译零建管线）**：

```text
maho ship
  ├─ (0) 确认 editor 构建存在（ShaderProgramCompiler / MaterialCompiler / ProjectShaderCatalog / MahoShaderCook.exe）
  ├─ (1) MahoShaderCook --enumerate --content-dir=<Project> --platform=...
  │        → ShaderLibrary.bin + ShaderVariant.manifest.jsonl + CookedMaterials/*.mcmat
  ├─ (2) [可选校验 / 预录] 使用刚产出的 ShaderLibrary.bin 运行 MahoAgentHost --headless 跑录制脚本
  │        → 产出同源 PipelineCache.bin（含 F5 PSOKeySet + VkPipelineCache）与 ShaderKeySet.txt
  │        → 断言 ShaderKeySet ⊆ ShaderLibrary.bin（覆盖率 100%）
  ├─ (3) cmake --build --preset runtime-shipping --target MahoGamePlayer
  ├─ (4) 按 ModuleManifest.json (type == Runtime) 拷贝 Runtime DLL 到 dist/<Game>/
  ├─ (5) 拷贝 ShaderLibrary.bin 与 PipelineCache.bin 到 dist/<Game>/（exe 同级）
  ├─ (6) 打 Content.mpak（收录 CookedMaterials/*.mcmat，禁止任何源 .mmat / .glsl）+ verifyMpak
  └─ (7) 终局红线审计（全部硬失败，零跳过）：
           - dist 无 *Compiler*.dll、无 .glsl/.ush、无源 .mmat；
           - 每个 dist DLL dumpbin /DEPENDENTS 仅 MahoCore + CRT + KERNEL32；
           - Render.dll < 1.5 MB、Material.dll < 0.25 MB；全 dist DLL 字符串扫描 0 处 shaderc / glslang / "#version "；
           - ShaderLibrary.bin revision == Shipping 二进制 KShaderRevision；
           - PipelineCache.bin 存在且 PSOKeySet 非空；
           - MahoGamePlayer.exe --version 必须输出 shaderMode=spirv-only。
```

运行期启动（`MahoGamePlayer`）：
1. 加载 `<exeDir>/ShaderLibrary.bin` 并全量校验；
2. 挂载 `Content.mpak` 并加载 `.mcmat`（所有 `FProgramKey` 校验命中）；
3. 进关卡前加载 `<exeDir>/PipelineCache.bin` 并执行 F5 `Prewarm`（首帧渲染前完成本关卡子集）；
4. 终局验收 A6：**工厂场景 `miss=0` + 首帧 `vkCreateGraphicsPipeline=0` + 0 validation + PSNR ≥ 55 dB**。

---

## 六、唯一执行路线（消除重复搬迁，可最大程度并行）

取代原先互相打架的四套分期，合并为 **6 个顺序清晰的里程碑（M0–M5）**：

| 里程碑 | 内容（对应原 F 编号） | 前置 | 并行策略 | 硬退出判据 |
|---|---|---|---|---|
| **M0 · 骨架与通用地基** | ① `cmake/MahoPlugin.cmake` 新增 `TYPE Compiler` + `ModuleManifest.json` + **严禁 Runtime 依赖任何 Compiler（含 Interfaces）**；② 新建 `Plugins/ShaderProgram/`（`ContentHash.h`、`ShaderPlatform.h`、`ShaderProgramKey.h`、`ShaderVariantDomain.h`、`ShaderLibraryFormat.h`（40 B catalog + SHA256_64 校验）、`IShaderProgramLibrary.h`（含 `IShaderFallbackCompiler`））；③ 新建 `Plugins/ShaderProgramCompiler/`（迁移 `ShaderCompiler.cpp` + shaderc + `ShaderProgramCacheCore`（LRU + in-flight + `/Saved/ShaderDDC`）+ `FShaderLibraryBuilder`）；④ `MaterialShaderABI.h` 别名化复用 `ContentHash.h` | F2 当前批提交（`Render/ShaderProgramDesc.h` 稳定） | **可先于 F2 收尾启动**（纯新增目录 + CMake，零冲突） | 5 预设 0/0；`Render.dll` < 1.5 MB（shaderc 已剥离）；Sandbox 纯 CPU 用例全绿（库读写/校验/缓存/LRU/in-flight/key golden）；configure 负向门禁生效（Runtime 依赖 Compiler.Interfaces 必报错） |
| **M1 · 聚合 Catalog 与 130 点一次性收口**（合并原 F3 + F6.2/6.4 引擎侧） | ① 落地 `maho_register_shader_catalog` 宏与自动聚合代码生成；② 130 个调用点**一次性直接迁到** `IShaderProgramLibrary::AcquireProgram(Id, Stage, Defines)`，对应的 `.glsl` + `FShaderProgramDesc` 迁进各模块 `Private/*ShaderCatalog.cpp`；③ 删除 `IRenderService::CompileGlsl*` 与 `MaterialDDC`；④ 添加 configure 期文本门禁 | F2 47/47 完成 + M0 | 6 个业务批次写集互不重叠，可并行 fanout | 全仓 `CompileGlslStageToSpirv` / `CompileGlslToSpirv` 业务调用 = 0；`Render.dll` 零 GLSL；Dev 运行冷/热两次启动第二次 `compiled=0`；工厂/默认场景 PSNR ≥ 55 dB；0 validation |
| **M2 · 通用变体框架与全变体接入**（原 F4a + F4b） | ① `FShaderDefine` 内联 token + `Defines` part 生效；② F4a：`GPUDriven` Draw 14 轴接入 `ShaderVariantDomain.h`、16,384 位型逐字节对账、删 `KDrawVariant*`、P0 可达性审计后收敛动态 slot / CSM+VSM 双轨；③ F4b：Decal / MegaLights / VG / SurfaceCache / Water / Foliage / Terrain / VSM Allocator 全部接入 `ShaderVariantDomain.h` | M1 | F4a 完成后 F4b 按插件并行 | `KDrawVariant` / `DefinesNotAssembled` / 手写 `#define` 拼接全仓 = 0；G1–G8 + **G5b 单轴敏感性**全绿；工厂/默认截图逐字节一致 |
| **M3 · Material 拆分与 `.mcmat` 烘焙**（合并原 F6.3 + 材质 Cook） | ① 拆出 `Plugins/MaterialCompiler/`（emitter / analyzer / template / codec / CPU math / fallback）；② `Material` 剥离 `<Render/IRender.h>` 依赖，新增 `.mcmat` 解码与 `RegisterCookedMaterial(FMaterialCooked)`；③ `ProjectImporter` 接入 `.mcmat` 优先 + ship 强制路径 | M1（可与 M2 并行） | 与 M2 写集几乎不重叠，可并行 | `Material.dll` < 0.25 MB、零 `<Render/...>`、零 emitter/analyzer 符号；`.mcmat` 往返/篡改单测全绿；工厂场景用 cooked 材质渲染 PSNR ≥ 55 dB |
| **M4 · `MahoShaderCook` 与全量推导**（原 F7-P2/P3） | ① `cmake/MahoShaderRevision.cmake`（单一脚本生成头 + `.txt`，同时预留 per-program catalog 演进位）；② `Tools/MahoShaderCook` 实现 `--enumerate`（内置全量）+ `--content-dir`（`.mmat → .mcmat` + 材质 SPIR-V 入库）+ `--verify-keyset` + `--ddc-dir`/`--reuse` 增量复用 | M2 + M3 | — | 无 GPU 机器两次 cook 产出 `ShaderLibrary.bin` 与 `.mcmat` SHA-256 逐字节相同；库中 SPIR-V == Dev 现编 SPIR-V；工厂录制 `ShaderKeySet ⊆ EnumeratedLibrary` 差集为空 |
| **M5 · Ship SPIR-V-Only 强制与 G6 闭环**（原 F6.5 + F7-P4/P5） | ① 关闭 `MAHO_BUILD_COMPILER` 在 `runtime` 预设的默认构建（删除迁移期开关）；② 打开 G-C（`#if !MAHO_BUILD_SHIPPING \|\| defined(MAHO_COMPILER_MODULE)`）与 `MAHO_SPIRV_ONLY`（G-R `FATAL` + `--version` 自证）；③ 升级 `ship_pipeline.mjs`（manifest allowlist + `MahoShaderCook` + F5 `PipelineCache.bin` 打包 + 全量红线审计）；④ 删除所有 Runtime target 上的旧 `maho_embed_shaders` | M4 | — | 5 预设 0/0；`runtime-shipping` 故意引用 GLSL 必编译失败；删 dist 全部 Compiler DLL 后 `MahoGamePlayer` 跑工厂 `miss=0` + 首帧 `vkCreateGraphicsPipeline=0` + 0 validation + PSNR ≥ 55 dB；删 1 个 key 启动即 `FATAL` |

---

## 七、对四份原计划文档的定点修订清单

本契约生效后，原四份文档按以下映射执行，冲突处一律以本文为准：

| 原文档 | 定点修订项 |
|---|---|
| **F3（编译收口先行设计稿 v0）** | ① 废除 D1（不再进 `Render`），直接按 M0/M1 落入 `ShaderProgram` + `ShaderProgramCompiler`；② 废除 D6 将 `MahoGamePlayer` 跑 ShaderDDC 当验收目标；③ 补齐 `ShaderProgramCacheCore` 作为 `ShaderProgramCompiler` 内部实现并被 `MahoShaderCook` 复用；④ 直接并入本文，不再另起与本文矛盾的独立 F3 过渡稿。 |
| **[MAHO_RENDERING_FOUNDATION_F4_PLAN.md](MAHO_RENDERING_FOUNDATION_F4_PLAN.md)** | ① 轴表/裁决表/枚举器机制上提至 `Plugins/ShaderProgram/Public/Shader/ShaderVariantDomain.h`；② 新增 **G5b 单轴敏感性断言**；③ F4.1（6 个其余变体家族）升级为 **M2/F4b** 必做项（不再无限期延后）；④ P0 审计后在 F4a.2 明确收敛动态顺延 binding slot 与 CSM+VSM 双轨债务。 |
| **[MAHO_F6_MODULE_SPLIT_PLAN.md](MAHO_F6_MODULE_SPLIT_PLAN.md)** | ① 修正 §3.5（L301）：删除"运行期复算 `ComputeProgramKey`"；② 修正 §4.1（L324）：**禁止** Runtime 依赖 `*.Compiler.Interfaces`，改用 §1.2 依赖反转；③ 修正 §5.6 / D7：废除 21 个 `<Name>Compiler.dll`，改用 §1.3 `maho_register_shader_catalog` 聚合机制；④ 删除 F6.2 "先把 F3 塞 Render 再搬"的二次迁移步骤。 |
| **[MAHO_F7_OFFLINE_SHADER_COOK_AND_SPIRV_ONLY_PLAN.md](MAHO_F7_OFFLINE_SHADER_COOK_AND_SPIRV_ONLY_PLAN.md)** | ① 修正 §4.1：`FShaderLibraryCatalogEntry` 扩为 40 B 显式含 `Stage`，头/节校验和改用 SHA-256 截断 64-bit；② 修正 §5.4：废除独立 `MaterialKey` 与保留 `MakeStageDdcKey`，材质通过 `FMaterialCooked` 直接持标准 `FProgramKey`；③ 补齐本文 §四（`.mcmat` 格式 + `MahoShaderCook` 材质烘焙 CLI）；④ 修正 §9.2：`--enumerate` 为主路径、`--verify-keyset` 为审计工具；⑤ 修正 §9.4 / §12：接通 F5 `PipelineCache.bin` 打包与预热，取消 A6 降级后门。 |
| **[MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md](MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md)** | 顶部补充指向本统一契约的声明，同步 M0–M5 执行顺序与总验收口径。 |

---

## 八、仍需架构拍板的 3 个小口径（其余均已拍平）

此前 11 个分散决策经本契约统一后，仅剩 **3 个真正有取舍空间的口径** 需要你确认：

| # | 决策 | 选项 | 推荐 |
|---|---|---|---|
| **Q1** | F4a.2（收敛动态顺延 binding slot & CSM+VSM 双轨）的时机 | ① 在 M2 内做完（先 F4a.1 逐字节等价切轴，紧接 F4a.2 固定 slot + 视觉/PSNR 复验）；② 延到 M5 之后单独一轮 | **①**（在 M4 全量 cook 之前做完，直接大幅压缩合法变体数、提升 SPIR-V 去重率） |
| **Q2** | `F7` ship 下材质（内容 program）miss 的处理 | ① 与内置程序一样 `FATAL`（早炸、防漏 cook）；② 洋红占位 + `ERROR` | **①**（与总计划决策 #5 一致，日志清晰区分 `[Builtin]` / `[Material]`） |
| **Q3** | `KShaderRevision` 粒度 | ① M4 先落全局 `KShaderRevision`（配合 `--ddc-dir` 增量复用，只重编变动 shader），文件头预留字段，后续再演进 per-program；② M4 直接做 build-time `--emit-catalog` 每程序哈希 | **①**（配合统一 ShaderDDC 后增量重编成本已很低，避免在 M4 引入额外构建期主机循环依赖） |
