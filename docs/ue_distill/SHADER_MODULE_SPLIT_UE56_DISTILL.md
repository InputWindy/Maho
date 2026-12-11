# UE 5.6 Shader／Material 编译期–运行期拆分蒸馏（可执行架构依据）

> **用途**：回答三个工程问题：运行时与编译器在 UE 5.6 里到底怎么分家；cooked 数据凭什么能脱离编译器运行；构建/打包链路靠什么**物理**保证发行包里没有编辑器与编译器。最后给出可直接落到 Maho 的模块、接口、文件与门禁。
>
> **证据基线**：三份只读侦察合并去重——`[A]` Shader 模块拓扑与 cooked shader library；`[B]` Material 运行时／编译器边界；`[C]` 构建规则与发行包过滤。所有行号均来自侦察实读，未做推测补行。
>
> **标记**：`[A]`／`[B]`／`[C]` 表示该事实来自对应侦察记录；`[裁决]` 表示三份记录冲突处，按更具体的源码证据裁决；`[推导]` 表示由已核验事实组合出的工程结论，不是 UE 原文。
>
> **缩写约定**：正文表格为控制宽度使用 `文件名:行号`。每个文件名的完整相对路径见 §8 证据索引，全部以 `Engine/...` 起头；Maho 侧一律仓库相对路径。本文不含盘符、用户名或本机绝对路径。
>
> **边界**：本报告只做源码事实蒸馏与架构映射。**未修改任何源码，未编译，未运行**。

---

## 〇、交叉校验：8 处必须先纠正的口径

> 这一节先读。按错误的名字去 grep、按错误的机制去设计门禁，都会得到“UE 没有这个能力”或“UE 已经帮我挡住了”的假结论。

| # | 侦察记录中的说法 | 更具体的源码证据 | 裁决与影响 |
|---|---|---|---|
| C1 | `[A]`：Developer 宿主类型的模块在 Game 目标下“整体不编译”，故 `ShaderCompilerCommon` 不进包 | 引擎内置模块**没有** `Modules[].Type` 字段。`-AllModules`／安装引擎路径按目录白名单排除 `Source/Editor`、`Source/Developer`（`UEBuildTarget.cs:4403-4414`、`:4417-4424`），单模块由 `PrecompileForTargets` 控制（`ModuleRules.cs:224-250`、`:1838-1857`）。`ModuleHostType.Developer` 的判定（`ModuleDescriptor.cs:700-703`）只作用于在 `.uplugin`／`.uproject` 里显式声明了 Type 的模块 | **结论成立，机制归因错误**。`ShaderCompilerCommon` 确实不进发行包，但不是靠 `HostType.Developer`，而是靠构建图与预编译规则；`ShaderCompileWorker.modules` 里只出现 Editor/Program 目标可作为经验佐证。Maho 不能照抄“目录名即类型”的推断 |
| C2 | 需求与 `[A]` 都提到 `FShaderMapHash`，要求给出“输入清单” | 对 `Engine/Source` 全量 grep `FShaderMapHash` **0 命中**。实际存在的是三个不同层次的字段级哈希：`FMaterialShaderMapLayout::ShaderMapHash`（`MaterialShaderMapLayout.h:42-47`）、`FMaterialShaderMapContent::ShaderContentHash`（`MaterialShared.h:1424`）、`FShaderMapResourceCode::ResourceHash`（`ShaderResource.cpp:232-243`） | **不存在名为 `FShaderMapHash` 的类型**。本报告不使用该名字；“key 口径”按作业键／字节键／库键三层分别写（§3.5）。按此名写代码会得到 0 命中 |
| C3 | `[B]`：运行期不重算 layout，变体裁决只在 cook | layout 枚举器 `FMaterialShaderMapLayoutCache` 位于 `MaterialShader.cpp:2901` 的 `#endif // WITH_EDITOR` **之后**，shipping 二进制里仍有这段代码；只有 shipping 的 `CacheShaders` 用 `bAssumeShaderMapIsComplete` 短路（`MaterialShared.cpp:2883-2888`），非 shipping 才走 `IsComplete` → `AcquireMaterialShaderMapLayout`（`MaterialShader.cpp:3090-3101`） | **“裁决产物在 cook 固化”成立，“运行期完全没有枚举代码”不成立**。正确表述是“代码在、快路径不在”。自研不要把“二进制里有”误读成“运行时会走” |
| C4 | `[A]`：Shipping 下 11 个 `ShaderCompiler/*.cpp` 被删成空 TU；`[C]`：模块根本不被编译 | 模块级：Developer 插件模块不进入构建图（`ModuleDescriptor.cs:704-706` + `UEBuildTarget.cs:4484-4509`）；TU 级：`ShaderCompilerEditor.cpp` 整文件 `WITH_EDITOR`（`:8` 到 `:722`），`ShaderGenerationUtil.cpp` 只剩 `:1-37` 与 `:2288-2310` | **两句话描述不同粒度，均成立**。准确表述：Developer 模块“不存在”；Engine 内编译代码“存在但退化”。这也解释了为什么 UE 仍需函数级宏维护 |
| C5 | `[A]`：`Engine.Build.cs` 不依赖 `ShaderCompilerCommon`，所以编译器不会进 Engine | 依赖声明只能证明“没有显式链接”。UBT 的传递闭包创建路径不调用 `IsCompiledInConfiguration`（`UEBuildTarget.cs:3921-3938`、`:6103`）；类型不符的告警默认 `Warning`（`CppCompileWarnings.cs:1242`），插件模块告警默认 `Off`（`:1254-1255`） | **观察是事实，但不是门禁**。真正的门禁是条件依赖 + 编译宏 + CI 符号扫描（§5）。自研若只靠“没写依赖”就宣布干净，会被一次顺手 `target_link_libraries` 打穿 |
| C6 | 三份记录分别用 `WITH_EDITOR`、`WITH_EDITORONLY_DATA`、`UE_BUILD_SHIPPING`、`WITH_ODSC` 解释“裁掉编译器” | `WITH_EDITOR` 切 TU／函数（`ShaderCompilerEditor.cpp:8`）；`WITH_EDITORONLY_DATA` 切字段与数据（`Shader.h:532-578`、`:916-932`；`HLSLMaterialTranslator.h:67-1552`）；`UE_BUILD_SHIPPING` 切诊断（`Shader.h:2428-2430`；`ShaderCodeLibrary.cpp:63`）；`WITH_ODSC` 允许开发包保留运行期编译（`Engine.Build.cs:499-506`） | **四个宏语义不同，不能互相替换**。尤其 `WITH_ODSC=1` 只出现在非 Editor 且非 Shipping 的 Game 包——所以“包里没有编译器”是 **Shipping 的结论，不是所有 Game 包的结论** |
| C7 | `[A]`：`.ushaderbytecode` 散装文件是三级回退之一；同段注释说它“不再是分发选项” | 三级回退代码保留（`ShaderCodeLibrary.cpp:944-999`）；`:963` 注释原文 “Shader library as a ushaderbytecode file is no longer an option for distribution” | **代码路径存在 ≠ 可发布**。自研只保留一种分发形态（内容寻址容器），loose file 仅限开发期，且必须在打包器里显式拒绝 |
| C8 | 需求与 `[A]`／`[C]` 都使用 “Module Type” 一词 | `ModuleRules.ModuleType` 只有 `CPlusPlus`／`External`（`ModuleRules.cs:108-119`、`:672`）；发行过滤用的是 `ModuleHostType`（`ModuleDescriptor.cs:16-97`、`:689-716`）；target 级是 `TargetType`（`TargetRules.cs:20-46`） | **同名不同物**。§2 表格同时给 `Rules.Type` 与 `HostType` 两列，禁止用 “Module Type” 单指其一 |

**校验口径（可复现）**：

- **同名符号**：全量 grep 为 0 即判“类型不存在”，不接受“可能在别处”的猜测（C2）。
- **判定单点**：`ModuleHostType` 只信 `ModuleDescriptor.cs:689-716`；目录推断只信 `UEBuildTarget.cs:4403-4424`（C1）。
- **写入侧优先**：`bShareCode` 只看 `ShaderMap.cpp:309-313` 的写入，不看读取侧注释（C7 同理：只看打包器循环源，不看目录里有什么）。
- **宏只认边界**：只认 `#if`／`#endif` 起止行，不认文件名（C6）。
- **经验事实与规则分离**：`.modules` 清单是经验事实，不是规则来源（C1）。

---

## 一、结论摘要

1. **第一刀切在“模块宿主类型 × 目标类型”，不在目录名。** `IsCompiledInConfiguration` 是唯一判据（`ModuleDescriptor.cs:601-719`），其中 `case Editor: return TargetType == TargetType.Editor`（`:704-706`）是核心单点；Game/Client/Server 目标下 Editor 模块**根本不进入构建图**，不产 `.obj`／`.lib`／`.dll`。
2. **第二刀切在四个宏，各切一层。** `WITH_EDITOR` 切 TU／函数、`WITH_EDITORONLY_DATA` 切字段、`WITH_ODSC` 切运行期编译能力、`UE_BUILD_SHIPPING` 切诊断。`WITH_ODSC` 在非 Editor 且非 Shipping 的 Game 包里为 1（`Engine.Build.cs:499-506`），因此“包里没有编译器”只在 **Shipping** 成立。
3. **共享 ABI 必须放在最底层共享模块。** `FShaderCompilerInput`／`FShaderCompilerOutput` 住在 RenderCore（`ShaderCompilerCore.h:188`／`:486`），因为 `ShaderCompileWorker` 只链 `RenderCore + RHI + ShaderCompilerCommon + 各 ShaderFormat`，不链 Engine；把这两个结构放编译器模块，SCW 就得链整个引擎。
4. **平台后端是插件 ABI，不是引擎分支。** `IShaderFormat`（`IShaderFormat.h:21`）只接收预处理后的源码并产出字节；Vulkan 后端的 `GetVersion` 把 HLSLCC 与 ShaderConductor 版本混进 key（`VulkanShaderFormat.cpp:69-80`）。
5. **cooked 数据脱离编译器靠“资产只留引用”。** 资产流只序列化 `bool bShareCode` + `FName ShaderPlatformName` + 20 字节 `ResourceHash`（`ShaderMap.cpp:309-373`）；字节码在 `ShaderArchive-*.ushaderbytecode` 或 IoStore 容器里，运行期 `LoadResource(ResourceHash)` 两跳取到 `FRHIShader`。
6. **key 分三层，绝不能混。** L1 作业键是可读字符串（只在 cook/DDC 存在，`ShaderCompilerEditor.cpp:177-210`）；L2 `OutputHash = SHA1(裸字节[0..GetShaderCodeSize()) + ParameterMap)`，**故意排除 optional data**（`ShaderCore.cpp:1396-1412`）；L3 `ResourceHash = SHA1(升序 ShaderHashes[])`（`ShaderResource.cpp:232-243`、`:281-285`）。运行期只读 L3，**不能重算 L1**。
7. **Material 半边：编译产物是 POD，运行期只搬字节。** `FMaterialCompilationOutput` + `FUniformExpressionSet` 的 12 个扁平数组 + `FRHIUniformBufferLayoutInitializer` 是全部跨边界数据（`MaterialShared.h:738-756`、`:760`）；表达式树／IR／translator 全部在 `WITH_EDITOR(ONLY_DATA)` 内，运行期按 `uint16 BufferOffset` 写 UBO（`MaterialShared.h:447-453`、`MaterialUniformExpressions.cpp:1006-1041`）。
8. **变体裁决发生在 cook，不是运行期。** `CreateLayout` 用 `ShouldCompilePermutation` 枚举集合、算 `ShaderMapHash`（`MaterialShader.cpp:2975-3060`）；cooked 资产只存 `CookedShaderMapIdHash`（`:1123-1138`）；运行期只做 `(FHashedName, PermutationId)` 查表（`ShaderMap.cpp:505-542`）。Shipping 用 `bAssumeShaderMapIsComplete` 直接短路完整性检查（`MaterialShared.cpp:2883-2888`）。
9. **构建/打包是六道闸串联，真正“物理”的只有三处。** 类型过滤（不编译）、receipt-only staging（不拷贝）、`.modules + BuildId`（找不到）；`WITH_EDITOR` 的 `#error` 是编译期硬门。其余是语义约束或默认关闭的告警。
10. **对 Maho 的可执行结论：** Runtime DLL 不得链 `shaderc`、不得含 emitter／analyzer／DDC 写侧；cooked 只带 `ProgramKey + SPIR-V + FMaterialParamLayout`；新增 `MAHO_SHIP_SPIRV_ONLY` 作为“只读 SPIR-V、缺即 Fatal”的硬开关；模块类型从 `Runtime｜Editor` 扩为 `Runtime｜Editor｜Compiler`（或等价 `UncookedOnly` 轴）。

---

## 二、UE 5.6 模块拓扑

### 2.1 四个“类型”先分清

| 名字 | 定义位置 | 取值 | 实际作用 | 不用于 |
|---|---|---|---|---|
| `ModuleRules.ModuleType` | `ModuleRules.cs:108-119`、`:672` | `CPlusPlus`、`External` | 决定要不要 UHT、用哪套 include 规则 | 发行包过滤 |
| `ModuleHostType` | `ModuleDescriptor.cs:16-97` | `Runtime`、`RuntimeNoCommandlet`、`RuntimeAndProgram`、`CookedOnly`、`UncookedOnly`、`Developer`、`DeveloperTool`、`Editor`、`EditorNoCommandlet`、`EditorAndProgram`、`Program`、`ServerOnly`、`ClientOnly`、`ClientOnlyNoCommandlet`、`External` | 决定模块能被哪些 target **编译**与**加载** | 代码形态 |
| `TargetType` | `TargetRules.cs:20-46` | `Game`、`Editor`、`Client`、`Server`、`Program` | target 级总开关 | 单模块过滤 |
| `UnrealTargetConfiguration` | `TargetRules.cs` 全局 | `Debug`、`Development`、`Test`、`Shipping` | 优化、诊断、`WITH_ODSC` | 模块是否存在 |

> 下文表格同时给 `Rules.Type` 与 `HostType` 两列，就是为了避免 C8 那个“同名不同物”的坑。

### 2.2 运行时／开发工具模块

| 模块 | 源码路径 | Rules.Type | HostType | 职责 | 进 Shipping 游戏包 | 关键 Build.cs 证据 |
|---|---|---|---|---|---|---|
| **RenderCore** | `Engine/Source/Runtime/RenderCore` | `CPlusPlus` | `Runtime` | 运行时 shader 对象、shader map、code library、编译器共享 ABI | **是** | `RenderCore.Build.cs:12`（Public：RHI、CoreUObject）、`:14`（IncludePath：Shaders、TargetPlatform）、`:17`（Json）、`:19`（BuildSettings）、`:39`（Core、Projects、ApplicationCore、TraceLog、CookOnTheFly）；`:63-66` 仅非 Shipping 加 `ALLOW_SHADERMAP_TRACKING` |
| **Engine** | `Engine/Source/Runtime/Engine` | `CPlusPlus` | `Runtime` | 运行时材质 + 编辑器/cook 侧 shader 作业调度 | **是**（编译代码退化） | `Engine.Build.cs:30`（`PublicIncludePathModuleNames` 含 `Shaders`，只吃头）、`:499-506`（`WITH_ODSC` 判定）；全文件无 `ShaderCompilerCommon` 串 |
| **ShaderCompilerCommon** | `Engine/Source/Developer/ShaderCompilerCommon` | `CPlusPlus` | `Developer`（目录 + 预编译规则） | HLSL→IR/SPIR-V 公共工具，ShaderConductor／SPIRVReflect | **否** | `ShaderCompilerCommon.Build.cs:10-17`（Core、RenderCore、ShaderPreprocessor、TargetPlatform）、`:18-25`（`bCompileAgainstEngine` 时加 FileUtilities）、`:27-31`（Win64/Mac/Linux 加 ShaderConductor + SPIRVReflect）、`:33-36`（Win64 加 ImageHlp.lib） |
| **VulkanShaderFormat** | `Engine/Source/Developer/VulkanShaderFormat` | `CPlusPlus` | `Developer` | Vulkan 后端：HLSL→SPIR-V，版本号进 key | **否** | `VulkanShaderFormat.Build.cs:9`（TargetPlatform 只 include）、`:12`（VulkanRHI 只 include，不链接）、`:14-22`（Core、RenderCore、ShaderCompilerCommon、ShaderPreprocessor、RHI）、`:29-35`（非 Win64/Android/Linux/Mac 时 `PrecompileForTargets = None`） |
| **Shaders** | `Engine/Shaders` | **`External`** | —（纯头文件） | 全部 `.ush` 的 include 根，不产 DLL | **否**（不产二进制） | `Shaders.Build.cs:7-17`；`:12` `Type = ModuleType.External`；`:15-16` 只加 `Public`、`Shared` 两条 include 路径 |
| **ShaderPreprocessor** | `Engine/Source/Developer/ShaderPreprocessor` | `CPlusPlus` | `Developer` | HLSL 预处理（去 `#include`、产 `FShaderPreprocessOutput`） | **否** | 本次未采集到 Build.cs 行号；符号证据见 `ShaderCompilerCommon.Build.cs:10-17` 对其依赖 |
| **TargetPlatform** | `Engine/Source/Developer/TargetPlatform` | `CPlusPlus` | `Developer` | `IShaderFormat` 接口宿主 | **否** | 接口证据 `IShaderFormat.h:21`；Build.cs 行号本次未采集 |

**一条容易被忽略的规则**：`Internal/` 目录不是模块，只是 UBT 自动追加的 include 路径。

```csharp
// ModuleDirectory/Internal 存在且有文件时，自动进 InternalIncludePaths
// Engine/Source/Programs/UnrealBuildTool/Configuration/UEBuildModuleCPP.cs:362-367
DirectoryReference InternalDirectory = DirectoryReference.Combine(ModuleDir, "Internal");
if (DirectoryLookupCache.DirectoryExistsAndContainsFiles(InternalDirectory, SearchOption.AllDirectories))
{
    InternalIncludePaths.Add(InternalDirectory);
}
```

所以 `Engine/Internal/ShaderCompiler/ShaderCompilerInternal.h` 只是 Engine 模块“对外暴露但标记 internal”的一个头，内容仅一个静态入口：

```cpp
// Engine/Source/Runtime/Engine/Internal/ShaderCompiler/ShaderCompilerInternal.h:13-19
class FShaderCompileInternalUtilities
{
public:
    static ENGINE_API void ExecuteShaderCompileJob(FShaderCommonCompileJob& Job);
};
```

### 2.3 Program／Target 侧（真正执行编译与打包的东西）

| 目标／工具 | 路径 | 类型 | 职责 | 进 Shipping 游戏包 | 证据 |
|---|---|---|---|---|---|
| **ShaderCompileWorker** | 源码不在本安装版；二进制 `Engine/Binaries/Win64/ShaderCompileWorker.exe` | Program target | 独立进程执行编译，崩溃隔离 + 并行 | **否** | `Engine/Binaries/Win64/ShaderCompileWorker.modules` 列出 `-Core`、`-RenderCore`、`-RHI`、`-ShaderCompilerCommon`、`-VulkanShaderFormat`、`-ShaderFormatD3D`、`-MetalShaderFormat`、`-ShaderPreprocessor`、`-DerivedDataCache`、`-TargetPlatform`；A 对 `**/*ShaderCompileWorker*` glob 命中 0 个源文件，故这是**产物级证据**，不是源码级 |
| **UnrealEd**（chunk 生成器） | `Engine/Source/Editor/UnrealEd` | Editor 模块 | cook 侧把 shader library 切成 chunk | **否** | `ShaderLibraryChunkDataGenerator.cpp:50`（`GenerateChunkDataFiles`）、`:64-65`（`SaveShaderLibraryChunk`）；注册点 `CookOnTheFlyServer.cpp:8937` |
| **IoStoreUtilities** | `Engine/Source/Developer/IoStoreUtilities` | Developer 模块 | 把 shader 重新分组、解压再压缩进 `.ucas` | **否** | `IoStoreUtilities.cpp:2200-2213`（写 header）、`:2219-2239`（按 group 重压缩） |
| **AutomationTool（UAT）** | `Engine/Source/Programs/AutomationTool` | C# Program | 按 receipt staging、生成部署清单 | **否** | `DeploymentContext.cs:974-1004`（只遍历 `Receipt.BuildProducts`）、`WinPlatform.Automation.cs:83-101` |

### 2.4 依赖拓扑（单向，无环）

```text
                    ┌──────────── Target / TargetRules（唯一总开关）────────────┐
                    │  Type = Game | Editor | Client | Server | Program        │
                    │  Configuration = Debug | Development | Test | Shipping   │
                    └───────────────┬──────────────────────────────────────────┘
                                    │ G1：ModuleHostType 过滤
                                    │（ModuleDescriptor.cs:689-716）
        ┌───────────────────────────┼──────────────────────────────────┐
        ▼                           ▼                                  ▼
 Runtime 模块                Editor / Developer 模块              Program 目标
 RenderCore / RHI / Engine   UnrealEd / ShaderCompilerCommon      ShaderCompileWorker
 Core / CoreUObject          VulkanShaderFormat / TargetPlatform  UnrealHeaderTool
        │                           │                                  │
        └─────────────┬─────────────┘                                  │
                      ▼                                                ▼
              Game.exe / Game.dll                              SCW.exe（独立进程）
                      │                                                │
                      └────── 共享 ABI：FShaderCompilerInput/Output ────┘
                              （住在 RenderCore，不在 Engine）
```

### 2.5 插件样例：一个插件 = 1 Runtime + 4 Editor

`Paper2D.uplugin:17-44` 声明 5 个模块：`Paper2D`（`Runtime`）、`Paper2DEditor`／`PaperSpriteSheetImporter`／`PaperTiledImporter`（`Editor`）、`SmartSnapping`（`Editor`）。对 Game target 打包时，后 4 个模块在 `IsCompiledInConfiguration` 处全部返回 false，于是**从未被 `FindOrCreateModuleByName` 创建**（`UEBuildTarget.cs:6103`），因此不进任何 binary、不进 receipt、也就不会被 staging。这是“零特判”的物理链路，不是运行时过滤。

**代价也写在同一处**：`Paper2D.Build.cs:28-34` 用 `if (Target.bBuildEditor == true)` 把 `UnrealEd` 依赖掐掉，并在源码侧用 `#if WITH_EDITOR` 包住 `PaperSprite.cpp:410-431`。两个闸门必须成对，缺一个就会链接失败或污染产物。

---

## 三、Shader 半边

### 3.1 符号级边界

边界不体现在文件上，而体现在**符号归属**上。

| 层 | 符号 | 证据 | Shipping 语义 |
|---|---|---|---|
| RenderCore（永远在） | `FShader` | `Shader.h:845` | 完整 |
| | `FShaderType` | `Shader.h:1260` | 完整（静态注册表必须保留） |
| | `FShaderMapContent` | `Shader.h:2341` | 完整（冻结内存镜像） |
| | `FShaderMapBase` | `Shader.h:2512` | 完整 |
| | `FShaderMapResource` | `Shader.h:335` | 完整 |
| | `FShaderMapResourceCode` | `Shader.h:514` | 完整 |
| | `FShaderKey`／`FShaderId` | `Shader.h:670`／`:711` | 完整 |
| | `FShaderCompilerInput` | `ShaderCompilerCore.h:188` | 完整（ABI） |
| | `FShaderCompilerOutput` | `ShaderCompilerCore.h:486` | 完整（ABI） |
| | `ECompilerFlags` | `ShaderCompilerCore.h:92-100` | 完整（ABI） |
| | `ShaderCompileWorkerInputVersion = 29`／`OutputVersion = 28` | `ShaderCompilerCore.h:31`／`:33` | 完整（ABI 版本） |
| | `UE_SHADER_CACHE_VERSION`（FGuid） | `ShaderCompilerCore.h:41` | 完整（全局盐） |
| | `AllowShaderCompiling()`／`AllowGlobalShaderLoad()` | `ShaderCompilerCore.h:86`／`:89`；实现 `ShaderCore.cpp:850-875` | 运行期最后一道闸 |
| | `FShaderCodeLibrary` | `ShaderCodeLibrary.h:188` | 完整 |
| RenderCore（带 editor 洞） | `ModifyCompilationEnvironment` 等 4 个 typedef | `Shader.h:1286-1291` | 洞 |
| | `FShaderMapContent::SaveShaderStableKeys` | `Shader.h:2446` | 洞 |
| | `FShaderMapBase::AssociatedAssets` | `Shader.h:2606-2609` | 洞 |
| | `FShader::GetNumInstructions` | `Shader.h:916-932` | Shipping 退化为 `return 0u` |
| Engine（作业调度） | `FShaderCompilingManager` | `ShaderCompiler.h:875` | 调度骨架残留 |
| | `FShaderCompileUtilities` | `ShaderCompiler.h:332` | SCW 归档 I/O，随包 |
| | `FShaderCompileThreadRunnable`／`Base` | `ShaderCompiler.h:251`／`:187` | 随包（ODSC 用） |
| | `FShaderCompilerStats` | `ShaderCompiler.h:794` | 随包（统计） |
| Developer（格式 ABI） | `IShaderFormat` | `IShaderFormat.h:21` | 不存在 |
| | `GetVersion`／`ModifyShaderCompilerInput`／`AppendToKeyString` | `IShaderFormat.h:31`／`:119`／`:137` | 不存在 |
| | `CompilePreprocessedShader` | `IShaderFormat.h:147`／`:160` | 不存在 |
| RHI | `FRHIShaderLibrary` | `RHIShaderLibrary.h:22-45` | 完整（只认字节 + hash） |
| | `FPipelineFileCacheManager`／`FSHAHash ShaderHash` | `PipelineFileCache.h:177` | 完整（PSO 只存 hash） |

**一句话**：`FShaderCompilerInput/Output` 放 RenderCore 是因为 SCW 要链它；`FShaderCompilingManager` 放 Engine 是因为它要用 UObject、`ITargetPlatform`、AssetCompilingManager；“HLSL 怎么变成某平台字节码”放 Developer 的 `IShaderFormat` 实现里。

### 3.2 `FShaderCodeLibrary::OpenLibrary` ASCII 时序

```text
 调用线程              FShaderCodeLibrary      FNamedShaderLibrary     FShaderLibraryInstance     FRHIShaderLibrary
    │                        │                        │                        │                       │
    │ OpenLibrary(Name,Dir,  │                        │                        │                       │
    │             bMono)     │                        │                        │                       │
    ├───────────────────────>│                        │                        │                       │
    │                        │ Collection::OpenLibrary│                        │                       │
    │                        ├───────────────────────>│                        │                       │
    │                        │                        │ NamedLibrariesStack    │                       │
    │                        │                        │ .Find(Name) ──命中──┐  │                       │
    │                        │                        │<───────────────────┘  │                       │
    │                        │                        │ 复用并返回 false        │                       │
    │                        │                        │                        │                       │
    │                        │                        │ OpenShaderCode(Dir,Name)│                      │
    │                        │                        ├───────────────────────>│                       │
    │                        │                        │ 同 (dir,name) 已存在?   │                       │
    │                        │                        │   └──是──> return false │                       │
    │                        │                        │                        │ Create(platform,...)  │
    │                        │                        │                        ├──────────────────────>│
    │                        │                        │                        │ ① native 平台库        │
    │                        │                        │                        │ ② IoStore             │
    │                        │                        │                        │ ③ loose .ushaderbytecode
    │                        │                        │                        │<──────────────────────┤
    │                        │                        │<───────────────────────┤                       │
    │                        │<───────────────────────┤                        │                       │
    │<───────────────────────┤                        │                        │                       │
    │                        │                        │                        │                       │
    │ 若 !bMonolithicOnly 且无单片库：                                                              │
    │   ├─ 遍历 KnownPakFiles，逐个 OnPakFileMounted（ShaderCodeLibrary.cpp:3011-3022）              │
    │   └─ 无 pak 兜底：磁盘 glob "ShaderArchive-*<Name>*.ushaderbytecode"（:3029-3064）             │
```

`FShaderLibraryInstance::Create` 的三级回退是**硬编码优先级**（`ShaderCodeLibrary.cpp:944-999`）：

```cpp
// Engine/Source/Runtime/RenderCore/Private/ShaderCodeLibrary.cpp:944-999（节选）
if (RHISupportsNativeShaderLibraries(InShaderPlatform))                  // :951  ① 平台原生库（Metal）
    Library = RHICreateShaderLibrary(InShaderPlatform, ShaderCodeDir, InLibraryName);
if (!Library && UE::ShaderLibrary::Private::IsRunningWithIoStore())      // :957  ② IoStore
    Library = FIoStoreShaderCodeArchive::Create(...);
if (!Library && UE::ShaderLibrary::Private::ShouldLookForLooseCookedChunks()) // :964  ③ 散装
    Library = FShaderCodeArchive::Create(...);
if (!Library) { return nullptr; }                                        // :996
```

### 3.3 查询：`ResourceHash` → `ShaderMapIndex` → `ShaderIndex` → `FRHIShader`

```text
 LoadResource(ResourceHash, Ar)                              ShaderCodeLibrary.cpp:3304-3323
   └─ FindShaderLibraryForShaderMap(Hash, &ShaderMapIndex)    :4660-4675
        └─ for Instance in Components（按打开顺序）
             └─ Instance->Library->FindShaderMapIndex(Hash)  → FHashTable O(1)
   └─ GetResource(ShaderMapIndex) 或 new FShaderMapResource_SharedCode(instance, mapIndex)

 CreateRHIShaderOrCrash(ShaderIndex)                         ShaderCodeLibrary.cpp:1378-1396
   └─ LibraryShaderIndex = Library->GetShaderIndex(ShaderMapIndex, ShaderIndex)   // 二段跳
   └─ GetOrCreateShader(LibraryShaderIndex)                  // double-checked locking
        └─ FShaderMapResource::GetShader(Index)              Shader.h:399-411
```

执行期单飞锁（`std::atomic<FRHIShader*>[]`，不是 `TArray`）：

```cpp
// Engine/Source/Runtime/RenderCore/Public/Shader.h:399-411
inline FRHIShader* GetShader(int32 ShaderIndex, bool bRequired = true)
{
    FRHIShader* Shader = RHIShaders[ShaderIndex].load(std::memory_order_acquire);
    if (UNLIKELY(Shader == nullptr))
        Shader = CreateShaderOrCrash(ShaderIndex, bRequired);
    return Shader;
}
```

### 3.4 cook 产物格式

| 产物（命名函数） | 实测样例名 | 内容 | 运行时是否读 |
|---|---|---|---|
| `GetCodeArchiveFilename`（`ShaderCodeLibrary.cpp:354-357`） | `ShaderArchive-<Lib>-<Format>-<Platform>.ushaderbytecode` | `uint32 Version` + `FSerializedShaderArchive`（6 个平行数组）+ 连续字节 | **是**（若走 loose 库） |
| `GetShaderCodeFilename`（`:369-372`） | `ShaderCode-<Lib>-<Format>-<Platform>.ushaderbytecode` | 同上，chunk 版 | 是 |
| `GetStableInfoArchiveFilename`（`:359-362`） | `ShaderStableInfo-<Lib>-<Format>-<Platform>.shk` | `FStableShaderKeyAndValue` 的 compact binary | **否**（诊断/PSO 反查） |
| `GetShaderAssetInfoFilename`（`:374-377`） | `ShaderAssetInfo-<Lib>-<Format>-<Platform>.assetinfo.json` | `TMap<FSHAHash, FShaderMapAssetPaths>` | **否**（仅 cook 排布） |
| `GetShaderTypeInfoFilename`（`:379`） | `ShaderTypeInfo-<Lib>-<Format>-<Platform>.stinfo` | shader type 反查 | 否（调试） |
| `GetPipelinesArchiveFilename`（`:364-367`） | `ShaderArchive-<Lib>-<Format>-<Platform>.ushaderpipelines` | pipeline 关系 | 是（若启用 pipeline） |
| 历史兼容 | `<Lib>-<Format>-<Platform>.scl.csv` | 文本 CSV（`ShaderCodeLibrary.h:146`） | 兼容旧产物；`:632`／`:680` 明说“暂时接受无 pipelinehash 的旧 `.scl.csv`” |

单片库的索引结构（`ShaderCodeArchive.h:99-128`）：

```text
ShaderMapHashes[]   ──┐
ShaderMapEntries[]  ──┴─ FHashTable ShaderMapHashTable     // O(1) 定位 shader map
FShaderMapEntry { ShaderIndicesOffset, NumShaders, ... }
        └─ ShaderIndices[offset .. offset+NumShaders)
                └─ ShaderEntries[]   ← 去重后的全局 shader 字节表
ShaderHashes[]      ← 每个 shader 的 OutputHash（升序）
```

**关键点**：`ShaderIndices` 指向**去重后**的 `ShaderEntries`。shader 字节在所有 shader map 之间共享，不是每个 map 存一份（`ShaderCodeLibrary.cpp:1600-1634` 的 `FindOrAddShader` 语义）。

### 3.5 key 口径：三层，互不替代

> 需求里的 `FShaderMapHash` 在 UE 5.6 不存在（C2）。下面给出它“本该对应”的真实口径，分三层。

| 层 | 名字 | 类型 | 生成时机 | 输入 | 输出 | 证据 |
|---|---|---|---|---|---|---|
| **L1** | 作业键 / DDC key | 可读字符串，再包成 `FCacheKey` | 仅 cook／编辑器 | 见下表 | 字符串 | `ShaderCompilerEditor.cpp:177-210`；`MaterialShader.cpp:210-221`、`:319-323` |
| **L2** | `OutputHash` | `FSHAHash`（20 B） | 每次 shader 编译结束 | 裸字节码 `[0..GetShaderCodeSize())` + `ParameterMap`，**不含 optional attachments** | 内容身份 | `ShaderCore.cpp:1396-1412` |
| **L3** | `ResourceHash` | `FSHAHash`（20 B） | shader map `Finalize()` | 按升序排好的 `ShaderHashes[]` | 库定位键 | `ShaderResource.cpp:232-243`、`:281-285` |
| 附加 | `CookedShaderMapIdHash` | `FSHAHash` | cook 写资产时 | Usage／BaseMaterialId／QL／FL／静态参数／依赖／各 hash | 材质 shader map 身份 | `MaterialShader.cpp:1125-1138`、`:1155-1181` |
| 附加 | `ShaderContentHash` | `FSHAHash` | layout 枚举 | shader type 名 + PermutationId 序列 | 完整性比对 | `MaterialShaderMapLayout.h:42-47`；`MaterialShared.h:1424` |
| 附加 | `UE_SHADER_CACHE_VERSION` | `FGuid` | 编译期常量 | 引擎版本 | 全局盐 | `ShaderCompilerCore.h:41` |

**L1 输入清单（全局 shader）**：

| # | 输入 | 证据 |
|---|---|---|
| 1 | `ShaderFormat` 名（平台格式） | `ShaderCompilerEditor.cpp:180-181` |
| 2 | `ShaderFormatVersion`（`IShaderFormat::GetVersion`，含 HLSLCC/ShaderConductor 版本） | 同上；`VulkanShaderFormat.cpp:69-80` |
| 3 | `ShaderMapAppendKeyString` 的全局 CVar 集合（DXT5 法线、ClearCoat、Iris、开发期编译、静态光照、LWC、Velocity、InstancedStereo、SelectiveBasePass、PreExposure、DBuffer、GlobalClipPlane 等） | `Shader.cpp:1692-1703` |
| 4 | `LayoutParams` + shader map content 的 type-layout hash | `GlobalShader.cpp:470-494` |
| 5 | `FShaderTypeDependency`／`FShaderPipelineTypeDependency` 集合 | 同上 |
| 6 | 每个 shader type 的 `SetupCompileEnvironment` 增量 | `ShaderCompilerEditor.cpp:196-205` |
| 7 | 上述环境的 Blake3 哈希（`Env.SerializeEverythingButFiles`） | 同上 |
| 8 | `GetGlobalShaderMapDDCGuid()` 作为 `GSM` 前缀盐 | `ShaderCompilerEditor.cpp:207-210` |
| 9 | `UE_SHADER_CACHE_VERSION` | `ShaderCompilerCore.h:41` |

**L1 输入清单（材质 shader map，额外项）**：

| # | 输入 | 证据 |
|---|---|---|
| 1 | `Usage`／`UsageCustomOutput` | `MaterialShader.cpp:1155-1225` |
| 2 | `BaseMaterialId` | 同上 |
| 3 | `QualityLevel` 名／`FeatureLevel` | 同上 |
| 4 | 静态 switch／component mask／terrain layer weight 参数 | 同上 |
| 5 | `MaterialLayersId`／`ReferencedFunctions`／`ReferencedParameterCollections` | 同上 |
| 6 | `VertexFactoryTypeDependencies[i].VFSourceHash` | 同上 |
| 7 | `TextureReferencesHash`／`ExpressionIncludesHash`／`BasePropertyOverridesHash`／`ExternalCodeReferencesHash` | `MaterialShader.cpp:1213`、`:1219` |
| 8 | `bUsingNewHLSLGenerator` | `MaterialShared.h:1197` |
| 9 | `SubstrateCompilationConfig` | `MaterialShader.cpp:1155-1225` |
| 10 | translator 版本 + 模板 hash（`AppendVersion`） | `HLSLMaterialTranslator.cpp:655-664` |

**L2 的精确语义**（这段注释就是去重机制的设计说明）：

```cpp
// Engine/Source/Runtime/RenderCore/Private/ShaderCore.cpp:1396-1412
void FShaderCompilerOutput::GenerateOutputHash()
{
    FSHA1 HashState;
    TArrayView<const uint8> Code = ShaderCode.GetReadView();
    // we don't hash the optional attachments as they would prevent sharing
    uint32 ShaderCodeSize = ShaderCode.GetShaderCodeSize();
    checkf(!ShaderCode.IsCompressed(), TEXT("Attempting to generate the output hash of a compressed code"));
    HashState.Update(Code.GetData(), ShaderCodeSize * Code.GetTypeSize());
    ParameterMap.UpdateHash(HashState);
    HashState.Final();
    HashState.GetHash(&OutputHash.Hash[0]);
}
```

**L3 的精确语义**：

```cpp
// Engine/Source/Runtime/RenderCore/Private/ShaderResource.cpp:232-243
void FShaderMapResourceCode::Finalize()
{
    FSHA1 Hasher;
    Hasher.Update((uint8*)ShaderHashes.GetData(), ShaderHashes.Num() * sizeof(FSHAHash));
    Hasher.Final();
    Hasher.GetHash(ResourceHash.Hash);
    ...
}
```

`ShaderHashes` 按升序插入（`ShaderResource.cpp:281-285` 用 `Algo::LowerBound`），因此 `ResourceHash` 与编译顺序无关。**写侧可重算，读侧只查表**：资产里只存最终 `ResourceHash`，运行期不重算。

### 3.6 哪些数据必须随包，哪些绝不能随包

| 必须随包 | 证据 | 绝不能随包 | 证据／原因 |
|---|---|---|---|
| SPIR-V／DXIL／metallib 字节（或库容器） | `ShaderResource.cpp:701-776` 的 `RHICreate*Shader(CodeView, ShaderHash)` | HLSL／GLSL 源文本 | 运行期无预处理器、无 translator |
| `ResourceHash` 索引与 `ShaderHashes[]` | `ShaderMap.cpp:353-355`；`ShaderCodeArchive.h:99-128` | `FShaderCompilerEnvironment`、宏定义、include 路径 | 只在 L1 作业键里用（`ShaderCompilerEditor.cpp:196-205`） |
| `ShaderPlatformName` | `ShaderMap.cpp:320`／`:347` | `IShaderFormat` 实现与所有 `*ShaderFormat` 模块 | `ShaderCompilerCommon.Build.cs` 的依赖只在 Developer |
| `bool bShareCode` | `ShaderMap.cpp:313`／`:344` | ShaderCompileWorker 及其 DLL 集合 | Program target，不进 Game 包 |
| `FUniformExpressionSet`（12 个扁平数组） | `MaterialShared.h:738-756` | `FMaterialUniformExpression*` 表达式对象 | 运行期只读扁平表，表达式树是编译期脚手架 |
| `FRHIUniformBufferLayoutInitializer` | `MaterialShared.h:756`；`MaterialShader.cpp:3891-3898` | `FMaterialIRModule`／`FHLSLMaterialTranslator` | 整文件在 `WITH_EDITOR(ONLY_DATA)` |
| `CookedShaderMapIdHash`、QL、FL、`LayoutParams` | `MaterialShared.h:1122`、`:1137-1140`、`:1207` | `.shk`／`.assetinfo.json`／`.stinfo`／`.scl.csv` | 仅 cook 诊断与排布（`:359-379`） |
| `FShaderType`／`FVertexFactoryType` 静态注册表 | `Shader.h:1294` | `ShaderProcessedSource`／`FriendlyName`／`DebugDescription`／`MaterialPath` | `MaterialShared.h:1431-1434` 的 `LAYOUT_FIELD_EDITORONLY` |
| 可选：PSO 缓存（运行期录制） | `ShaderPipelineCache.h:29-33` | 编辑器专用数据字段 | `Shader.h:532-578`、`:622-631` |

### 3.7 RHI 边界：只认字节 + hash

```cpp
// Engine/Source/Runtime/RenderCore/Private/ShaderResource.cpp:735-748（节选）
switch (Frequency)
{
case SF_Vertex:  RHIShader = RHICreateVertexShader(ShaderCodeView, ShaderHash); break;
case SF_Pixel:   RHIShader = RHICreatePixelShader(ShaderCodeView, ShaderHash); break;
case SF_Compute: RHIShader = RHICreateComputeShader(ShaderCodeView, ShaderHash); break;
...
}
RHIShader->SetHash(ShaderHash);   // :771
```

RHI **完全不知道**这段字节是 SPIR-V 还是 DXIL，也不知道它由哪份 HLSL 编译而来。`FRHIShaderLibrary` 的接口只有十几个纯虚函数（`RHIShaderLibrary.h:22-45`），全部围绕 `ShaderMapIndex`／`ShaderIndex`／`FSHAHash` 展开。这是自研 RHI 最该守住的抽象：**上层给字节，RHI 不解析格式**。

Vulkan 侧的 `ShaderCode` 有效载荷是 `[uint32 size][SPIR-V words...]`，之后追加 optional data block（`VulkanShaderCompiler.cpp:335-344`、`:348`、`:363`）：

```cpp
uint32 SpirvCodeSizeBytes = SerializedOutput.Spirv.GetByteSize();
Ar << SpirvCodeSizeBytes;
Ar.Serialize((uint8*)SerializedOutput.Spirv.Data.GetData(), SpirvCodeSizeBytes);
```

格式版本参与 key（`VulkanShaderFormat.cpp:69-80`）：

```cpp
uint32 Version = HashCombine(GetTypeHash(HLSLCC_VersionMajor), GetTypeHash(HLSLCC_VersionMinor));
Version = HashCombine(Version, GetTypeHash(InternalGetVersion(Format)));
Version = HashCombine(Version, GetTypeHash(ShaderConductorVersionHash));
```

---

## 四、Material 半边

### 4.1 对象归属

| 对象 | 声明 | 实现 | 模块 | 说明 |
|---|---|---|---|---|
| `FMaterial` | `MaterialShared.h:1976` | `MaterialShared.cpp` | Engine | 运行时材质抽象基类：持有 GameThread／RenderingThread 两份 shader map 指针、烘焙属性、`CacheShaders` 入口 |
| `FMaterialResource` | `MaterialShared.h:2891` | `MaterialShared.cpp` + `Material.cpp` | Engine | `FMaterial` 唯一具体实现，绑定 `UMaterial*`／`UMaterialInstance*`，cooked 反序列化落点 |
| `FMaterialRenderProxy` | `MaterialRenderProxy.h:96` | `MaterialRenderProxy.cpp` | Engine | RT 侧材质实例视图，缓存 `FUniformExpressionCache`；`GetParameterValue` 是纯虚（`:170`） |
| `FMaterialShaderMap` | `MaterialShared.h:1440` | `MaterialShader.cpp` | Engine | 一个 `(材质, 平台, QL, FL, 静态参数, layout)` 的 shader 集合 + 编译输出 + 字节资源 |
| `FMaterialShaderMapContent` | `MaterialShared.h:1374` | 同上 | Engine | 冻结内存镜像体；`ShaderContentHash`／`OrderedMeshShaderMaps` 在此 |
| `FUniformExpressionSet` | `MaterialShared.h:640` | `MaterialUniformExpressions.cpp` | Engine | 扁平化 uniform 求值表，随 shader map 序列化 |
| `FShaderMapResource`／`Code` | `Shader.h:335`／`:514` | `ShaderResource.cpp` | RenderCore | 持有压缩字节码，按 index 惰性建 `FRHIShader` |

**跨模块接缝只有一处**：`FShaderMapResourceCode`（哈希 + 字节码 + 频率）。Engine 不知道 RHI 细节，RenderCore 不知道材质语义。

### 4.2 编译期 / 运行期边界

| 产物／能力 | 生产者 | 消费者 | 边界宏 | 证据 |
|---|---|---|---|---|
| 表达式图静态分析、参数集合、引用纹理 | `FMaterialCachedExpressionData::AnalyzeMaterial` | cook／编辑器 | `WITH_EDITOR` | `MaterialCachedData.cpp:739`（`:806` 收尾） |
| AST → IR → HLSL | `FHLSLMaterialTranslator`／`FMaterialIRModuleBuilder` + `FMaterialIRToHLSLTranslator` | 仅 cook | `WITH_EDITORONLY_DATA`／`WITH_EDITOR` | `HLSLMaterialTranslator.h:67-1552`；`MaterialShared.cpp:3251-3407` |
| 常量折叠／uniform 提取 | `AddUniformExpressionInner`／`AddUniformExpression` | cook | 同上 | `HLSLMaterialTranslator.cpp:4127`、`:4243` |
| `FMaterialCompilationOutput` | translator 公共产物 | 序列化 | 两侧共用结构 | `MaterialShared.h:760` |
| `FUniformExpressionSet` | 翻译结束时拍扁 | 运行期 | 无（数据） | `MaterialShared.h:738-756` |
| shader 编译 job | `FMaterialShaderMap::Compile` | SCW | `WITH_EDITOR` | `MaterialShader.cpp:2550-2554` |
| 参数求值／UBO 填充 | `FillUniformBuffer` | 每帧／每 proxy | 无 | `MaterialUniformExpressions.cpp:905-1108` |
| 完整性校验 | `IsComplete` | 非 Shipping | Shipping 短路 | `MaterialShader.cpp:3090-3101`；`MaterialShared.cpp:2883-2888` |

### 4.3 两代 translator 并存，共用同一个产物结构

```cpp
// Engine/Source/Runtime/Engine/Private/Materials/MaterialShared.cpp:3389-3407
if (InShaderMapId.bUsingNewHLSLGenerator)
    return Translate_New(...);     // :3321  FMaterialIRModuleBuilder → FMaterialIRToHLSLTranslation
else
    return Translate_Legacy(...);  // :3251  FHLSLMaterialTranslator
```

| 路径 | 入口 | 关键事实 |
|---|---|---|
| Legacy | `Translate_Legacy`（`:3251-3289`） | 构造 `FHLSLMaterialTranslator`（`:3260`）；失败且 `RetryWithoutDDC` 时**析构 + placement new 重来**（`:3264-3272`，注释明说 “designed as single use”）；最终把 code 塞进虚拟 include `/Engine/Generated/Material.ush`（`:3285-3286`） |
| New | `Translate_New`（`:3321-3387`） | `FMaterialIRModuleBuilder::Build`（`:3343`）→ `Module.GetCompilationOutput()`（`:3355`）→ `FMaterialIRToHLSLTranslation::Run`（`:3368`）+ `FStringTemplateResolver`（`:3372-3377`） |

两者公共契约是**同一个** `FMaterialCompilationOutput`。这就是“编译产物与编译器实现解耦”的接缝，也是自研最该照抄的一层。

`FMaterialCompiler` 协议本身不是“生成字符串”，而是“把表达式子图登记为 Code Chunk，返回 `int32` code index”（`MaterialCompiler.h:119`；`:129`、`:150`、`:154`、`:178`、`:200`、`:230`、`:309`）。`EMaterialCompilerType` 显式列出三种消费者：`Standard`／`Lightmass`／`MaterialProxy`（`MaterialCompiler.h:60-65`），扁平代理是 `FProxyMaterialCompiler`（`:820`）。

### 4.4 cooked material 的序列化字段与顺序

```text
UMaterial::Serialize                                         Material.cpp:2947
 └─ SerializeInlineShaderMaps                                Material.cpp:783
     ├─ Ar << NumResourcesToSave                             :816
     └─ per resource: FMaterialResourceWriteScope            :825
         └─ FMaterial::SerializeInlineShaderMap              MaterialShared.cpp:1408
             ├─ Ar << bCooked                               :1411
             ├─ Ar << bValid                                :1427
             └─ FMaterialShaderMap::Serialize(Ctx)          MaterialShader.cpp:3690
                 ├─ ShaderMapId.Serialize(Ar, bLoadingCooked)   :3697
                 └─ FShaderMapBase::Serialize(Ctx)          ShaderMap.cpp:282
                     ├─ FMemoryImageResult::SaveToArchive   :306
                     ├─ Ar << bShareCode                    :313
                     ├─ Ar << ShaderPlatformName            :320
                     └─ Code->Serialize 或 AddShaderCode    :331 / :326
                         └─ FShaderMapResourceCode::Serialize  ShaderResource.cpp:407
                             ├─ Ar << ResourceHash          :410
                             ├─ Ar << ShaderHashes          :411
                             ├─ Ar << ShaderCodeResources   :414
                             └─ [EDITORONLY_DATA] EditorOnlyDataEntries  :435
```

`FMaterialShaderMapId` 的字段与“是否进 cooked”：

| 字段 | 行 | 进 cooked | 说明 |
|---|---|---|---|
| `FSHAHash CookedShaderMapIdHash` | `MaterialShared.h:1122` | **是（唯一）** | cooked 身份；`GetTypeHash` 取前 4 字节（`:1253`） |
| `FGuid BaseMaterialId` | `:1130` | 否（`WITH_EDITOR`） | 编辑器 `UMaterial::StateId` |
| `EMaterialQualityLevel::Type QualityLevel` | `:1137` | **是** | 1 字节；改动必须 bump DDC 版本 |
| `ERHIFeatureLevel::Type FeatureLevel` | `:1140` | **是** | |
| `EMaterialShaderMapUsage::Type Usage` | `:1148` | 否 | Lightmass／导出用 |
| 静态 switch／mask／terrain／layer 参数 | `:1160-1163` | **否** | 已烤进变体与 hash |
| `ShaderTypeDependencies`／pipeline／VF 依赖 | `:1172-1178` | 否 | 仅编辑器局部重编译 |
| 四个引用 hash | `:1185-1194` | 否 | 编辑器增量校验 |
| `FPlatformTypeLayoutParameters LayoutParams` | `:1207` | **是** | 编辑器／Game layout 差异 |

cooked 分支只有一句话：

```cpp
// Engine/Source/Runtime/Engine/Private/Materials/MaterialShader.cpp:1123-1138
if (bIsSavingCooked) { GetMaterialHash(CookedShaderMapIdHash); checkf(...); }
Ar << CookedShaderMapIdHash;
#else
Ar << CookedShaderMapIdHash; checkf(CookedShaderMapIdHash != FSHAHash(), TEXT("Loaded an invalid cooked shadermap id hash"));
```

### 4.5 shader 查找路径：三层，全程无源码

```text
① shader map 级：Id → FMaterialShaderMap*
   FMaterialShaderMap::FindId(Id, Platform)            MaterialShader.cpp:1807-1814
     └─ GIdToMaterialShaderMap[Platform].FindRef(Id)   MaterialShared.h:1748
② shader 级：(FHashedName, PermutationId) → FShader*
   FMaterialShaderMap::GetShader<T>(PermId)            MaterialShared.h:1491-1503
     └─ FShaderMapContent::GetShader(TypeName, PermId) ShaderMap.cpp:522-542
          └─ MakeShaderHash(TypeName, PermId) → 链式桶   :505、:526-539
③ RHI 级：FShader::ResourceIndex → FRHIShader*
   TShaderRefBase::GetRHIShader()                      Shader.h:1097
     └─ FShaderMapResource::GetShader(Index, bRequired) Shader.h:399-411
          └─ CreateRHIShaderOrCrash                     ShaderResource.cpp:701-776
```

②的哈希是 `CityHash128to64({TypeName.GetHash(), PermutationId})` 截断成 16 bit（`ShaderMap.cpp:505`），落在 `FHashTable` 上——**纯哈希 + 整数比较，没有任何字符串比较**。热路径注释也写明 “called too frequently, so don't add the scope by default”（`:524`）。

### 4.6 变体裁决：在 cook，不在运行期

| 问题 | cook 侧 | 运行期 | 证据 |
|---|---|---|---|
| 编哪些 shader type／VF 组合 | `CreateLayout` 枚举 + `ShouldCompilePermutation` | 不枚举 | `MaterialShader.cpp:2975-3060`、`:1774-1777`、`:114-117` |
| 静态 switch 取值 | 烤进 key 与变体 | 不再求值 | `MaterialShared.h:1160-1163` |
| layout 是否完整 | 生成 `ShaderMapHash` 写入 `ShaderContentHash` | 非 Shipping 重算比对；Shipping 短路 | `MaterialShaderMapLayout.h:42-47`；`MaterialShared.cpp:2883-2888` |
| 缺变体怎么办 | 应保证完整 | 非默认材质回退默认材质；默认材质 Fatal | `MaterialShared.cpp:2890-2919` |
| 能否运行期补编 | — | **Fatal** | `MaterialShader.cpp:2550-2554` |
| QL／FL | Id 固化 | 只读 | `MaterialShared.h:1137-1140` |

```cpp
// Engine/Source/Runtime/Engine/Private/Materials/MaterialShader.cpp:2550-2554
if (FPlatformProperties::RequiresCookedData())
{
    UE_LOG(LogMaterial, Fatal, TEXT("Trying to compile %s at run-time, which is not supported on consoles!"));
    return;
}
```

**裁决口径**：变体的**权威集合**在 cook 生成并写死；运行期只有“重放 + 比对”的校验代码，且 Shipping 连校验都跳过。所以“变体裁决在 cook”是对的，“运行期完全没有 layout 代码”是错的（C3）。

### 4.7 运行期参数求值：扁平表 + 字节偏移

`FUniformExpressionSet` 的全部成员（`MaterialShared.h:738-756`）：

| 成员 | 行 | 作用 |
|---|---|---|
| `UniformParameterEvaluations` | `:738` | 直接参数 → 字节偏移 |
| `UniformPreshaders`／`UniformPreshaderFields` | `:739-740` | preshader 头 + 字段 |
| `UniformNumericParameters` | `:741` | 数值参数（`FHashedMaterialParameterInfo` + `DefaultValueOffset`） |
| `UniformTextureParameters[7]` | `:742` | 纹理参数（按类型分 7 组） |
| `UniformExternalTextureParameters` | `:743` | 外部纹理 |
| `UniformTextureCollectionParameters` | `:744` | 纹理集合 |
| `UniformPreshaderBufferSize` | `:745` | |
| `UniformPreshaderData` | `:747` | preshader 字节码 |
| `DefaultValues` | `:748` | 编译期默认值 |
| `VTStacks` | `:751` | 虚拟纹理栈 |
| `ParameterCollections` | `:753-754` | 参数集合 Guid |
| `UniformBufferLayoutInitializer` | `:756` | UB 布局描述（不是句柄） |

直接参数求值的设计意图写在注释里（`MaterialShared.h:442-453`）：单参数单指令表达式不走 preshader VM，直接按 `{ParameterIndex, BufferOffset}` 写 UB；`BufferOffset` 是 `uint16` 字节偏移。

`FillUniformBuffer` 的填充顺序**严格等于** `CreateBufferStruct` 的成员顺序：

| 段 | 行 | 内容 |
|---|---|---|
| VT page-table | `MaterialUniformExpressions.cpp:920-934` | 每 VTStack 2×`FUintVector4` |
| VT physical | `:937-981` | 每虚拟纹理 1×`FUintVector4` |
| SparseVolume | `:984-1003` | 每 SVT 2×`FUintVector4` |
| 直接参数 | `:1006-1041` | `CopyValueToUniformBuffer(Value, Cursor, Evaluation.BufferOffset)` |
| preshader | `:1044-1104` | `EvaluatePreshader` → 写 `PreshaderBuffer + Field.BufferOffset` |
| 纹理／采样器槽 | `:1137` | 每纹理 2 个 `void*` |

参数解析只有三条来源（`:1019-1037`）：实例链覆盖 → 编辑器预览覆盖（`WITH_EDITOR`）→ 编译期默认值。纹理参数还有索引兜底（`:1846-1852`）：名字为空或是常量纹理时，直接 `GetIndexedTexture(Material, TextureIndex)`。

**硬约束（设计约束，不是实现细节）**：

- 单材质 uniform buffer 上限 64 KB：`ParameterIndex`／`BufferOffset` 都是 `uint16`（`MaterialShared.h:451-452`），`AddNumericParameterEvaluation` 有 `check(<= UINT16_MAX)`（`MaterialUniformExpressions.cpp:709-710`）。
- 每类型纹理参数上限 128：`check(UniformTextureParameters[TypeIndex].Num() <= 128)`（`MaterialUniformExpressions.cpp:467-471`），静态名字数组 `[128]`（`:414-435`）。
- prshader 字段类型与结果类型可不同，有专门的慢路径（`:1085-1102`）与 `float1..float4` 顺序的 `static_assert`（`:1058-1060`）。

---

## 五、构建 / 打包门禁

### 5.1 三者的分工

| 机制 | 粒度 | 时机 | 决定什么 | 失效场景 |
|---|---|---|---|---|
| `ModuleHostType` | 整个模块（DLL／一批 obj） | UBT 组装构建图 | **文件是否被生产** | 单块构建无 DLL 边界；引擎内置模块无 Type |
| `WITH_EDITOR`／`WITH_EDITORONLY_DATA` | 一行源码／一个字段 | 编译 | **同一份源码生产哪一半** | 目标文件残留未编译符号 |
| `TargetRules` | 整个 target | 构建配置 | **哪些模块／宏／工具被启用** | 手写 `bCompileAgainstEditor=true` 会被结构性回退 |

三者不是替代关系，是嵌套关系。铁证是同一个函数里两套闸门并存：

```cpp
// Engine/Source/Runtime/Projects/Private/ModuleDescriptor.cpp:684-715
case EHostType::Editor:
    #if WITH_EDITOR                         // 第 1 闸：编译期，游戏包里这段代码根本不存在
        #if !UE_EDITOR
            ensure(LoadingPhase != ELoadingPhase::PostConfigInit && LoadingPhase != ELoadingPhase::EarliestPossible);
        #endif
        if (GIsEditor) return true;          // 第 2 闸：运行期，editor 二进制以 -game 跑
    #endif
    break;
```

### 5.2 六道闸门

| # | 闸门 | 时机 | 硬／软 | 单一真源 |
|---|---|---|---|---|
| G1 | `ModuleDescriptor.IsCompiledInConfiguration` 类型过滤 | UBT 构建图 | **硬** | `ModuleDescriptor.cs:601-719` |
| G2 | `Build.cs` 里 `if (Target.bBuildEditor)` 条件依赖 | UBT 链接命令 | 软（靠自觉） | `Paper2D.Build.cs:28-34` |
| G3 | `WITH_EDITOR=0/1` + `#error` | 编译 | **硬** | `UEBuildTarget.cs:5827-5840`；`Build.h:66-69` |
| G4 | `TargetReceipt.BuildProducts` 产物清单 | 构建输出 | **硬** | `TargetReceipt.cs:745-795` |
| G4' | `StageBuildProductsFromReceipt` 只遍历 receipt | 打包 | **硬** | `DeploymentContext.cs:974-1004` |
| G5 | `.modules` 清单 + `BuildId` | 运行期定位 DLL | **硬** | `ModuleManager.cpp:1563-1692`、`:1677` |
| G6 | `IsLoadedInCurrentConfiguration` 二次闸 | 运行期加载 | **硬** | `ModuleDescriptor.cpp:641-735` |

真正的“物理”只有三处：**不编译**（G1）、**不拷贝**（G4'）、**找不到**（G5）。G3 是编译期硬门。G2 与 G6 是语义约束。

### 5.3 UE 在哪个阶段拦什么错误

| 阶段 | 触发条件 | 证据 | 表现 |
|---|---|---|---|
| UBT 规则 | 模块 Type 与 target 不符 | `ModuleDescriptor.cs:704-706` | **不报错，直接不编译**（正常路径） |
| UBT 告警（软） | 带 `[SupportedTargetTypes]` 等属性却被引用 | `ModuleRules.cs:1793-1831`；`UEBuildModule.cs:1159-1173`；默认 `Warning`（`CppCompileWarnings.cs:1242`） | LogWarning，可用 `-ModuleUnsupportedWarningLevel=Error` 提升 |
| UBT 告警（插件，默认关） | 插件模块 Type 不符却被引用 | `UEBuildModule.cs:1176-1189`；默认 `Off`（`CppCompileWarnings.cs:1254-1255`） | 默认无任何输出 |
| 编译 | `WITH_EDITOR=0` 下编到编辑器 API | `UEBuildTarget.cs:5827-5835` | 编译错误 |
| 链接 | 依赖声明在、模块被裁／符号未定义 | `UEBuildBinary.cs:805-809` 的 `/INCLUDE:IMPLEMENT_MODULE_*` | LNK2019 |
| 加载（模块化） | DLL 不在磁盘／不在 `.modules` | `ModuleManager.cpp:1077-1080` | `FileNotFound` → `checkf`（`:761-764`） |
| 加载（单块） | 无 `StaticallyLinkedModuleInitializers` 条目 | `ModuleManager.cpp:917-926` | **仅 Warning**，不崩溃 |
| 清单缺失 | 连 `.modules` 都读不到 | `ModuleManager.cpp:1573-1576` | **Fatal**，进程终止 |

### 5.4 可复制到 CMake + dumpbin + ship pipeline 的规则

**R1：目标类型是唯一真源，且“撒谎无效”。** 对应 `UEBuildTarget.cs:5827-5840` 的 `bCompileAgainstEditor && (Type == Editor || Program)`——即使 Game target 把开关写成 true，宏仍然是 0。

```cmake
# 对应 UEBuildTarget.cs:5827-5840
if(MAHO_TARGET_TYPE STREQUAL "Editor")
  set(MAHO_WITH_EDITOR 1)
else()
  set(MAHO_WITH_EDITOR 0)
endif()
target_compile_definitions(MahoBuildConfig INTERFACE MAHO_WITH_EDITOR=${MAHO_WITH_EDITOR})
```

**R2：编译器模块在非 Editor 下根本不进构建图。** 对应 `ModuleDescriptor.cs:704-706`。Maho 现成的钩子在 `cmake/MahoPlugin.cmake:139-146`——它只接受 `Runtime`／`Editor`，且在 Runtime 下跳过 Editor 插件；需要扩成 `Runtime｜Editor｜Compiler` 三值。

```cmake
# 对应 ModuleDescriptor.cs:704-706
if(NOT MAHO_TARGET_TYPE STREQUAL "Editor")
  set(MAHO_SKIP_COMPILER_MODULES ON)
endif()
# 每个编译器插件：maho_add_plugin(... TYPE Compiler)
# maho_add_plugin 内部：TYPE Compiler 且 MAHO_SKIP_COMPILER_MODULES → return()
```

**R3：宏只能由构建系统给出，头文件用 `#error` 拒绝缺省。** 对应 `Build.h:66-69`。

```cpp
// Engine/Core/Public/Maho/Build.h 等价物
#ifndef MAHO_WITH_EDITOR
    #error "MAHO_WITH_EDITOR must be defined by the build system (0 or 1)"
#endif
#ifndef MAHO_SHIP_SPIRV_ONLY
    #error "MAHO_SHIP_SPIRV_ONLY must be defined by the build system (0 or 1)"
#endif
```

**R4：依赖分三档，禁止混用。** 对应 `ModuleRules.cs:1265-1284`、`:1428`：`PublicDependencyModuleNames`／`PrivateDependencyModuleNames` 真链接；`PublicIncludePathModuleNames`／`PrivateIncludePathModuleNames` 只吃头；`DynamicallyLoadedModuleNames` 不参与引用链（`UEBuildModule.cs:1226-1227`）。CMake 映射：`target_link_libraries` vs `target_include_directories` vs 运行期 `LoadLibrary`。

**R5：产物清单由构建系统独占生成。** 对应 `TargetReceipt.cs:745-795`。CMake 侧在 `install()`／`POST_BUILD` 里生成 `build/manifest.json`，记录每个 DLL 的路径、类型、BuildId、依赖集合；**打包器只读这个文件**。

**R6：CI 必做 `dumpbin /DEPENDENTS` 全量扫描。** UE 自己不做这一步（把 PE 导入表外包给 OS loader，`LoadOrderManifest.cs:10-19`）；自研必须补。

```powershell
# 发行门禁：所有插件 DLL 的导入表不得出现编译器/编辑器组件
$bad = 'shaderc','d3dcompiler','dxcompiler','UnrealEd','MaterialCompiler'
Get-ChildItem build/Shipping/Plugins -Filter *.dll -Recurse | ForEach-Object {
    $deps = dumpbin /DEPENDENTS $_.FullName
    foreach ($b in $bad) {
        if ($deps -match [regex]::Escape($b)) { throw "forbidden dependency '$b' in $($_.Name)" }
    }
}
```

**R7：staging 只遍历清单，绝不扫目录。** 对应 `DeploymentContext.cs:977`、`:985`：只拷 `Executable`／`DynamicLibrary`／`RequiredResource`。Maho 的 `Scripts/` 打包脚本应改成同一形状。

**R8：运行期“清单缺失 = Fatal”，关键模块缺失也 Fatal。** 对应 `ModuleManager.cpp:1573-1576` 与 `:761-764`。注意 UE 的 `checkf` 在 Shipping 会被编译掉——自研要用**不受配置影响的** `Fatal`。

```cpp
if (!TryReadManifest(Path, OutManifest)) {
    MAHO_LOG(LogShader, Fatal,
        "Shader manifest missing: %s. It is generated at cook time and must ship with the package.", *Path);
}
```

**R9：打包后反向审计。** stage 目录里的 DLL 集合必须**恒等于**清单集合；多一个就是污染，少一个是坏包。UE 没有这一步，是它的缺口。

### 5.5 UE 防不住的三个洞

| 洞 | 证据 | 后果 |
|---|---|---|
| **传递闭包不过 G1** | `UEBuildTarget.cs:3921-3938`、`:6103`；告警默认 `Warning`／`Off`（`CppCompileWarnings.cs:1242`、`:1254-1255`） | Runtime 模块写了一条 Editor 依赖，UBT 不报错，照样创建并链接；只能靠编译失败兜底 |
| **单块构建静默降级** | `ModuleManager.cpp:917-926` 仅 Warning | 编辑器模块被误链进单块包，能跑、只是包变大，几乎无法发现 |
| **完全不检查 PE 导入表** | `LoadOrderManifest.cs:10-19` 明说依赖 OS loader | 自研若照抄，无法在构建期证明“发行包不含编译器” |

补充两个边界：`bUsePrecompiled` 模块可跳过编译直接吃预编译产物（`ModuleRules.cs:1239-1242`），忘清理会得到陈旧边界；UAT 把 `bBuildDeveloperTools` 公式硬编码复制了一份（`BuildPluginCommand.Automation.cs:345-361`），UBT 改规则时不会同步。

---

## 六、自研引擎落地映射表

> 判定口径：**照搬**＝机制与形状都可直接复刻；**适配**＝机制成立但 Maho 的 ABI／部署形态不同，需要改接口；**不采用**＝UE 的历史包袱或与 Maho 约束冲突（R2 五层单向、R3 零跨插件 `.lib`、R22 构建期嵌入 shader）。

### 6.1 映射总表

| UE 5.6 概念（符号:行） | Maho 建议落点 | 判定 | 理由 |
|---|---|---|---|
| `FShader`／`FShaderType`（`Shader.h:845`／`:1260`） | `ShaderProgram.Runtime`：`Plugins/ShaderProgram/Public/ShaderProgram/ShaderTypes.h`、`IShaderProgram.h` | **照搬** | 运行期必须用“类型哈希 + permutation id”定位，不能每张 shader map 建字符串 map |
| `FShaderCompilerInput`／`Output`（`ShaderCompilerCore.h:188`／`:486`） | `ShaderProgram.Runtime` 的 `CompilerAbi.h`（**不是** Compiler 模块） | **照搬** | 独立编译进程只应链 Runtime 侧 ABI；放 Compiler 会让 worker 链整个渲染器 |
| `IShaderFormat`（`IShaderFormat.h:21`） | `ShaderProgram.Compiler`：`IShaderBackend.h`，单后端实现 | **适配** | Maho 只有 Vulkan／SPIR-V，不需要 UE 的格式插件注册表；保留接口是为了将来 D3D／Metal |
| `FShaderCompilingManager` + SCW（`ShaderCompiler.h:875`） | `ShaderProgram.Compiler`：`ShaderCompileService` + `maho_shader_worker.exe` | **适配** | 保留“独立进程 + 作业缓存 + 崩溃隔离”，砍掉分布式（XGE/FASTBuild/SN-DBS）与 DDC 网络层 |
| `(FHashedName, PermutationId)`（`Shader.h:2377-2380`） | `ProgramKey`：`Plugins/ShaderProgram/Public/ShaderProgram/ProgramKey.h` | **适配** | UE 靠 16 bit 链式桶定位；Maho 的 key 要跨进程、跨文件持久化，需 128 bit 稳定哈希并带版本 |
| `OutputHash`／`ResourceHash`（`ShaderCore.cpp:1396-1412`；`ShaderResource.cpp:232-243`） | `ShaderLibrary.bin` 的 BlobId／MapId | **照搬** | 内容寻址是包体去重与资产解耦的根；`Plugins/Render/Public/Render/ShaderProgramDesc.h:96` 已注明 `ProgramKey` 是后续工作，方向一致 |
| `ShaderArchive-*.ushaderbytecode` + IoStore chunk（`ShaderCodeArchive.cpp:1490-1506`） | `ShaderLibrary.bin`：单容器 + `MapIndex → ShaderIndices → Blob` 两段索引 | **适配** | 照抄“两段跳 + per-shader 去重”，但不复制 IoStore 的多容器／chunk 分组 |
| `bShareCode` 资产分流（`ShaderMap.cpp:309-313`） | `.mmat` 头部 `ShaderLibraryRef`（只存 hash） | **适配** | UE 保留 inline 路径给 PIE；Maho 应只保留引用路径，开发期编译结果也写临时库，避免双路径 |
| `FMaterial`／`FMaterialShaderMap`（`MaterialShared.h:1976`／`:1440`） | `Material.Runtime`：现有 `Plugins/Material` 的读取侧 + `MaterialShaderMap` | **适配** | 现有 `Plugins/Material/CMakeLists.txt:61-63` 是单一 `TYPE Runtime`，同时含 analyzer／emitter／DDC，必须拆 |
| `FUniformExpressionSet` + `FillUniformBuffer`（`MaterialShared.h:738-756`；`MaterialUniformExpressions.cpp:905-1108`） | `Material.Runtime`：`MaterialParamLayout.h` + `MaterialParamBuffer` 的 SSBO 切片 | **适配** | Maho 是“一张 SSBO、按 stride 切片”，不是 UE 的“每 proxy 一个 UBO”；扁平表与字节偏移的思想照搬，容器换掉 |
| `FMaterialCompiler`／`FHLSLMaterialTranslator`／MaterialIR（`MaterialCompiler.h:119`；`HLSLMaterialTranslator.h:255`） | `Material.Compiler`：`MaterialGraph.h` + `MaterialGlslEmitter.cpp` | **照搬分层，不采用双轨** | UE 两代 translator 并存是迁移期包袱；Maho 从零起步，只保留 IR 一条路 |
| `FMaterialCachedExpressionData`／DDC key（`MaterialCachedData.cpp:739`；`MaterialShader.cpp:210-323`） | `Material.Compiler`：`MaterialStaticAnalyzer.cpp` + `MaterialDDC.cpp` + `ContentHash` | **照搬** | 分析、key、模板版本必须全部在 cook 侧；`AppendVersion` 的“模板 hash 进 key”直接照抄（`HLSLMaterialTranslator.cpp:655-664`） |
| `FShaderMapPointerTable`／`TMemoryImage`（`Shader.h:2505-2509`、`:653-666`） | 平铺 POD + 显式 `Read/Write` | **不采用** | 依赖 UHT 生成的 `LAYOUT_FIELD`／`FTypeLayoutDesc`／跨平台布局校验；Maho 没有 UHT 级 layout 反射，强行模仿会得到不可验证的内存镜像 |
| `FShaderPipelineCache`（`ShaderPipelineCache.h:78`） | `Material.Runtime` 旁挂 PSO 缓存（可选） | **适配** | 录制只能在真机跑（`:56-59`），cook 期无法离线生成；Maho 先不做，等有 hitch 数据再上 |
| `FStableShaderKeyAndValue`（`ShaderCodeLibrary.h:117-133`） | cook 侧 `ShaderManifest.csv` | **适配** | 人可读反查表只在 cook／诊断用；绝不进发行包 |
| `Shaders` 模块 `Type = External`（`Shaders.Build.cs:12`） | 现有 `maho_embed_shaders` + `Shaders/*.glsl` | **照搬** | 纯头文件／纯文本模块零链接成本；Maho 更进一步，构建期生成头，运行期无文件 IO（R22） |
| `TargetType`／`ModuleHostType`（`TargetRules.cs:20-46`；`ModuleDescriptor.cs:16-97`） | `MAHO_TARGET_TYPE`（现有 `cmake/MahoBuildConfig.cmake:8`、`:109-112`） | **适配** | 现只有 `Runtime｜Editor`；需增加 `Compiler`（或 `UncookedOnly`）轴，否则“运行期不含编译器”无法在构建图层表达 |
| `AllowShaderCompiling()`／`RequiresCookedData()`（`ShaderCore.cpp:850-875`；`MaterialShader.cpp:2550-2554`） | `MAHO_SHIP_SPIRV_ONLY`（新开关，锚在 `MAHO_BUILD_SHIPPING`，`MahoBuildConfig.cmake:120`） | **照搬** | 发行包必须能证明“没有编译路径”：不链 shaderc、不含 GLSL 文本、缺 shader 即 Fatal |
| `FShaderLibraryInstance` 三级回退 + `.scl.csv` 兼容（`ShaderCodeLibrary.cpp:944-999`、`:632`） | 只保留 `ShaderLibrary.bin` 一种形态 | **不采用** | 三级回退是历史包袱；Maho 无 loose-file 分发需求，单一形态才能做穷举校验 |

### 6.2 迁移顺序（每步可独立验收）

1. **切类型**：`cmake/MahoPlugin.cmake` 增加 `TYPE Compiler`，在 `MAHO_TARGET_TYPE != Editor` 时 `return()`；`Plugins/Material` 拆成 `Material.Runtime`（codec 读取、layout、shader map 装载、SSBO）与 `Material.Compiler`（analyzer、emitter、DDC 写侧、`ContentHash`）。
2. **定 ABI**：新增 `ProgramKey.h`（128 bit、含 stage／platform／format version／interface hash）与 `ShaderLibraryFormat.h`（header + MapEntry + ShaderIndices + Blob）。此步不改渲染，只落格式与单测。
3. **写 cook 工具**：`Tools/ShaderCook` 生成 `ShaderLibrary.bin` + `ShaderManifest.csv`；`.mmat` 写入 `ContentHash` + `FMaterialParamLayout` + 引用的 `ProgramKey` 集合。
4. **收运行期**：`RegisterMaterial` 退化为“查表 + 绑定 SSBO 槽”；删除运行期 `AnalyzeMaterialAsset`／`RegisterPermutations` 的发射路径；`Plugins/Render/Private/ShaderCompiler.*` 仅在 `!MAHO_SHIP_SPIRV_ONLY` 下编译。
5. **上门禁**：`MAHO_SHIP_SPIRV_ONLY=1` 时 CMake 不链 `shaderc_combined`；CI 跑 dumpbin 扫描、manifest 反向审计、缺 shader 的 Fatal 单测。

### 6.3 验收断言（可直接写进 CI）

- `MAHO_SHIP_SPIRV_ONLY=1` 的 `Material.dll` 与 `Render.dll`，`dumpbin /DEPENDENTS` 中 0 处 `shaderc`。
- 发行目录中不存在 `MaterialCompiler.dll`／`ShaderProgram.Compiler.dll`（对应 G1／G4'）。
- 每个 `.mmat` 引用的 `MapId` 都能在 `ShaderLibrary.bin` 索引里命中；缺失即校验失败（对应 `ShaderCodeLibrary.cpp:1386-1389` 的 Fatal 语义）。
- `ShaderLibrary.bin` 内 `ShaderEntries` 数量 < `ShaderIndices` 数量（证明 per-shader 去重真的发生）。
- `MAHO_SHIP_SPIRV_ONLY=1` 下删除 `ShaderLibrary.bin` 必须启动失败，而不是黑屏（对应 `ModuleManager.cpp:1573-1576`）。
- 全部插件 DLL 的导入表集合 ⊆ `manifest.json` 依赖集合（对应 R9）。

---

## 七、工业避坑与边界

> 每条都给“UE 证据 → 对自研的具体后果”。这些不是风格建议，是会在发行前一周集中爆发的确定性问题。

| # | 坑 | UE 源码证据 | 对 Maho 的具体后果与规则 |
|---|---|---|---|
| P1 | 只做 shader map 级去重 | `ShaderResource.cpp:232-243`（ResourceHash 是整组 hash）；`ShaderCodeLibrary.cpp:1600-1634`（`FindOrAddShader` per-shader 去重） | 两个 map 只要一个 shader 不同，ResourceHash 全变。48-cube 场景大量材质共用 VS，只做 map 级去重会让包体膨胀 3–10 倍。`ShaderLibrary.bin` 必须有 `MapEntry → ShaderIndices → 去重 Blob` 两段索引 |
| P2 | 把调试名／optional data 混进内容哈希 | `ShaderCore.cpp:1396-1412`（只 hash `[0..GetShaderCodeSize())` + ParameterMap）；`Shader.h:550-553`（同一字节可对应多个源码告警） | 若 `ProgramKey` 含 debug name，去重率归零，且同一 SPIR-V 会存多份。规则：内容键与调试名分表，调试名只进 manifest |
| P3 | 用“材质路径 + 质量级”当库键 | `ShaderResource.cpp:281-285`（排序后 hash）；`MaterialShader.cpp:1155-1225`（材质 key 由内容与参数构成） | 跨材质共享直接丧失；热更路径改名即全量失效。`ProgramKey` 必须是内容哈希，路径只能作为 manifest 的附加列 |
| P4 | 跨平台／跨 SPIR-V target 复用同一个库键 | `ShaderCodeLibrary.cpp:354-372`（文件名带 Platform）；`VulkanShaderFormat.cpp:69-80`（格式版本进 key） | Maho 虽只有 Vulkan，但 `Vulkan11` 与 `Vulkan12` 产出不同 SPIR-V（`Plugins/Render/Private/ShaderCompiler.h:8-12`）。key 必须含 platform + SPIR-V target + 编译器版本，否则移动／桌面串味 |
| P5 | 资产里同时保留 inline 与 library 两条路径 | `ShaderMap.cpp:309-313`（bShareCode 写进资产流）；`Shader.h:382-386`（`GetLibraryId` 的 `INDEX_NONE` 语义） | 一个项目里两种 cook 配置混用，运行期会同时出现 `InlineCode` 与 `SharedCode` 两种 resource，`INDEX_NONE` 歧义、诊断困难。规则：发行只允许引用路径，inline 仅限开发期临时库 |
| P6 | 运行期还能编译，却宣称“发行包无编译器” | `MaterialShader.cpp:2550-2554`（cooked 下编译 Fatal）；`ShaderCore.cpp:850-875`（`-NoShaderCompile`／`-PrecompiledShadersOnly`） | Maho 当前 `Plugins/Render/Private/ShaderCompiler.cpp` 在 Runtime DLL 里常驻 shaderc。`MAHO_SHIP_SPIRV_ONLY=1` 必须在**编译期**移除此 TU，并让运行期缺 shader 走 Fatal，而不是现场编译 |
| P7 | 用函数级 `#if WITH_EDITOR` 切编译器 | `ShaderCompiler.cpp` 同文件 20+ 处 `#if`（`:61`、`:575-610`、`:2854-4145` 等）；`ShaderGenerationUtil.cpp:38-2287` | UE 自己都因此需要 shipping 配置的链接 CI。Maho 应做**模块级**切分，不要把 `MaterialCompiler` 写成 `#if` 汤 |
| P8 | 库打开没有并发保护 | `ShaderCodeLibrary.cpp:2980-2999` 注释明说“其他线程可能创建同名库，稍后删除重复” | 多线程首次加载会重复打开库、重复解析索引。`ShaderLibrary::Open` 必须 double-checked + 幂等，重复调用返回同一 handle |
| P9 | 缺 shader 静默回退 | `ShaderCodeLibrary.cpp:1386-1389`（bRequired 造不出 → Fatal）；`MaterialShared.cpp:2905`／`:2914-2918`（默认材质 Fatal，非默认回退） | 把“资源缺失”变成“画面错”，极难定位。规则：必需 shader 缺失 Fatal；只有非默认材质允许回退默认材质，且必须打 Error 日志 |
| P10 | 以为类型过滤能挡住传递闭包 | `UEBuildTarget.cs:3921-3938`、`:6103`；`CppCompileWarnings.cs:1242`、`:1254-1255` | 自研 CMake 若只跳过 Compiler 插件，某个 Runtime 插件仍可能 `target_link_libraries(... MaterialCompiler)`。必须加链接白名单 + dumpbin 扫描 |
| P11 | 单块／静态库构建掩盖编辑器依赖 | `ModuleManager.cpp:917-926`（单块下缺模块仅 Warning） | Maho 有 `MahoLua` 等 STATIC 目标与 `NO_CORE` 选项；静态拼接会重演 UE 单块的静默问题。规则：发行构建全 DLL 化，静态目标单独做符号审计 |
| P12 | 产物清单可被手改 | `DeploymentContext.cs:977`、`:985`（打包唯一输入是 receipt） | 往清单塞一行就能把编辑器 DLL 打进包。manifest 必须由构建系统生成、带 BuildId、CI 校验其哈希，禁止人工编辑 |
| P13 | 运行期重算 key／layout | `ShaderCompilerEditor.cpp:8`（整文件 `WITH_EDITOR`，L1 在 shipping 不存在）；`MaterialShader.cpp:2904-2913`（layout 缓存键是 POD 的 CityHash） | Maho 现在 `RegisterMaterial` 里现算 `ContentHash`（`Plugins/Material/Private/MaterialModule.cpp:1041`），analyzer 一改、`.mmat` 未变就会得到不同 hash，DDC 命中不可控。规则：hash 在 cook 写死，运行期只读 |
| P14 | uniform 布局超限到运行期才炸 | `MaterialShared.h:451-452`（uint16 偏移）；`MaterialUniformExpressions.cpp:709-710`（`check <= UINT16_MAX`）、`:467-471`（纹理 128 上限） | Maho 的 `FMaterialParamLayout` 是编译期常量容量；必须在 cook 侧拒绝超限资产，而不是等 Vulkan 校验层或 `check` 崩溃 |
| P15 | 参数布局与 shader map 不同步 | `MaterialRenderProxy.cpp:465-471`（编辑器静默重置，非编辑器 `check`） | `.mmat` 里的 layout hash 与运行期 layout 不一致时，必须 load 期 Fatal 并打印两边 hash；静默重置会把作者错误藏起来 |
| P16 | cooked shader map id 的多线程访问 | `MaterialShared.cpp:728-741`（非 GameThread／非并行渲染线程访问 → Fatal） | Maho 若允许多线程 `RegisterMaterial`，key 查询必须自带同步；最稳的做法是加载期单线程解析完，运行期只读 handle |

**三个必须写进 CI 的反例（直接对应上表）**：

1. 在 `MAHO_SHIP_SPIRV_ONLY=1` 的包上删掉 `ShaderLibrary.bin`，进程**必须**非零退出并打印缺失键；若只是黑屏，P9 未落实。
2. 故意在 `Material.Runtime` 里 `#include <shaderc/shaderc.hpp>`，构建**必须**失败（R3 的 `#error` 或链接白名单拦截）；若通过，P6 未落实。
3. 在 Runtime 插件里 `target_link_libraries(... Compiler)`，CI **必须**红；若通过，P10 未落实。

---

## 八、证据索引

> 所有路径均为 `Engine/...` 相对形式。行号来自三份侦察实读；同一文件多段引用合并列出。

### 8.1 模块与构建规则

| 文件 | 行号 | 证明 |
|---|---|---|
| `Engine/Source/Programs/UnrealBuildTool/Configuration/ModuleRules.cs` | `108-119`、`:672` | `ModuleType` 只有 `CPlusPlus`／`External` |
| 同上 | `126-157` | `PackageOverrideType` 影响 UHT 包标志 |
| 同上 | `224-250`、`1838-1857` | `PrecompileForTargets` 与 `IsValidForTarget` |
| 同上 | `1239-1242` | `bUsePrecompiled` |
| 同上 | `1265-1284`、`1428`、`1459` | 依赖五分类、`bRequiresImplementModule` |
| 同上 | `1793-1831` | `[SupportedTargetTypes]` 校验 |
| `Engine/Source/Programs/UnrealBuildTool/System/ModuleDescriptor.cs` | `16-97` | `ModuleHostType` 15 值 |
| 同上 | `102-153`、`:174` | `LoadingPhase` 与默认值 |
| 同上 | `255` | `Type` 必填 |
| 同上 | `601-719` | `IsCompiledInConfiguration` 唯一判据 |
| 同上 | `689-716`、`700-706` | 类型 × 目标裁决；`Editor` 单点 |
| `Engine/Source/Programs/UnrealBuildTool/Configuration/TargetRules.cs` | `20-46` | `TargetType` |
| 同上 | `774-782`、`:779` | `bAllowHotReload` 限定 Editor + Modular |
| 同上 | `1122-1130` | `bBuildEditor` setter 废弃 |
| 同上 | `1132-1141` | `bBuildRequiresCookedData` |
| 同上 | `1143-1152` | `bBuildWithEditorOnlyData` |
| 同上 | `1154-1167` | `bBuildDeveloperTools` |
| 同上 | `1169-1182`、`1184-1192` | `bBuildTargetDeveloperTools`、强制格式 |
| 同上 | `1308-1322` | `bCompileAgainstEditor` |
| 同上 | `2624-2630`、`:2641` | `LinkType` 默认、`bMergeModules` |
| `Engine/Source/Programs/UnrealBuildTool/Configuration/UEBuildTarget.cs` | `2157-2186`、`:2194` | 单块不生成 `.modules`；`.loadorder` 条件 |
| 同上 | `2733-2739`、`2822-2823` | `GetBuildProducts`；`.modules` 登记为 `RequiredResource` |
| 同上 | `3921-3938`、`:6103` | 依赖闭包创建不过 G1 |
| 同上 | `4395-4446`、`4403-4424` | `-AllModules` 目录白名单 |
| 同上 | `4484-4509`、`4860-4881` | 插件／项目模块入口过滤 |
| 同上 | `5827-5840` | `WITH_EDITOR=1` 的双重条件与回退 |
| 同上 | `6023`、`6029-6031`、`6209` | 模块规则实例化 |
| `Engine/Source/Programs/UnrealBuildTool/Configuration/UEBuildModule.cs` | `1159-1173`、`1176-1189` | 不支持类型告警 |
| 同上 | `1226-1227` | 动态加载不算引用链 |
| `Engine/Source/Programs/UnrealBuildTool/Configuration/UEBuildBinary.cs` | `805-809` | `/INCLUDE:IMPLEMENT_MODULE_*` |
| `Engine/Source/Programs/UnrealBuildTool/System/TargetReceipt.cs` | `18-54`、`745-795` | 产物类型枚举、receipt 写出 |
| `Engine/Source/Programs/UnrealBuildTool/System/ModuleManifest.cs` | `65-77`、`140-156` | `.modules` 结构 |
| `Engine/Source/Programs/UnrealBuildTool/System/LoadOrderManifest.cs` | `10-19`、`41-53` | 非 Windows 依赖序、`.loadorder` |
| `Engine/Source/Programs/UnrealBuildTool/System/UEBuildPlugin.cs` | `109-118`、`133-138` | Sealed／Disallowed／NoCode |
| `Engine/Source/Programs/UnrealBuildTool/System/RulesScope.cs` | `8-48` | 单向引用分层 |
| `Engine/Source/Programs/UnrealBuildTool/System/RulesCompiler.cs` | `132-134`、`261`、`382` | scope 树构造 |
| `Engine/Source/Programs/UnrealBuildTool/System/RulesAssembly.cs` | `687-691`、`700-706` | Editor 强制开关、merge |
| `Engine/Source/Programs/UnrealBuildTool/System/HotReload.cs` | `187`、`259`、`309` | 热重载触发 |
| `Engine/Source/Programs/UnrealBuildTool/System/CppCompileWarnings.cs` | `1242`、`1254-1255` | 类型／插件告警默认级别 |
| `Engine/Source/Programs/UnrealBuildTool/System/ExternalExecution.cs` | `28-78` | `ModuleHostType → UHTModuleType` |
| `Engine/Source/Runtime/Core/Public/Misc/Build.h` | `66-69`、`74-77`、`82-85`、`97-99` | `#error` 强制宏由构建系统给出 |
| `Engine/Source/Runtime/Projects/Public/ModuleDescriptor.h` | `24-77`、`101-104` | 运行期 `LoadingPhase`、`Developer` 弃用注释 |
| `Engine/Source/Runtime/Projects/Private/ModuleDescriptor.cpp` | `494-591`、`593-596` | 运行期 `IsCompiledInConfiguration` |
| 同上 | `641-735`、`684-715` | 宿主类型运行期判定；`#if WITH_EDITOR` 内再判 `GIsEditor` |
| 同上 | `738-765`、`:749` | 按 `LoadingPhase` 分组加载 |
| `Engine/Source/Runtime/Core/Private/Modules/ModuleManager.cpp` | `742-754`、`761-767` | 失败原因、`checkf` |
| 同上 | `917-926` | 单块下缺模块仅 Warning |
| 同上 | `1077-1080` | 模块化 `FileNotFound` |
| 同上 | `1563-1692`、`1573-1576`、`1663-1692`、`1677-1691` | `.modules` 定位、清单 Fatal、BuildId |
| `Engine/Source/Runtime/Core/Public/Modules/ModuleManager.h` | `785-817`、`913-941` | 静态注册、`IMPLEMENT_MODULE` 两分支 |
| `Engine/Source/Programs/AutomationTool/AutomationUtils/DeploymentContext.cs` | `974-1004`、`:977`、`:985`、`:993` | 只遍历 receipt、按类型过滤、`StageFile` |
| `Engine/Source/Programs/AutomationTool/Win/WinPlatform.Automation.cs` | `83-101`、`:100` | staging 调用链 |
| `Engine/Source/Programs/AutomationTool/Scripts/BuildPluginCommand.Automation.cs` | `345-361` | UAT 复制 UBT 判定公式 |
| `Engine/Source/Runtime/CoreUObject/Public/UObject/ObjectMacros.h` | `125-127` | `PKG_EditorOnly`／`PKG_Developer`／`PKG_UncookedOnly` |
| `Engine/Plugins/2D/Paper2D/Paper2D.uplugin` | `17-44`、`20-23` | 1 Runtime + 4 Editor 声明 |
| `Engine/Plugins/2D/Paper2D/Source/Paper2D/Paper2D.Build.cs` | `28-34` | `if (Target.bBuildEditor)` 条件依赖样板 |
| `Engine/Plugins/2D/Paper2D/Source/Paper2D/Private/PaperSprite.cpp` | `410-431` | `#if WITH_EDITOR` 与条件依赖成对 |
| `Engine/Binaries/Win64/ShaderCompileWorker.modules` | 全文（前 30 行） | SCW 链接 RenderCore/RHI/ShaderCompilerCommon/各格式，不链 Engine |

### 8.2 Shader 运行时对象与库

| 文件 | 行号 | 证明 |
|---|---|---|
| `Engine/Source/Runtime/RenderCore/Public/Shader.h` | `335`、`514`、`634` | `FShaderMapResource`、`Code`、`InlineCode` |
| 同上 | `399-411`、`:500` | double-checked locking、`atomic` 数组 |
| 同上 | `532-578`、`590-592`、`622-631` | `WITH_EDITORONLY_DATA` 字段 |
| 同上 | `653-666` | `FShaderMapPointerTable` |
| 同上 | `670`、`711`、`845`、`1260`、`2341`、`2512` | 关键类型声明 |
| 同上 | `916-932` | `GetNumInstructions` Shipping 退化 |
| 同上 | `1097` | `GetRHIShader` |
| 同上 | `1286-1291`、`1294`、`2377-2380` | editor 洞、类型链表、二元查找 |
| 同上 | `2428-2430`、`2446`、`2505-2509`、`2532-2537` | Shipping 诊断、稳定键、`LAYOUT_FIELD`、`DumpShaderList` |
| 同上 | `2606-2615` | `AssociatedAssets`、`FShaderMapBase` 成员 |
| `Engine/Source/Runtime/RenderCore/Public/ShaderCodeLibrary.h` | `117-133`、`146`、`188`、`216`、`343-357` | 稳定键结构、CSV 表头、`FShaderCodeLibrary`、`.ushadercode` 注释错误、chunk 注释 |
| `Engine/Source/Runtime/RenderCore/Public/ShaderCodeArchive.h` | `44-128` | 6 个平行数组 + 两张 `FHashTable` |
| `Engine/Source/Runtime/RenderCore/Public/ShaderCompilerCore.h` | `31`、`33`、`41`、`86-100`、`188`、`486` | ABI 版本、缓存 GUID、编译器开关、Input/Output |
| `Engine/Source/Runtime/RenderCore/Private/ShaderCodeLibrary.cpp` | `63` | `UE_SHADERLIB_WITH_INTROSPECTION` |
| 同上 | `70-81` | 版本、扩展名、文件名正则 |
| 同上 | `354-379` | 六种产物命名函数 |
| 同上 | `632`、`680` | `.scl.csv` 兼容注释 |
| 同上 | `944-999`、`951`、`957`、`963-964`、`976`、`996` | 三级回退与“不再是分发选项” |
| 同上 | `1378-1396`、`1386-1389` | 二段跳、必需 shader 的 Fatal |
| 同上 | `1404-1441`、`1445-1488`、`1493-1499` | 预载计数、回滚、泄漏诊断 |
| 同上 | `1600-1634`、`:1620` | per-shader 去重 |
| 同上 | `2980-3022`、`3006`、`3011-3064` | 打开竞态、pak 遍历、磁盘 glob |
| 同上 | `3304-3336` | `LoadResource`、`CreateShader` |
| 同上 | `4212`、`4610-4626`、`4660-4675` | `OpenLibrary` 入口、单库打开、按 map 查找 |
| `Engine/Source/Runtime/RenderCore/Private/ShaderCodeArchive.cpp` | `1490-1506` | IoStore chunk ID（11 字节 hash + 1 字节 type） |
| `Engine/Source/Runtime/RenderCore/Private/ShaderMap.cpp` | `282-409` | `Serialize` 读写两侧 |
| 同上 | `309-313`、`:320`、`:325-326`、`:331` | `bShareCode`、平台名、`ResourceHash`、`AddShaderCode` |
| 同上 | `343-373`、`:344`、`:347`、`:349`、`:354-355`、`:372` | 读侧分流 |
| 同上 | `505`、`522-542`、`:524` | `MakeShaderHash`、热路径 |
| 同上 | `829` | `SaveShaderStableKeys` |
| `Engine/Source/Runtime/RenderCore/Private/ShaderResource.cpp` | `232-243`、`281-285` | `ResourceHash`、排序插入 |
| 同上 | `407-435`、`410-414`、`:432` | 资源序列化 |
| 同上 | `616-694`、`701-776`、`:724`、`:735-748`、`:771` | DCL、解压、`RHICreate*`、`SetHash` |
| `Engine/Source/Runtime/RenderCore/Private/ShaderCore.cpp` | `850-875` | `AllowShaderCompiling`／`AllowGlobalShaderLoad` |
| 同上 | `1396-1412` | `GenerateOutputHash` |
| `Engine/Source/Runtime/RenderCore/Public/ShaderPipelineCache.h` | `29-33`、`56-59`、`78` | PSO 缓存定位、无法离线 cook |
| `Engine/Source/Runtime/RenderCore/Private/ShaderPipelineCache.cpp` | `735-744`、`959-983`、`1147`、`1216-1225`、`1338-1342`、`1613` | 初始化依赖库、挂载、预载、回滚、稳定键 |
| `Engine/Source/Runtime/RHI/Public/RHIShaderLibrary.h` | `22-45` | RHI 只认索引与 hash |
| `Engine/Source/Runtime/RHI/Public/PipelineFileCache.h` | `177` | PSO 只存 `FSHAHash` |
| `Engine/Source/Runtime/Core/Public/IO/IoChunkId.h` | `37-38` | `ShaderCodeLibrary=8`、`ShaderCode=9` |

### 8.3 Shader 编译器与 cook 落盘

| 文件 | 行号 | 证明 |
|---|---|---|
| `Engine/Source/Runtime/Engine/Public/ShaderCompiler.h` | `187`、`251`、`332`、`794`、`875` | 线程、工具、统计、管理器 |
| `Engine/Source/Runtime/Engine/Internal/ShaderCompiler/ShaderCompilerInternal.h` | `13-19` | internal 入口 |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompiler.cpp` | `61`、`575-610`、`2854-4145`、`4500-4666` 等 | 20+ 处函数级 `WITH_EDITOR` |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompilerEditor.cpp` | `8`、`:177-210`、`:722` | 整文件 editor-only；L1 key 字符串构造 |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderGenerationUtil.cpp` | `38-2287` | 整段 editor-only |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompilerJobCache.cpp` | 全文 2343 行 | 无文件级 guard（ODSC 需要） |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompilerUtil.cpp` | 全文 989 行 | SCW 归档 I/O |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompilerThreadRunnable.cpp` | 全文 1348 行、`:58` | 进程管理与 Job Object 内存限制 |
| `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompilerDistributed.cpp` | 全文 611 行 | 分布式编译（可裁） |
| `Engine/Source/Developer/TargetPlatform/Public/Interfaces/IShaderFormat.h` | `21`、`31`、`119`、`137`、`147`、`160` | 格式后端 ABI |
| `Engine/Source/Developer/VulkanShaderFormat/Private/VulkanShaderFormat.cpp` | `69-80` | 格式版本进 key |
| `Engine/Source/Developer/VulkanShaderFormat/Private/VulkanShaderCompiler.cpp` | `335-344`、`348`、`363` | SPIR-V 载荷与 optional data |
| `Engine/Source/Runtime/Engine/Engine.Build.cs` | `30`、`499-506` | Shaders 只 include；`WITH_ODSC` |
| `Engine/Source/Runtime/RenderCore/RenderCore.Build.cs` | `12`、`14`、`17`、`19`、`39`、`63-66` | 依赖与裁剪 |
| `Engine/Source/Developer/ShaderCompilerCommon/ShaderCompilerCommon.Build.cs` | `10-17`、`18-25`、`27-31`、`33-36` | 编译器公共库依赖 |
| `Engine/Source/Developer/VulkanShaderFormat/VulkanShaderFormat.Build.cs` | `9`、`12`、`14-22`、`29-35` | 只 include 不链接；预编译目标 |
| `Engine/Shaders/Shaders.Build.cs` | `7-17`、`:12`、`:15-16` | `External` 纯头文件模块 |
| `Engine/Source/Developer/IoStoreUtilities/Private/IoStoreUtilities.cpp` | `2200-2213`、`2219-2239` | shader group 重切与重压缩 |
| `Engine/Source/Editor/UnrealEd/Private/ShaderLibraryChunkDataGenerator.cpp` | `50`、`64-65` | cook 侧 chunk 生成 |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialShader.cpp` | `210-221` | 材质 L1 key 字符串 |
| 同上 | `1155-1225` | `GetMaterialHash` 输入清单 |
| 同上 | `1490-1561` | `AppendKeyString` |
| `Engine/Source/Runtime/Engine/Private/Shader.cpp` | `1692-1703` | 全局 CVar 进 key |
| `Engine/Source/Runtime/Engine/Private/GlobalShader.cpp` | `470-494` | `FGlobalShaderMapId::AppendKeyString` |

### 8.4 Material 运行时

| 文件 | 行号 | 证明 |
|---|---|---|
| `Engine/Source/Runtime/Engine/Public/MaterialShared.h` | `640-757`、`738-756` | `FUniformExpressionSet` 12 数组 |
| 同上 | `442-453` | 直接参数 `{ParameterIndex, BufferOffset}` |
| 同上 | `486-542` | 数值／纹理参数结构 |
| 同上 | `760` | `FMaterialCompilationOutput` |
| 同上 | `1119-1334`、`1122`、`1130`、`1137-1140`、`1148`、`1160-1163`、`1172-1194`、`1197`、`1207`、`1253` | shader map Id 字段与 cooked 归属 |
| 同上 | `1374`、`1424`、`1431-1434`、`1440` | Content、`ShaderContentHash`、editor-only 字段、`FMaterialShaderMap` |
| 同上 | `1491-1503`、`1690-1703`、`1748`、`1976`、`2891` | 取 shader、有效性、全局 Id 表、`FMaterial`、`FMaterialResource` |
| 同上 | `3202-3210`、`3286` | 磁盘定位、proxy reader |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialShared.cpp` | `728-741`、`745-764`、`766-777` | cooked id 线程约束与错误 |
| 同上 | `1238-1246` | `bLoadedCookedShaderMapId` 置位 |
| 同上 | `1408-1475` | `SerializeInlineShaderMap` |
| 同上 | `2723-3023`、`2735-2743`、`2758-2810`、`2883-2919` | 两条 `CacheShaders` 路径、DDC、完整性、回退 |
| 同上 | `3251-3407` | 两代 translator 分派 |
| 同上 | `3530-3533` | `FMaterial::ShouldCache` 默认 true |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialShader.cpp` | `1123-1138` | cooked Id 写死 |
| 同上 | `1774-1777`、`114-117` | permutation 双闸 |
| 同上 | `1807-1814` | `FindId` |
| 同上 | `2550-2554` | cooked 下编译 Fatal |
| 同上 | `2901`、`2904-2913`、`2916-2960` | layout 缓存位于 editor 段之后、CityHash 键 |
| 同上 | `2975-3060`、`2993`、`2995-2999`、`3019-3034` | layout 枚举 |
| 同上 | `3090-3143`、`3099-3101`、`3112`、`3128` | `IsComplete` |
| 同上 | `3434-3482` | 全局表注册生命周期 |
| 同上 | `3690-3697` | `FMaterialShaderMap::Serialize` |
| 同上 | `3891-3898` | `PostFinalizeContent` 重建 UB layout |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialUniformExpressions.cpp` | `377`、`414-435`、`467-471` | `CreateBufferStruct`、128 上限 |
| 同上 | `709-710` | `uint16` 检查 |
| 同上 | `905-1108`、`920-1104`、`1019-1037`、`1040`、`1058-1060`、`1085-1102` | `FillUniformBuffer` 全序 |
| 同上 | `1846-1852` | 纹理索引兜底 |
| `Engine/Source/Runtime/Engine/Public/Materials/MaterialRenderProxy.h` | `43`、`96`、`170` | cache、proxy、纯虚取值 |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialRenderProxy.cpp` | `403-505`、`465-471`、`486-502` | 求值入口、layout 分叉、UB 更新 |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialInstanceSupport.h` | `73-112`、`331-374` | 16 字节打包键、14 位链 |
| `Engine/Source/Runtime/Engine/Public/MaterialTypes.h` | `94-141`、`182` | `FHashedMaterialParameterInfo` |
| `Engine/Source/Runtime/Engine/Private/Materials/Material.cpp` | `783`、`816`、`825`、`2947` | cooked uasset 写入顺序 |
| `Engine/Source/Runtime/Renderer/Private/ShaderBaseClasses.cpp` | `333-387`、`:351` | 材质 UBO 绑定 |
| `Engine/Source/Runtime/Engine/Private/Shader/Preshader.cpp` | `1319` | preshader 解释器 |

### 8.5 Material 编译器／DDC

| 文件 | 行号 | 证明 |
|---|---|---|
| `Engine/Source/Runtime/Engine/Public/MaterialCompiler.h` | `60-65`、`119`、`129-230`、`820` | 编译器类型枚举、协议、代理 |
| 同上 | `507-509`、`802-806` | 协议在 shipping 保留的两处局部宏 |
| `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.h` | `67-1552`、`255` | 整文件 `WITH_EDITORONLY_DATA` |
| `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp` | `73-17173` | 同上（shipping 0 符号） |
| 同上 | `655-664` | `AppendVersion`（模板 hash 进 key） |
| 同上 | `4127`、`4243` | 常量折叠／uniform 提取 |
| `Engine/Source/Runtime/Engine/Public/Materials/MaterialIR.h` | `7-819` | 新 IR 头文件级切除 |
| `Engine/Source/Runtime/Engine/Public/Materials/MaterialIRModule.h` | `7-133` | 同上 |
| `Engine/Source/Runtime/Engine/Public/Materials/MaterialIRModuleBuilder.h` | `6-20` | 同上 |
| `Engine/Source/Runtime/Engine/Public/Materials/MaterialIRToHLSLTranslator.h` | `7-28` | 同上 |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialIRValueAnalyzer.h` | `5-49` | 值分析整头 editor-only |
| `Engine/Source/Runtime/Engine/Public/MaterialCachedData.h` | `189`、`:284` | cached data、`RuntimeEntries` |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialCachedData.cpp` | `739`、`:806` | 静态分析入口与收尾 |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialShaderMapLayout.h` | `42-47` | `ShaderMapHash` |
| `Engine/Source/Runtime/Engine/Private/Materials/MaterialShader.cpp` | `260-323` | 材质 DDC key 全链 |
| 同上 | `455-541` | cook 依赖记录 |

### 8.6 Maho 现状（只读观察，用于映射判定）

| 文件 | 行号 | 事实 |
|---|---|---|
| `cmake/MahoBuildConfig.cmake` | `8`、`:65-68`、`:109-120` | `MAHO_TARGET_TYPE` 只有 `Runtime`／`Editor`；派生 `MAHO_EDITOR_BUILD`／`MAHO_RUNTIME_BUILD`／`MAHO_BUILD_SHIPPING` |
| `cmake/MahoPlugin.cmake` | `125-146`、`:139-146` | `maho_add_plugin` 只接受 `Runtime`／`Editor`；Runtime 下跳过 Editor 插件 |
| `Plugins/Material/CMakeLists.txt` | `1-11`、`:61-63` | `Material.dll` 单一 `TYPE Runtime`，同时含 analyzer／emitter／DDC／shader map governor |
| `Plugins/Material/Private/MaterialModule.cpp` | `1004-1082`、`:1024`、`:1041`、`:1072` | `RegisterMaterial` 运行期同步分析、现算 `ContentHash`、注册变体 |
| `Plugins/Material/Public/Material/MaterialParamLayout.h` | 全文 | 固定容量参数布局（编译期常量） |
| `Plugins/Render/Private/ShaderCompiler.h` | `1-20` | `Render.dll` 独占 `shaderc`，运行期 GLSL→SPIR-V |
| `Plugins/Render/Public/Render/ShaderProgramDesc.h` | `96` | `ProgramKey` 尚未实现（注释明确留给后续） |
| `Plugins/Material/Private/Shaders/` | 全部 `.glsl` | R22：构建期 `maho_embed_shaders` 生成头，无运行期文件 IO |