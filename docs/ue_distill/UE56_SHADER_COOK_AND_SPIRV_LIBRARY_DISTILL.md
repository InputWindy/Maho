# UE 5.6 Shader Cook / SPIR-V Library / PSO 全链路蒸馏（类型 × 变体 × 平台 → key → cook 库 → 运行期 → PSO 回放）

> **来源**：合并三份只读侦察。
> A《Cooked Shader Code Library 与运行期加载》——磁盘布局、无编译器解析路径、miss 行为、cook 入库决策、确定性哈希与陈旧检测。
> B《着色器编译 / 置换 / Key / cook 期平台》——类型与注册、变体域与合法性裁决、平台即 cook target、离线编译编排与 DDC key、运行期被移除的编译器符号。
> C《PSO 录制 / 打包 / 回放 + cook 编排》——`.rec.upipelinecache` / `.upipelinecache` / `.spc` / `.shk` 格式、usage mask、录制钩子、回放状态机、首帧预编译与进度上报。
>
> **UE 根**：本机只读语料库（具体路径不入库）。下文所有 `Xxx/Yyy.cpp:行号` 都相对 `Engine/Source/`，只有跨目录时才写出 `Runtime/` `Editor/` 等前缀。
> 该树是**定制版**（含本地改动标记），凡涉及处一律标【本树补丁】，**不当原版 UE 行为引用**。
> **Maho 根**：仓库根目录（相对路径均以它为准）。
> **约束**：只读侦察，未修改 UE 源码树；本文件是唯一写入物，不含任何 Maho 源码改动。

**证据标签**：【事实】= UE 源码可验证（附 `file:line`）；【本树补丁】= 该树独有；【建议】= 架构判断，无 UE 源码背书。

**实测规模**（供判断"这段代码有多重"）：`ShaderCodeLibrary.cpp` 5105 行、`ShaderCodeArchive.cpp` 2516 行、`ShaderMap.cpp` 1112 行、`PipelineFileCache.cpp` 4625 行、`ShaderPipelineCache.cpp` 2276 行、`CookOnTheFlyServer.cpp` 13535 行、`ShaderPipelineCacheToolsCommandlet.cpp` 3042 行、`PipelineCacheUtilities.cpp` 1064 行。

---

## 0. 读法与前提纠正

### 0.1 十二个"听起来存在、实际不存在"的东西

先纠正，否则后文的引用会指向空气。

| # | 被点名的东西 | 实情 | 证据 |
|---|---|---|---|
| 1 | `ShaderCodeLibrary.manifest` 文件 | **不存在**。`manifest` 角色由 `ShaderAssetInfo-*.assetinfo.json`（map → 资产名）+ pak/IoStore 的 chunk 清单共同承担；`ShaderCodeLibrary.cpp` 内 `manifest` 只命中一处注释（讲 cooker 的 `SaveManifests` 双调用） | `ShaderCodeArchive.cpp:655-708`；`ShaderCodeLibrary.cpp:4029` |
| 2 | `-sharecode` 命令行开关 | **5.6 无此开关**。开关是打包配置 `[/Script/UnrealEd.ProjectPackagingSettings] bShareMaterialShaderCode`，运行期判定落到 `bShareCode` | `ShaderCodeLibrary.cpp:4301`、`:4616-4619`；`ShaderMap.cpp:338-342` |
| 3 | `FShaderMapHash` 类型 | **不存在**。库键是 `FSHAHash`，其**取值**是 `FShaderMapResourceCode::ResourceHash`；`MaterialShaderMapLayout.h:46` 的 `FSHAHash ShaderMapHash` 只是同名字段 | `ShaderResource.cpp:232-243`；`MaterialShaderMapLayout.h:46` |
| 4 | `FShaderResourceCodeEntry` 类型 | **不存在**。对应物是 `FShaderCodeEntry`（盘上表项）与 `FShaderCodeResource`（内存资源） | `ShaderCodeArchive.h:66-85`；`ShaderCore.h:1130-1148` |
| 5 | "miss 会回落编译" | **不会**。cooked 运行期 `bAllowShaderCompiling` 硬编码 `false`；材质降级、全局 Fatal。回落编译只存在于 editor/uncooked | `ShaderCompiler.cpp:5313-5317`；`MaterialShared.cpp:3100-3129` |
| 6 | `PreloadEntries` 在通用路径被消费 | **未被消费**。`PreloadShaderMap` 实际是逐 shader 发 `ReadData`；`GetPreloadEntries()` 除定义/dump 外无调用点，预读区间主要服务 native library | `ShaderCodeArchive.cpp:1310-1345`；`ShaderCodeArchive.h:121` |
| 7 | `PLATFORM_USES_SHADERCOMPILER` 宏 | 全 `Engine/Source` grep **0 命中**。真实开关是五层：`UE_ALLOW_SHADER_COMPILING` / `WITH_EDITOR` / `WITH_EDITORONLY_DATA` / `WITH_ODSC` / SCW 独立 Program | `ShaderCore.cpp:840-865`；`Shader.h:1327-1331`；`ShaderCompiler.cpp:5313-5317`；`ShaderCompileWorker.Target.cs:7-17` |
| 8 | PSO 键是 `uint64` | **是 `uint32`**。`GetTypeHash(FPipelineCacheFileFormatPSO)` 返回 `uint32`，TOC 是 `TMap<uint32, ...>`；`uint64` 只用于 `UsageMask` 与文件头 `Magic/TableOffset` | `PipelineFileCache.cpp:1181-1279`、`:1789`；`PipelineFileCache.h:102`、`:307-314` |
| 9 | `Private/Cooker/CookOnTheFlyServer.cpp` | **该路径不存在**。主文件在 `Editor/UnrealEd/Private/CookOnTheFlyServer.cpp`，`Private/Cooker/` 下只有子模块（`CookPackageData.cpp` / `OnDemandShaderCompilation.cpp` / `CookDirector.cpp`） | 路径事实 |
| 10 | "首帧零 PSO 创建"有独立开关 | **没有**。它是"加载期预编译 + `NumPrecompilesRemaining()` 卡加载屏"的组合效果；`Precompile()` 本身就是一次真实 PSO 创建 | `ShaderPipelineCache.cpp:1154-1161`、`:835-861` |
| 11 | 全局 shader cache 的 section 键是 map hash | **是源文件名哈希**。`SectionMap` 以 `FHashedName HashedSourceFilename` 索引，再在 section 内按 `(ShaderType, PermutationId)` 二分 | `GlobalShader.h:122-138`；`GlobalShader.cpp:601-611`；`ShaderMap.cpp:1025-1072` |
| 12 | `.ushaderbytecode` 里有 build-id 做"过期检测" | **没有**。内容哈希本身就是版本号：内容变了 key 就变，表现为"新 key 找不到"，而不是"发现旧库过期" | `ShaderCodeLibrary.cpp:1010-1012`；`ShaderMap.cpp:401-407` |

### 0.2 十条速查（先看这个，细节在后）

| # | 结论 | 关键证据 |
|---|---|---|
| 1 | 变体域是**类型化的轴**，混合进制压成一个 `int32`；空域天然是 id 0 | `ShaderPermutation.h:379, 388-393, 432-435, 467` |
| 2 | 合法性裁决是**每类型一个静态谓词**，分三道闸门；非法组合**在枚举阶段即被丢弃，永不进入作业队列** | `Shader.cpp:450-463`；`GlobalShader.cpp:404-416`；`MaterialShader.cpp:3000-3098` |
| 3 | 平台是**编译期封闭枚举**（uint16），cook 目标由 ini 描述的 `ITargetPlatform` 决定，**不由设备查询决定** | `RHIShaderPlatform.h:10-61`；`DataDrivenShaderPlatformInfo.cpp:369-501` |
| 4 | 单 shader 的持久 key 是 `Blake3(缓存版本 + 格式版本 + Target + 入口 + 环境 + 预处理后源码 + 参数 layout)`，**不是**进程内的指针哈希 | `ShaderCore.cpp:4144-4199`；反例 `ShaderCompilerJobTypes.h:311` |
| 5 | shader map 的身份是 `SHA1(有序 shader 输出哈希数组)`；包内只留 20 字节 | `ShaderResource.cpp:232-243`；`ShaderMap.cpp:351-368` |
| 6 | 代码**没有独立 cook 入口**：保存包时顺手把 shader map 注册进共享库 | `ShaderMap.cpp:338-366`；`ShaderCodeLibrary.cpp:1636-1694` |
| 7 | 库文件格式 = 版本头 + 6 张扁平表（IoStore 变体 7 张）+ 一段连续 blob；哈希表不入盘，加载期重建 | `ShaderCodeArchive.h:88-128`、`:573-601`；`ShaderCodeArchive.cpp:631-651` |
| 8 | 运行期唯一查询 `LoadResource(ResourceHash)`；miss 分四级，**没有回退自编译** | `ShaderCodeLibrary.cpp:4412-4421`；`ShaderMap.cpp:392-448` |
| 9 | 版本/平台校验一律**严格相等 → 当作该库不存在**，不做向后兼容 | `ShaderCodeLibrary.cpp:1010-1035`；`ShaderCodeArchive.cpp:1973-1975` |
| 10 | PSO **不能离线枚举**，只能运行期录制；离线只做"稳定化 / 合并 / 重解析" | `ShaderPipelineCache.h:55-60`；`ShaderPipelineCacheToolsCommandlet.cpp:2489-2856` |

### 0.3 一句话总览

【事实】UE 把「类型 × 变体 × 平台」这个离散空间先裁剪成"该平台合法的集合"，再对集合中每个元素生成一个内容定址的 blob（`ShaderCore.cpp:4144-4199` 的 `GetInputHash`），把 blob 按内容哈希去重后绑进**按平台切分**的库文件（`ShaderCodeLibrary.cpp:2523-2647`），运行期只按 20 字节的 `ResourceHash` 单点查表（`ShaderCodeLibrary.cpp:4412-4421`）；PSO 则另起一条与它正交的"录制 → 稳定化 → 回放"链路（`ShaderPipelineCache.cpp:1008-1251`）。**全链路没有一个中心注册表，强约束全部来自类型系统、编译期常量与内容哈希。**

---

## 1. 工业总览与入口索引

### 1.1 七层总览

```
┌ 声明层（运行期也存在）─────────────────────────────────────────────────┐
│  FShaderType{Name, Freq, SourceFilename, FunctionName, PermCount}      │
│  TShaderPermutationDomain<...>（轴）  EShaderPlatform（uint16 封闭枚举）│
│  RenderCore/Public/Shader.h:1557-1582 · ShaderPermutation.h:364-463     │
│  RHI/Public/RHIShaderPlatform.h:10-61                                  │
├ 解析层（WITH_EDITOR）─────────────────────────────────────────────────┤
│  ShouldCompilePermutation 三道闸门 → Layout{合法集合} + ShaderMapHash   │
│  Shader.cpp:450-463 · MaterialShader.cpp:3000-3110                      │
├ 平台层（cook 侧的唯一真相）────────────────────────────────────────────┤
│  ITargetPlatform → ShaderFormat[] → EShaderPlatform → 能力位 + PropHash │
│  ShaderCompilerEditor.cpp:317-407 · DataDrivenShaderPlatformInfo.cpp    │
├ 编译层（进程外，可分布式）─────────────────────────────────────────────┤
│  FShaderCompilingManager → FShaderJobCache → ShaderCompileWorker(子进程)│
│  ShaderCompiler.cpp:1429-1628 · ShaderCompilerUtil.cpp:245-440          │
├ 落盘层（内容寻址的按平台库 + 包内 20 字节指针）────────────────────────┤
│  FShaderMapResourceCode{ResourceHash} → FSerializedShaderArchive        │
│  ShaderResource.cpp:232-303 · ShaderCodeArchive.h:88-128                │
├ 运行期层（只读查表 + 分级失败）────────────────────────────────────────┤
│  FShaderCodeLibrary::LoadResource → FShaderCodeArchive::CreateShader    │
│  ShaderCodeLibrary.cpp:3638-3657 · ShaderCodeArchive.cpp:1408-1493      │
└ PSO 层（与上面六层正交的另一条链路）───────────────────────────────────┘
   .rec.upipelinecache 录制 → .shk 稳定键 → .spc/.stablepc.csv → .stable.upipelinecache 回放
   PipelineFileCache.cpp:290-316 · PipelineCacheUtilities.cpp:27-111
```

### 1.2 模块入口索引（架构设计时按这张表找落点）

| # | 文件 | 职责 | 入口证据 |
|---|---|---|---|
| 1 | `RenderCore/Public/Shader.h` | `FShaderType` 身份元组（函数指针 vtable、非虚函数）、惰性注册、`FShaderTypeDependency`、`FShaderKey`/`FShaderId`、editor-only 数据块 | `:1557-1582`、`:1313-1338`、`:1615-1638`、`:2114-2124`、`:671-756`、`:533-579` |
| 2 | `RenderCore/Public/ShaderPermutation.h` | 四种轴原语、混合进制编解码、`EShaderPermutationFlags`、`SHADER_PERMUTATION_*` 宏 | `:18-24`、`:26-44`、`:46-196`、`:364-463`、`:471-522` |
| 3 | `RenderCore/Private/Shader.cpp` | 频率闸门 + 作者谓词、`ModifyCompilationEnvironment` 分派、`GetSourceHash`、`GetShaderPermutationFlags`、`ShaderMapAppendKeyString` | `:450-468`、`:476-573`、`:584-587`、`:2881-2889`、`:1692-1812` |
| 4 | `RenderCore/Public/ShaderCore.h` | `FShaderResourceTableMap`、`EShaderCompileJobPriority`、`FShaderCodeResource` | `:507-513`、`:550`、`:799-810`、`:1130-1148` |
| 5 | `RenderCore/Private/ShaderCore.cpp` | 源文件哈希（含 include 递归、按平台缓存）、`OutputHash`、`CompileShader` 后端分发、`GetInputHash`、管线 key 加法、`AppendShaderDependencies`、`AllowShaderCompiling` | `:2993-3124`、`:1396-1412`、`:1893-1921`、`:4144-4199`、`:4084-4106`、`:3501-3643`、`:840-865` |
| 6 | `RenderCore/Public/ShaderCompilerCore.h` | `FShaderCompilerInput`/`Output` 数据契约、协议版本常量、`FShaderCompilerResourceTable` | `:30-41`、`:188-238`、`:338-352`、`:486-517`、`:105-136` |
| 7 | `RenderCore/Public/ShaderCompilerJobTypes.h` | `FShaderCompileJob` / `Key` 与**进程内**去重哈希 | `:154-157`、`:305-392`、`:311` |
| 8 | `RenderCore/Private/ShaderMap.cpp` | `FShaderMapBase::Serialize`（唯一落盘/读盘入口）、`MakeShaderHash` 与 `FMemoryImageHashTable` | `:311-468`、`:1025-1089` |
| 9 | `RenderCore/Private/ShaderResource.cpp` | `FShaderMapResourceCode`：去重、有序 `ShaderHashes`、`ResourceHash`、二分查找 | `:232-243`、`:256-259`、`:274-293` |
| 10 | `RenderCore/Public/ShaderCodeArchive.h` | `FSerializedShaderArchive`（6 表 + 2 运行期哈希表）、`FShaderMapEntry`/`FShaderCodeEntry`、IoStore 头、`USE_MMAPPED_SHADERARCHIVE` | `:33-36`、`:44-55`、`:66-85`、`:88-128`、`:399-403`、`:566-601`、`:710` |
| 11 | `RenderCore/Private/ShaderCodeArchive.cpp` | 库的创建/序列化/查找/Finalize/压缩/chunk 化/IoStore 变体/asset info JSON | `:121-137`、`:535-586`、`:590-651`、`:655-810`、`:811-880`、`:1162-1493`、`:1538-1697`、`:1959-2006` |
| 12 | `RenderCore/Public/ShaderCodeLibrary.h` | `FShaderLibraryCooker`（editor-only struct）、`FStableShaderKeyAndValue` | `:120-174`、`:269-272` |
| 13 | `RenderCore/Private/ShaderCodeLibrary.cpp` | 库命名/打开/加载/入库/保存/chunk/确定性排序/稳定键/运行期初始化 | `:75`、`:375-398`、`:977-1047`、`:1636-1694`、`:2391-2647`、`:3299-3450`、`:4290-4349`、`:4412-4504` |
| 14 | `RenderCore/Public/GlobalShader.h` | 全局 shader 的 section 表、`FGlobalShaderType::SetupCompileEnvironment` | `:110-117`、`:122-138` |
| 15 | `RenderCore/Private/GlobalShader.cpp` | `FGlobalShaderMapId` 枚举、`SaveGlobalShaderMapFiles`、`GetShader` section 定位 | `:379-468`、`:601-611`、`:752-812` |
| 16 | `RenderCore/Public/ShaderPipelineCache.h` | PSO 预编译门面：BatchMode、生命周期委托、"UE 不提供离线 cook PSO" | `:29-78`、`:94-99`、`:158-219`、`:320-331` |
| 17 | `RenderCore/Private/ShaderPipelineCache.cpp` | 回放状态机、分批与时间预算、mask 筛选、`NumPrecompilesRemaining` | `:401-469`、`:835-861`、`:1008-1251`、`:1530-1587`、`:1821-1828`、`:2073-2080`、`:2100-2204` |
| 18 | `RenderCore/Public/PipelineCacheUtilities.h` | `.shk` / `.spc` 的读写门面（`UE_WITH_PIPELINE_CACHE_UTILITIES`） | `:7-8` |
| 19 | `RenderCore/Private/PipelineCacheUtilities.cpp` | `.shk`（`STBLSHDR`）/`.spc`（`STBLCACH`）二进制格式与压缩 | `:27-53`、`:58-111` |
| 20 | `RHI/Public/RHIShaderLibrary.h` | 平台 native 库的抽象接口（`FindShaderMapIndex` / `CreateShader`） | 使用点 `ShaderCodeLibrary.cpp:987-991`、`:2649-2665` |
| 21 | `RHI/Public/RHIShaderPlatform.h` | `EShaderPlatform` 封闭枚举（`SP_NumBits=16`）与 `FStaticShaderPlatform` | `:10-61`、`:63-95` |
| 22 | `RHI/Public/RHIGlobals.h` | `ShaderPlatformForFeatureLevel[]` 与 `GetFeatureLevelShaderPlatform` | `:706`、`:920`、`:965-969` |
| 23 | `RHI/Public/DataDrivenShaderPlatformInfo.h` | 平台能力位（约 90 个 bitfield）、`bNeedsOfflineCompiler`、`ShaderPropertiesHash` | `:19-146`、`:74`、`:89-90`、`:117`、`:126`、`:137` |
| 24 | `RHI/Private/DataDrivenShaderPlatformInfo.cpp` | 能力位从 ini 解析、`ShaderPropertiesString → ShaderPropertiesHash` | `:172-229`、`:369-501` |
| 25 | `RHI/Public/RHIResources.h` | 运行期 `FShaderResourceTable` + `ResourceTableLayoutHashes` | `:788-848`、`:802-803` |
| 26 | `RHI/Private/RHIStrings.cpp` | `LegacyShaderPlatformToShaderFormat` / 反向 | `:238-246` |
| 27 | `RHI/Public/PipelineFileCache.h` | `.upipelinecache` 的 `FPipelineCacheFileFormatPSO`（全量状态，不是 hash 简写）、SaveMode/SortedOrder/UsageMask | `:18`、`:20-26`、`:79-103`、`:105-233`、`:299-331` |
| 28 | `RHI/Private/PipelineFileCache.cpp` | 文件头/TOC/PSO 序列化、键、打开拒绝、两种保存模式、录制钩子、失败旗标、文件命名 | `:93-99`、`:290-448`、`:1181-1279`、`:1281-1456`、`:1639-1708`、`:1949-2028`、`:2420-2935`、`:3657-3746`、`:3924-3965` |
| 29 | `RHI/Private/PipelineStateCache.cpp` | 录制挂点（PSO 真正创建的那一行）、失败上报 | `:4129-4151`、`:3581-3585` |
| 30 | `RHI/Public/PipelineStateCache.h` | `NumActivePrecacheRequests()`（进度合并用） | `:202` |
| 31 | `Engine/Private/Materials/MaterialShader.cpp` | `FMaterialShaderMapId`/`CookedShaderMapIdHash`、`Serialize`、`LayoutCache`、`IsComplete`、运行期编译 Fatal | `:246-327`、`:1141-1239`、`:2572-2576`、`:3000-3110`、`:3122-3128`、`:3714-3741` |
| 32 | `Engine/Public/MaterialShared.h` | `GetMaterialHash`（进入 map id 的全部输入） | `:1126-1215` |
| 33 | `Engine/Private/Materials/MaterialShared.cpp` | 平台/质量/特性档进 id、cooked 缺失回退默认材质、`ShouldCacheShaderType` | `:755-765`、`:767-778`、`:3100-3129`、`:3887-3973` |
| 34 | `Engine/Private/Materials/MaterialShaderMapLayout.h` | `FShaderMapLayout` + `FMaterialShaderMapLayout`（合法集物化 + `ShaderMapHash`） | `:16-49` |
| 35 | `Engine/Private/Materials/Material.cpp` | 编译失败分级（DefaultMaterial Fatal / 其它降级） | `:2782-2828` |
| 36 | `Engine/Private/ShaderCompiler/ShaderCompiler.cpp` | 提交与计数、SCW 启动、`VerifyGlobalShaders`、全局缓存加载、缺 cache Fatal、交互式重试、置换上限告警 | `:1429-1482`、`:1569-1628`、`:4720-4797`、`:5013-5034`、`:5313-5320`、`:5422-5441`、`:2440-2545`、`:185-188` |
| 37 | `Engine/Private/ShaderCompiler/ShaderCompilerEditor.cpp` | 平台名 → TargetPlatform → 格式 → `EShaderPlatform`、全局 map DDC key、增量重编 | `:177-210`、`:317-407`、`:409-445` |
| 38 | `Engine/Private/ShaderCompiler/ShaderCompilerJobCache.cpp` | 内存 + DDC 两级命中、in-flight 去重、状态枚举 | `:136`、`:1207`、`:1359-1520`、`:1777-1868`、`:2314-2330` |
| 39 | `Engine/Private/ShaderCompiler/ShaderCompilerThreadRunnable.cpp` | 批处理循环、结果回读、僵尸文件清理 | `:343-460`、`:477-482`、`:724-824` |
| 40 | `Engine/Private/ShaderCompiler/ShaderCompilerUtil.cpp` | 任务文件协议、结果回读不变量、失败日志、worker 崩溃处理 | `:189-208`、`:245-440`、`:503-515`、`:526-618`、`:717-830`、`:824-826` |
| 41 | `Engine/Private/KismetRenderingLibrary.cpp` | 蓝图侧 `NumPrecompilingPSOsRemaining` | `:976-979` |
| 42 | `Launch/Private/LaunchEngineLoop.cpp` | PSO 缓存初始化时机、代码库先开后开 PSO 缓存、InitComplete 期间暂停批处理 | `:3034-3043`、`:3462-3475`、`:4723-4735`、`:4927` |
| 43 | `Editor/UnrealEd/Private/CookOnTheFlyServer.cpp` | cook 阶段划分、库生命周期、每平台格式、`CreatePipelineCache`、收尾顺序、并发闸门、失败日志 | `:11370-11415`、`:8873-8966`、`:9040-9177`、`:9895-9905`、`:4386-4394`、`:9227-9232`、`:9969`、`:1232-1236` |
| 44 | `Editor/UnrealEd/Private/ShaderLibraryChunkDataGenerator.cpp` | shader 库按资产 chunk 切分（沙箱目录） | `:16-67` |
| 45 | `Editor/UnrealEd/Private/Commandlets/ShaderPipelineCacheToolsCommandlet.cpp` | `Dump`/`Expand`/`Build` 三个动作、稳定键重解析、按 chunk 拆 PSO 缓存 | `:58-67`、`:2229-2487`、`:2489-2856`、`:2961-3040` |
| 46 | `Editor/UnrealEd/Private/CookCommandlet.cpp` | 内存压力下强刷 shader 编译 | `:660-713` |
| 47 | `Editor/UnrealEd/Private/Cooker/CookPackageData.cpp` | 包在 "shader map 就绪" 前不落盘 | `:1950-1993` |
| 48 | `CoreUObject/Private/Serialization/AsyncLoading2.cpp` | 包级 shader map 预读的消费点 | `:6830-6853` |
| 49 | `Core/Public/IO/PackageStore.h` | 包级 `ShaderMapHashes` 清单（预读依据） | `:37-43` |
| 50 | `Core/Public/Serialization/Archive.h` + `CoreUObject/Public/Serialization/ArchiveSavePackageDataBuffer.h` | `Ar.IsCooking()` 的注入点 | `Archive.h:632-634`；`ArchiveSavePackageDataBuffer.h:25-36, 60-67` |
| 51 | `Core/Public/Containers/HashTable.h` | `FHashTable`（分离链，桶头 + next） | `:209-260`、`:395-424` |
| 52 | `Developer/IoStoreUtilities/Private/IoStoreUtilities.cpp` | `.ushaderbytecode` → IoStore（chunk id、组重压） | `:2160-2213`、`:2219-2303` |
| 53 | `Developer/ShaderCompilerCommon/Public/ShaderConductorContext.h` | SPIR-V `ETargetEnvironment` 四档、ShaderModel 默认值 | `:104-114` |
| 54 | `Developer/ShaderCompilerCommon/Private/ShaderConductorContext.cpp` | `-fspv-target-env=` 落地、16bit 类型的强制覆盖 | `:436-463`、`:469-472` |
| 55 | `Developer/VulkanShaderFormat/Private/VulkanShaderCompiler.cpp` | 格式 → 版本 → 最小 target env 推导 | `:49-106` |
| 56 | `Developer/VulkanShaderFormat/VulkanShaderFormat.Build.cs` | 非 cook 主机不构建后端（`PrecompileForTargets=None`） | `:24-35` |
| 57 | `Programs/ShaderCompileWorker/Private/ShaderCompileWorker.cpp` | worker 只认 ShaderFormat、协议版本校验 | `:103-131`、`:478-483` |
| 58 | `Programs/ShaderCompileWorker/ShaderCompileWorker.Target.cs` | 独立 Program、`SupportedPlatforms(Editor)`、`bCompileAgainstEngine=false` | `:7-17`、`:46-58` |
| 59 | `Programs/AutomationTool/Scripts/CopyBuildToStagingDirectory.Automation.cs` | `Content/PipelineCaches/<Platform>/*.upipelinecache` 进包 | `:2124-2132` |
| 60 | `Programs/AutomationTool/Gauntlet/Unreal/Base/Gauntlet.UnrealSession.cs` | 自动化采集 `*.rec.upipelinecache` | `:1917-1973` |

### 1.3 三类 shader、一条 VF 通道

| 维度 | Global | Material | MeshMaterial |
|---|---|---|---|
| 参数结构 | `FGlobalShaderPermutationParameters`（+`GlobalShaderName`，`GlobalShader.h:72-80`） | `FMaterialShaderPermutationParameters`（+`FMaterialShaderParameters`，`MaterialShader.h:44-52`） | `FMeshMaterialShaderPermutationParameters`（+`VertexFactoryType`，`MeshMaterialShader.h:32-41`） |
| 枚举入口 | 扫全局类型表过滤出 Global（`GlobalShader.cpp:395-417`） | 每材质 × 每 shader 类型（`MaterialShader.cpp:3001-3013`） | 再加 × 每 VF（`MaterialShader.cpp:3041-3056`） |
| 归属 map | 按 shader 源文件分 section（`GlobalShader.h:122-138`） | 每 (材质, 质量档, 特性档, 平台) 一份 | 同上，内部再按 VF 分（`MaterialShader.cpp:3172-3176`） |
| 组合规模 | 类型数 × P | 材质数 × P × Quality × FeatureLevel | × VF 数 |
| 特有校验 | `ShouldCompilePipeline`（`GlobalShader.cpp:501-513`） | 同名（`MaterialShader.cpp:1801-1813`） | 再加 `ShouldCompileVertexFactoryPipeline`（`MeshMaterialShader.cpp:211-224`） |
| 落盘载体 | `GlobalShaderCache-<Platform>.bin`（只留结构与 `ResourceHash`）+ "Global" 库 | 随 `.uasset`/`.ucas` 走 + 项目库 | 同 Material |

【事实】三类的 `FPermutationDomain` 是**同一个模板体系**，差异只在参数结构附加信息与多重循环（`MeshMaterialShader.cpp:187-195`）。
【事实】VF 那条路径**刻意不继承** `FShaderPermutationParameters`：`FVertexFactoryShaderPermutationParameters` 是独立结构（`MeshMaterialShader.h:43-64`）—— 这是"VF 是隐式轴，不是 `PermutationId` 维度"的类型级证据。

---

## 2. 完整数据流

### 2.1 主链（一次 cook，一次运行）

```
[0] 作者声明                                  Shader.h:1557-1582 / ShaderPermutation.h:47-196
    FShaderType{Name, Frequency, SourceFilename, FunctionName, TotalPermutationCount}
    TShaderPermutationDomain<AxisA, AxisB, ...>       ← 每轴一个 tag struct + DefineName
        │  （注册是惰性的：静态期只登记 accessor，启动中段 CommitAll）  Shader.h:1615-1638
        ▼
[1] 变体坐标 = 单个 int32                      ShaderPermutation.h:379, 388-393, 432-435
    PermutationId = Σ (dim_i 的位权 × 该维取值)，第一维最低位；空域 = 0（:467）
        │
        ▼
[2] 平台轴（cook target，非设备）               RHIShaderPlatform.h:10-61
    ITargetPlatform --GetAllTargetedShaderFormats--> [Format ...]
                    --ShaderFormatToLegacyShaderPlatform--> EShaderPlatform（多对一）
    DataDrivenShaderPlatformInfo（磁盘 ini）--> 约 90 个能力位 + ShaderPropertiesHash
        │                                      ShaderCompilerEditor.cpp:342,404 / DataDrivenShaderPlatformInfo.cpp:205-229
        ▼
[3] 合法性裁决（只在 cook 侧存在）              Shader.cpp:450-463 / MaterialShader.cpp:3000-3098
    三道闸门：频率级短路 → 作者谓词 → 管线全 stage 齐备
    非法组合在此被丢弃，**不产生作业、不产生错误** → 产物：Layout + ShaderMapHash
        │  合法条目集合 = 作业域
        ▼
[4] 作业 + 编译环境                            ShaderCompilerJobTypes.h:305-392
    FShaderCompileJob{ Key{Type,VF,PermId}, Input{Target, ShaderFormat, ShaderPlatformName},
                        Environment(defines/编译参数) }
        │  ModifyCompilationEnvironment：domain 自动 SetDefine + 作者钩子 + 框架注入  Shader.cpp:476-573
        ▼
[5] 编译输入哈希（L1，持久 key）                ShaderCore.cpp:4144-4199
    Blake3( UE_SHADER_CACHE_VERSION, ShaderFormatVersion(Format), Target{Freq,Platform},
            EntryPointName, bCompilingForShaderPipeline, 序列化 Environment,
            UESHADERMETADATA_ 指令, 预处理后源码, 参数结构 LayoutSignature )
        │
        ├─(内存/DDC 命中)─> FShaderJobCache（同一 InputHash 只允许一个 in-flight）
        │                    ShaderCompilerJobCache.cpp:136, 1404-1457, 1777-1868
        ▼ (未命中)
[6] SCW 子进程（进程外编译）                    ShaderCompiler.cpp:1569-1628
    任务文件：InputVersion=29 · 共享环境/参数结构只传一份 · job 只传索引
              ShaderCompilerUtil.cpp:245-440 / ShaderCompilerCore.h:338-352
    输出文件：OutputVersion=28 · 每 job {bSucceeded, Errors[], OutputHash, 字节码}
              ShaderCompilerUtil.cpp:503-515 / 824-826
        │
        ▼
[7] 回填 shader map                             ShaderCompilerUtil.cpp:717-830
    FShaderMapResourceCode{ ShaderHashes[]（按 LowerBound 有序、去重）,
                            ResourceHash = SHA1(ShaderHashes[] 整个数组) }
                            ShaderResource.cpp:232-243, 274-293
        │
        ├─(bShareCode=false：editor / 未 cook)─> 字节码内联进资产，完全不依赖库
        │                                          ShaderMap.cpp:409-414
        ▼ (bShareCode=true：cook 且启用库)
[8] 入库（被"序列化"这个动作驱动，不是主动枚举） ShaderMap.cpp:338-366
    FEditorShaderCodeArchive::AddShaderCode：map 按 ResourceHash 去重、
    shader 按 OutputHash 去重、flat CSR 写 ShaderIndices
                                              ShaderCodeLibrary.cpp:1636-1694
        │
        ▼
[9] 落盘（每平台一份）                          ShaderCodeLibrary.cpp:2523-2647
    ShaderArchive-<Lib>-<ShaderFormat>-<Platform>.ushaderbytecode
      = [u32 Version=2][FSerializedShaderArchive][blob ...]      ShaderCodeLibrary.cpp:75, 2570-2580
    ShaderAssetInfo-<Lib>-<F>-<P>.assetinfo.json（map→资产名，事实上的 manifest）:395-398
    ShaderStableInfo-<Lib>-<F>-<P>.shk（PSO 稳定键，运行期不需要）              :380-383
        │
        ▼
[A] 打包（出货路径）                            IoStoreUtilities.cpp:2160-2303
    库级 chunk = CityHash64(lower("<Lib>-<Format>")) + EIoChunkType::ShaderCodeLibrary
    shader 级 chunk = shader hash 前 11 字节 + 1 字节类型
    组 chunk = SHA1(组内 hash ‖ 各自 UncompressedSize ‖ UTF8(FormatName))
                                    ShaderCodeArchive.cpp:1495-1511, 1669-1692
        │
════════════════════ 运行时（进程内没有编译器） ════════════════════
        │
        ▼
[B] 打开库                                      ShaderCodeLibrary.cpp:3299-3450
    打开优先级：native library → IoStore → 单体 .ushaderbytecode；全失败 = 视为缺失
    版本严格相等，否则整库不打开                    ShaderCodeLibrary.cpp:977-1047, 1010-1035
        │  硬约束：代码库先开，PSO 缓存才能开        LaunchEngineLoop.cpp:3462-3475
        ▼
[C] 资产反序列化，拿到 20 字节指针               ShaderMap.cpp:384-414
    [memory image][bShareCode][ShaderPlatformName][FSHAHash ResourceHash]
        │
        ▼
[D] 查表                                       ShaderCodeLibrary.cpp:4412-4421 → 3638-3657
    LoadResource(ResourceHash) → 逐 component 线性找逻辑库 → FindShaderMap
    u32 = GetTypeHash(hash) → FHashTable 链 → 20 字节全等比较
                                    ShaderCodeArchive.cpp:121-137 / HashTable.h:395-424
        │  miss：材质 → 日志 + 默认材质；全局/默认材质 → Fatal     §6
        ▼
[E] 建 RHI 对象                                 ShaderCodeArchive.cpp:1408-1493
    ReadData(LibraryCodeOffset + Entry.Offset, Entry.Size)
      → Size != UncompressedSize ? Oodle 解压 : memcpy
      → RHICreateVertexShader / PixelShader / ComputeShader ...（Vulkan 即 SPIR-V）
        │
        ▼
[F] PSO 回放（正交链路）                        ShaderPipelineCache.cpp:1008-1251
    .stable.upipelinecache 的 TOC → 逐条取全量 PSO 状态
      → 用 SHA hash 从代码库取回 shader（CreateVertexShader/...）
      → 真的调用一次 SetGraphicsPipelineState（= 一次真实创建）
        │
        ▼
[G] 首帧                                       ShaderPipelineCache.cpp:835-861
    NumPrecompilesRemaining() 汇总"文件缓存任务 + 异步 PSO 预缓存请求"，
    加载屏 while(remaining>0) tick —— "首帧零创建"是这么来的，不是不创建
```

### 2.2 每一段的输入 / 输出 / 唯一真相源

| 段 | 输入 | 输出 | 唯一真相源 |
|---|---|---|---|
| [1] 变体坐标 | 轴声明（`DefineName` + 基数） | 一个 `int32` | `ShaderPermutation.h:379, 388-393` |
| [2] 平台 | 平台名（字符串） | `EShaderPlatform` + 能力位 | 磁盘 ini（`DataDrivenShaderPlatformInfo.cpp:379-421`） |
| [3] 裁决 | `(Platform, PermutationFlags, MaterialParams)` | 合法 `(Type,PermId,VF,Pipeline)` 集合 + 集合哈希 | `FMaterialShaderMapLayoutCache`（`MaterialShader.cpp:3100-3110`） |
| [5] L1 key | 预处理后源码 + 环境 + Target | 32 字节 `Blake3` | `ShaderCore.cpp:4144-4199` |
| [7] map 身份 | 有序去重后的 shader 输出哈希 | 20 字节 `ResourceHash` | `ShaderResource.cpp:232-243` |
| [8] 库内容 | 每张被 cook 的 map 的 `(ResourceHash, OutputHash[])` | 6 张扁平表 + CSR | `ShaderCodeArchive.h:88-128` |
| [9] 库文件 | 上述表 + blob | `[version][archive][blob...]` | `ShaderCodeLibrary.cpp:2523-2647` |
| [D] 查询 | 20 字节 `ResourceHash` | shader 全局 index | `ShaderCodeArchive.cpp:121-137` |
| [E] 建对象 | `(Offset,Size)` | `FRHIShader*` | `ShaderCodeArchive.cpp:1408-1493` |
| [F] 回放 | PSO 全量状态（不是 hash） | 一个已创建的 PSO | `PipelineFileCache.cpp:1281-1456` |

### 2.3 五个"顺序即契约"的硬约束

【事实】**代码库先开，PSO 缓存后开** —— `LaunchEngineLoop.cpp:3467` 开项目库成功后才 `:3474` 调 `OpenPipelineFileCache`；`ShaderPipelineCache.cpp:745-754` 内部还要求 `FShaderCodeLibrary::IsEnabled()`。
【事实】**库版本先读后解** —— `ShaderCodeLibrary.cpp:1010-1014` 先读 `uint32` 比 `GShaderCodeArchiveVersion(2)`，通过才 `FShaderCodeArchive::Create`，并把 `Ar.Tell()` 记为 `LibraryCodeOffset`（`ShaderCodeArchive.cpp:1162-1179`）。
【事实】**全局库先于项目库** —— cook 侧先 `OpenGlobalShaderLibrary()` → `SaveGlobalShaderMapFiles` → `SaveAndCloseGlobalShaderLibrary`，再开项目库（`CookOnTheFlyServer.cpp:8948-8966`）；运行期 `InitForRuntime` 立即打开 "Global"（`ShaderCodeLibrary.cpp:4312-4313`）。
【事实】**cook 收尾三连** —— `SaveShaderLibrary` → `CreatePipelineCache` → `DumpShaderTypeStats`，且注释声明依赖 `CookerOpenOrder` 与 `AssetRegistry` 已写好（`CookOnTheFlyServer.cpp:9895-9905`）。
【事实】**包不落盘直到 shader map 就绪** —— `RouteIsCachedCookedPlatformDataLoaded` 未就绪即返回 false 继续等（`Cooker/CookPackageData.cpp:1950-1993`）。

---

## 3. 磁盘格式与键

### 3.1 单体库 `.ushaderbytecode`（loose / 非 IoStore 路径）

布局（严格顺序，无对齐填充）：

```
[u32  Version = 2]                     ShaderCodeLibrary.cpp:75
[FSerializedShaderArchive]             见 3.2（序列化在 ShaderCodeArchive.cpp:590-651）
[blob 0][blob 1] ... [blob N-1]        按 ShaderEntries[] 的 index 顺序紧密排列
```

- 写：`*FileWriter << GShaderCodeArchiveVersion;` 然后 `<< SerializedShaders;`，再按 `ShaderCode` 数组顺序**裸写**每段字节码 —— `ShaderCodeLibrary.cpp:2570-2580`。
- 读：调用方先读版本并**严格 `==` 比对**，通过后才 `FShaderCodeArchive::Create()`；`Create` 里 `Ar << Library->SerializedShaders;`，随后 `Library->LibraryCodeOffset = Ar.Tell();` 作为 blob 区基址 —— `ShaderCodeLibrary.cpp:1010-1014` + `ShaderCodeArchive.cpp:1162-1179`。
- **所有 `Offset` 都相对 `LibraryCodeOffset`**：`FileCacheHandle->ReadData(..., LibraryCodeOffset + ShaderEntry.Offset, ShaderEntry.Size, ...)` —— `ShaderCodeArchive.cpp:1278`、`:1335`。
- 命名：`ShaderArchive-<Library>-<ShaderFormat>-<Platform>.ushaderbytecode`（中间产物在 `Saved/Shaders/<Format>`）—— `ShaderCodeLibrary.cpp:375-378`、`:2523-2597`。

### 3.2 `FSerializedShaderArchive`：6 张盘上表 + 2 张派生表

`ShaderCodeArchive.h:88-128`：

| 数组 | 元素 | 语义 | 出处 |
|---|---|---|---|
| `ShaderMapHashes[]` | `FSHAHash`（20 B） | 库内每个 shader map 的键 = `FShaderMapResourceCode::ResourceHash` | `:88-128` |
| `ShaderHashes[]` | `FSHAHash` | 每个**去重后** shader 的输出哈希 = `OutputHash` | 同上 |
| `ShaderMapEntries[]` | `FShaderMapEntry` | `{ShaderIndicesOffset, NumShaders, FirstPreloadIndex, NumPreloadEntries}` | `:44-55` |
| `ShaderEntries[]` | `FShaderCodeEntry` | `{uint64 Offset, uint32 Size, uint32 UncompressedSize, uint8 Frequency}` | `:66-85` |
| `PreloadEntries[]` | `FFileCachePreloadEntry` | `{Offset, Size}` 连续区间，供预读合并 | `:88-128` |
| `ShaderIndices[]` | `uint32` | flat CSR：所有 map 的 shader 索引连续排布 | `:114-117` |
| `ShaderMapHashTable` / `ShaderHashTable` | `FHashTable` | **不入盘**，加载后重建 | `:127-128`；`ShaderCodeArchive.cpp:631-651` |

数量不变量（加载即校验）：`check(ShaderHashes.Num() == ShaderEntries.Num())` 与 `check(ShaderMapHashes.Num() == ShaderMapEntries.Num())` —— `ShaderCodeArchive.cpp:628-629`；chunk 化时 `checkf` 映射长度一致 —— `ShaderCodeLibrary.cpp:1963-1965`。

### 3.3 hash → blob 的两级索引

```
ResourceHash(20B)
  └─ u32 key = GetTypeHash(hash)
       └─ ShaderMapHashTable.First(key) → Next() 链 → 逐项 ShaderMapHashes[i] == Hash
            └─ ShaderMapEntry.ShaderIndicesOffset + i → ShaderIndices[...] → ShaderEntries[...]
```

- `FindShaderMap` —— `ShaderCodeArchive.cpp:121-137`；`FindShader` 同构 —— `:165-181`。
- `FHashTable` 是**分离链**：`uint32 Hash[HashSize]` 桶头 + `uint32 NextIndex[IndexSize]` 每元素一条链，`Add` 为头插 —— `Containers/HashTable.h:395-424`、`:209-260`。
- 桶数在 `Serialize` 的 loading 分支取 `min(0x10000, 1<<CeilLogTwo(Num))` —— `ShaderCodeArchive.cpp:634-650`。
- `GetShaderIndex(mapIdx, i)` —— `ShaderCodeArchive.h:399-403`、`ShaderCodeArchive.cpp:140-142`。
- 去重插入 `FindOrAddShader` 保持 `ShaderHashes`/`ShaderEntries` 平行并在失败时 `RemoveLastAddedShader()` 回退 —— `ShaderCodeArchive.cpp:184-202`、`:204-216`。
- 另一处（内存态）用**二分**而非哈希表：`FShaderMapResourceCode::FindShaderIndex` = `Algo::BinarySearch(ShaderHashes, InHash)`，而 `ShaderHashes` 在插入时按 `LowerBound` 保持有序 —— `ShaderResource.cpp:256-259`、`:274-293`。

### 3.4 `Finalize()`：偏移累加与预读区间

`ShaderCodeArchive.cpp:535-586`：

1. 按 index 顺序累加 `Entry.Offset`（**紧密排列，无对齐填充**）—— `:538-545`。
2. 对每张 map 收集其 shader 的 `(Offset,Size)`，按 Offset 排序，**合并间隙 ≤ `MaxByteGapAllowedInAPreload = 1024` 字节**的区间写入 `PreloadEntries`；`ShaderMapEntry.FirstPreloadIndex/NumPreloadEntries` 指向该组 —— `:547-584`。
3. `Gap >= 0` 断言保证不重叠 —— `:569-570`。

【事实】`PreloadEntries` 在非 native 路径上运行期**未被消费**：`PreloadShaderMap` 实际逐 shader `ReadData`（`ShaderCodeArchive.cpp:1310-1345`），`GetPreloadEntries()` 在 `Engine/Source` 内除定义/dump 外无调用点（`ShaderCodeArchive.h:121`）。`FSerializedShaderArchive` 会整体传给平台原生库 `IShaderFormat::CreateShaderArchive(...)`（`ShaderCodeLibrary.cpp:2649-2665`），预读区间主要服务 native library。

### 3.5 mmap 选项与压缩粒度

- `USE_MMAPPED_SHADERARCHIVE` 默认 0（`ShaderCodeArchive.h:33-36`）。开启时序列化改为 `TArrayView` 直接指向映射内存，且强制只接受 `FStaticMemoryReader`，否则 `Fatal`（`ShaderCodeArchive.cpp:590-618`）；`FShaderCodeEntry` 会被 `#pragma pack(1)`（`ShaderCodeArchive.h:63-85`）。
- 压缩是**单 shader 粒度**：`Size == UncompressedSize` 表示未压缩（直接 memcpy），否则 Oodle（`ShaderCodeArchive.cpp:520-532`）。
- 解压失败即崩溃（设计如此）—— `ShaderCodeArchive.h:485-490`（注释）+ `ShaderCodeArchive.cpp:471-518`。

【本树补丁】当前树 `FShaderCodeEntry` 是**未 pack** 的 `{u64,u32,u32,u8}`（`ShaderCodeArchive.h:66-85`，`USE_MMAPPED_SHADERARCHIVE=0`），照抄会引入编译器填充差异。

### 3.6 IoStore 变体（UE5 实际出货路径）

- **库级 chunk id** = `CityHash64(lower("<LibraryName>-<FormatName>"))` + `EIoChunkType::ShaderCodeLibrary` —— `ShaderCodeArchive.cpp:1495-1501`。
- **shader 级 chunk id** = shader hash 前 **11 字节** + 1 字节类型 —— `ShaderCodeArchive.cpp:1503-1511`。
- **头部**：`[uint32 Version=1][ShaderMapHashes][ShaderHashes][ShaderGroupIoHashes][ShaderMapEntries][ShaderEntries][ShaderGroupEntries][ShaderIndices]` —— `ShaderCodeArchive.h:573-601`、`ShaderCodeArchive.cpp:1940-1957`，`CurrentVersion = 1` 在 `ShaderCodeArchive.h:710`。
- **分组压缩**（关键设计）：
  1. 按"被同一组 shader map 引用"聚簇；`ShaderToShadermapsArray` 排序先按引用 map 数、再按索引（保证确定性）—— `ShaderCodeArchive.cpp:1538-1620`；
  2. 按 RT 与非 RT 拆分（仅 `PCD3D_SM5`）—— `:1546`；
  3. 按 `r.ShaderCodeLibrary.MaxShaderGroupSize` 贪心均分 —— `:1699-1787`；
  4. 组内按 `UncompressedSize` 升序排列以提升压缩率 —— `:1636-1656`。
- **组哈希** = `SHA1(组内 shader hash ‖ 各 shader UncompressedSize ‖ UTF8(FormatName))`（注释明确：photocopy hash 不含 optional data，故必须补 size 与 format 以降低跨格式碰撞）—— `ShaderCodeArchive.cpp:1669-1692`。
- 若压缩后不划算，`CompressedSize == UncompressedSize` 即"存原始"—— `ShaderCodeArchive.h:566-570`。
- 组 chunk 的 load-order 因子取组内最小 shader index —— `IoStoreUtilities.cpp:2277-2284`。

### 3.7 `.assetinfo.json`（map → 资产；事实上的 manifest）

- 文件名：`ShaderAssetInfo-<Lib>-<Format>-<Platform>.assetinfo.json` —— `ShaderCodeLibrary.cpp:395-398`。
- 结构：`{AssetInfoVersion: 2, ShaderCodeToAssets: [{ShaderMapHash, Assets: [...]}]}` —— `ShaderCodeArchive.cpp:655-708`。
- 读侧校验 `AssetInfoVersion == CurrentVersion(2)` 并逐字段容错 —— `ShaderCodeArchive.cpp:716-810`。
- 【本树补丁】写入时对 hash 与资产名两个数组都排序 —— `ShaderCodeArchive.cpp:672-695`。
- IoStore 打包时**缺它直接失败返回**（不是可选项）—— `IoStoreUtilities.cpp:2204-2210`。

### 3.8 全局 shader cache `.bin`

- 文件名 `Engine/GlobalShaderCache-<PlatformName>.bin` —— `ShaderCompiler.cpp:5031-5034`；预读版本 `../../../Engine/GlobalShaderCache-SP_<IniPlatformName>.bin` —— `:5013`；可覆盖 `Engine/OverrideGlobalShaderCache-*.bin`（仅 dev）—— `:5019-5029`、`:5190-5217`。
- 布局：`int32 NumSections` + 依次 N 个 `FShaderMapBase::Serialize(Ctx)`；写侧对 section 键排序【本树补丁】—— `GlobalShader.cpp:779-793`；读侧 `:795-812`。
- section 键 = `FHashedName(源文件名)`，不是 map hash —— `GlobalShader.h:122-138`、`GlobalShader.cpp:752-777`；`GetShader` 用 `ShaderType->GetHashedShaderFilename()` 定位 section 后，再在 section 内按 `(ShaderType, PermutationId)` 二分（`MakeShaderHash` + `FMemoryImageHashTable`）—— `GlobalShader.cpp:601-611`、`ShaderMap.cpp:1025-1072`。
- 【事实】`.bin` 里**没有字节码**：cook 时 `SaveGlobalShaderFile` 给 `FMemoryWriter` 挂了 `FArchiveSavePackageDataBuffer(TargetPlatform)`，于是 `Ar.IsCooking()` 为真（`Archive.h:632-634`、`ArchiveSavePackageDataBuffer.h:25-36, 60-67`）→ 全局 shader 的 `bShareCode` 为真 → 字节码进 "Global" 库，`.bin` 只留结构与 `ResourceHash`。**这就是运行期必须先开 "Global" 库的原因。**

### 3.9 稳定键 `.shk` 与稳定缓存 `.spc`

| 文件 | magic | 版本 | 内容 | 出处 |
|---|---|---|---|---|
| `.shk` | `'STBLSHDR'` | `Current = 1` | `NumEntries` + 稳定键条目（`class/object path` + `ShaderClass` + `TargetFrequency` …） | `PipelineCacheUtilities.cpp:27-53`、`:2284-2293` |
| `.spc` | `'STBLCACH'` | `Current = AddRTPSOShaderBindingLayout = 8` | 头里带 **`Sizeof_FPipelineCacheFileFormatPSO`**（结构体大小做兼容性硬校验）、稳定键条目数、置换组数、数据长度、未压缩长度、目标平台字符串 | `PipelineCacheUtilities.cpp:58-111` |

- `.spc` 默认压缩 `NAME_Oodle` —— `PipelineCacheUtilities.cpp:111`。
- `.shk` 运行时也可加载：`UE_WITH_PIPELINE_CACHE_UTILITIES = (WITH_EDITOR || !UE_BUILD_SHIPPING)` —— `PipelineCacheUtilities.h:7-8`。
- 命名：`Metadata/PipelineCaches/ShaderStableInfo-<Library>-<Platform>.shk`（cook 期写）—— `ShaderCodeLibrary.cpp:85-90`、`:382`、`:4750-4845`。

### 3.10 PSO 缓存 `.rec.upipelinecache` / `.upipelinecache`

**容器（两种文件共用同一格式）** —— `PipelineFileCache.cpp:290-316`：

```
[Header]
  u64  Magic        = 'PIPECACH'                                  :93
  u32  Version      = FPipelineCacheFileFormatCurrentVersion      （本树 30 = VariableRateShading；Epic 至 29 = AddRTPSOShaderBindingLayout）:88-99、:97
  u32  GameVersion                                                :290-316
  TEnumAsByte<EShaderPlatform> Platform                            :290-316
  FGuid Guid                                                       :290-316
  u64  TableOffset  （TOC 绝对偏移，必须 < TotalSize）              :290-316 / :1969
  i64  LastGCUnixTime（仅 Version >= LastUsedTime(22) 序列化）      :290-316
[PSO blob ...]                                                     （每条按 Type 分支，见下）
[TOC]
  u64 Magic = 'TOCSTAR2'                                           :94
  PSOOrder SortedOrder                                             :1788-1789
  TMap<u32, FPipelineCacheFileFormatPSOMetaData>                   :1789
[u64 Magic = 'EOF-MARK']                                           :95（写 :1884-1888；读校验 :1820-1831）
```

- 版本演进枚举 `FirstWorking=7 … AddRTPSOShaderBindingLayout=29`（本树到 30）—— `PipelineFileCache.cpp:64-99`。
- **每条 TOC 元数据**：`FileOffset(u64) / FileSize(u64) / FileGuid / FPipelineStateStats / TSet<FSHAHash> Shaders / UsageMask(u64) / LastUsedUnixTime / EngineFlags(u16)`，均按版本条件序列化 —— `PipelineFileCache.cpp:334-448`（字段序列化 `:402-447`）。
- `FPipelineStateStats` = `FirstFrameUsed / LastFrameUsed / CreateCount / TotalBindCount / PSOHash(u32)` —— `PipelineFileCache.h:79-103`，序列化 `PipelineFileCache.cpp:318-327`。
- **PSO 描述符本体**（`PipelineFileCache.cpp:1281-1456`），按 `Type` 分支：
  - `Compute`：只存 compute shader 的 `FSHAHash`（`:1292-1301`）。
  - `Graphics`：VS/PS/GS（+ 老版本 Hull/Domain `:1308-1314`）、Mesh/AS（`:1315-1319`）、`VertexDescriptor`、`BlendState`、`RasterizerState`、`DepthStencilState`、8 组 `RenderTargetFormats/RenderTargetFlags`、`RenderTargetsActive`、`MSAASamples`、`PrimitiveType`、`DepthStencilFormat/Flags`、四种 Load/Store action、`SubpassHint/SubpassIndex`、`MultiViewCount`、`bHasFragmentDensityAttachment`、`bAllowVariableRateShading/ShadingRate`（`:1415-1422`，本树补丁）、`bDepthBounds`（`:1424-1427`）。
  - `RayTracing`：`ShaderHash` + `Frequency` + `ShaderBindingLayout`（`:1431-1449`）。
- **`UsageMask` / `BindCount` 明确不进 PSO blob**（`:1285-1288` 注释 "Ignore … during serialization"），只活在 TOC 元数据里；`PSO_COOKONLY_DATA` 定义为 `(WITH_EDITOR || IS_PROGRAM)`（`PipelineFileCache.h:20-26`），注释还说明"PSO 在不同 Mask 下必须能比较相等"（`:24`）。

**键：`uint32` 哈希 + 全量相等**（不是 64 位、不是唯一 id）：

- `GetTypeHash(const FPipelineCacheFileFormatPSO&)` 返回 `uint32`，实现是 `FCrc::MemCrc32` 逐字段滚动 —— `PipelineFileCache.cpp:1181-1279`。
- 真正的键语义由 `operator==` 定义：`Type` + `VertexDescriptor` 逐元素 memcmp + 全部 shader hash + PrimitiveType/RT 数量/MSAA/DS 格式与 flags/Load-Store/Subpass/MultiView/FragmentDensity/VRS/DepthBounds + `BlendState`/`RasterizerState`/`DepthStencilState`/`RenderTargetFormats`/`RenderTargetFlags` 整块 `FMemory::Memcmp` —— `PipelineFileCache.cpp:1639-1708`。
- 【事实】哈希是状态**子集**：`RasterizerState.DepthClipMode` 没进 CRC（`:1244-1248` 只 CRC 了 DepthBias/SlopeScale/Fill/Cull/bAllowMSAA），只由 `operator==` 的 memcmp 兜底（`:1688`）。**所以必须用 "hash 分桶 + 全量 equal"，不能把 32 位 hash 当唯一键存盘后直接信。**
- 未被存入、只能推导的字段：`DepthStencilAccess`、`StatePrecachePSOHash`、各 RHI 私有状态。这正是【本树补丁】`r.ShaderPipelineCache.DeriveDepthStencilAccess` 要"反推"的东西（`ShaderPipelineCache.cpp:735-743`、`:1115-1139`），注释给出量化：676/686 条 PSO 因该字段掉键。

### 3.11 拒绝矩阵：什么让"库"拒绝一个错的 build / 平台

| 层 | 校验 | 失败行为 | 证据 |
|---|---|---|---|
| 单体库 | `uint32 Version == GShaderCodeArchiveVersion(2)` | 整库**不打开**，静默降级为"缺失" | `ShaderCodeLibrary.cpp:1010-1035` |
| IoStore 库 | `Version == CurrentVersion(1)`（探测 chunk 存在性 + 读头后比对） | 返回 `nullptr`，该库视为不存在 | `ShaderCodeArchive.cpp:1959-2006`、`:1973-1975` |
| asset info | `AssetInfoVersion == 2` | 逐字段容错读取；打包期缺失则**直接失败** | `ShaderCodeArchive.cpp:743-749`；`IoStoreUtilities.cpp:2204-2210` |
| 平台（文件名） | `ShaderArchive-<Lib>-<Format>-<Platform>`，format 段允许含 `-`（正则 `^ShaderArchive\-(\w*)\-([\w\-]*)\.ushaderbytecode$`） | 名字对不上就找不到文件 | `ShaderCodeLibrary.cpp:375-378`、`:89`、`:1002-1006` |
| 平台（内嵌） | 每张 shader map 内嵌 `FName ShaderPlatformName`；加载后回写 `ShaderPlatform` | 只有该值等于 `GMaxRHIShaderPlatform` 时才报"缺资源" | `ShaderMap.cpp:347-349`、`:387-407` |
| 进程级 | `check(GetRuntimeShaderPlatform() == ShaderPlatform)`；`FShaderLibrariesCollection(ShaderPlatform, false)` | 断言：一个进程只服务一个运行时平台 | `ShaderCodeLibrary.cpp:4290-4297` |
| 逻辑库名 | `FindShaderLibraryForShaderMap` 只在自己打开的 component 里找；`ContainsShaderCode(Hash, LogicalLibraryName)` 额外比对库名 | 查不到 = miss | `ShaderCodeLibrary.cpp:3608-3621`、`:3703-3708` |
| 结构自洽 | `check(ShaderHashes.Num()==ShaderEntries.Num())` 等 | 断言（加载即暴露） | `ShaderCodeArchive.cpp:628-629` |
| PSO 文件 | `Magic + Version + GameVersion + Platform` **四元组全等**，且 `TableOffset < TotalSize`、TOC/EOF magic 校验 | 整文件忽略，并**逐项打印**哪一项不同 | `PipelineFileCache.cpp:1959`、`:1985-1994`、`:1969`、`:1810-1831` |
| PSO 合并 | `GameVersion`/`Platform`/`Version` 全等，否则分别报 `Incompatible game versions` / `file versions` | 合并失败 | `PipelineFileCache.cpp:4343-4480` |
| PSO 单条 | `Verify()`：shader 非空、mesh shader 与 VS 互斥、`RenderTargetsActive <= MaxSimultaneousRenderTargets`、`MSAASamples <= 16`、枚举在范围内、顶点元素类型合法 | 加载期丢弃 / 标记 | `PipelineFileCache.cpp:1060-1175` |
| `.spc` | 版本 + **`Sizeof_FPipelineCacheFileFormatPSO`** 结构体大小 | 视为不兼容 | `PipelineCacheUtilities.cpp:58-111` |

【事实】**没有全局 build-id / cook-id 校验**。整套设计的取舍是：任何内容变化都会改变 key，于是表现为"新 key 找不到"，而不是"发现旧库过期"（`ShaderCodeLibrary.cpp:1010-1012`；`ShaderMap.cpp:401-407`）。唯一与"反向不一致（同一 key 不同输出）"有关的是稳定键合并告警：`FEditorShaderStableInfo::EMergeRule::OverwriteUnmodifiedWarnModified` 对同一稳定键但不同 `OutputHash` 告警并保留旧值（`ShaderCodeLibrary.cpp:2911-2937`）。

### 3.12 四种哈希各管什么

| 哈希 | 算法与输入 | 性质 | 证据 |
|---|---|---|---|
| **源哈希** `FShaderType::GetSourceHash(Platform)` | = `GetShaderFileHash(GetShaderFilename(), Platform)`；实际是 `SHA1(该文件所有 include 的原始文本 ‖ 该文件原始文本)`，按 `(Platform, VirtualPath)` 缓存 | **平台参数化**（同文件在不同平台可能映射到不同 `Platform/<Name>/` 目录）；不预处理、不含宏、不含 `PermutationId` | `Shader.cpp:584-587`；`ShaderCore.cpp:2993-3050`、`:3058-3124`、`:2183-2190`、`:2269` |
| **输出哈希** `FShaderCompilerOutput::OutputHash` | `SHA1(未压缩编译产物去掉 optional data ‖ ParameterMap 哈希)`；注释明确"不哈希 optional attachments，否则无法共享" | 去重的唯一依据；**成功作业必须非零** | `ShaderCore.cpp:1396-1412`；`ShaderCompilerUtil.cpp:513-514` |
| **map 哈希** `FShaderMapResourceCode::ResourceHash` | `SHA1(ShaderHashes[] 整个数组)`，而 `ShaderHashes` 插入时按 `LowerBound` 保持有序 | 与插入顺序无关，等价于对集合做规范哈希 | `ShaderResource.cpp:232-243`、`:274-293` |
| **map 内容哈希** `FShaderMapContent::UpdateHash` / `FMaterialShaderMapLayout::ShaderMapHash` | 逐 shader 混入 `(TypeHash, PermutationId)` + pipeline TypeName 哈希；Layout 版只混入**被接受的**项 | "期望集合 vs 实际集合"的一次标量比较 | `ShaderMap.cpp:1074-1089`；`MaterialShader.cpp:3019-3036`、`:3096-3097` |

【事实】平台隔离靠**文件名 + 每 map 内嵌 `ShaderPlatformName`**，不靠哈希（`ShaderMap.cpp:347-349`、`:387-407`）。cook 的 `FShaderJobKey` 另带 `SourceHash`/`VFSourceHash`（`Shader.cpp:774-779`）。
【事实】IoStore 组哈希额外混入 `UncompressedSize` 与 `FormatName`，代码注释直言"shader hash 不含 optional data，跨格式不可靠"（`ShaderCodeArchive.cpp:1678-1692`）。

### 3.13 顺序确定性（决定"两次 cook 是否字节一致"）

- 默认保存顺序 = 添加顺序；需要确定性时走 `bDeterministicShaderCodeOrder`（`CookOnTheFlyServer.cpp:8900-8913`）→【本树补丁】`SortForDeterministicOutput()`：shader 按 hash 升序重排、shader map 按 hash 升序重排、每张 map 的 `ShaderIndices` 段内排序，并重建两张 `FHashTable`（`ShaderCodeLibrary.cpp:2391-2521`）。
- IoStore 分组排序的 tie-break 全部显式化（引用 map 数 → map 索引序列 → shader 索引；组内 size → compressed size → frequency → offset）—— `ShaderCodeArchive.cpp:1598-1620`、`:1636-1656`。
- 【本树补丁】`.assetinfo.json` 的 hash 与资产名双排序（`ShaderCodeArchive.cpp:672-695`）、per-chunk 诊断 JSON（`ShaderCodeLibrary.cpp:1979-1982`、`:4056-4062`）。

---

## 4. 变体枚举与合法性裁决

### 4.1 三道闸门：非法组合在"进入作业队列"之前就消失

**闸门 1 —— 频率级（所有类型共享，用户回调之前短路）**

```cpp
static bool ShouldCompileShaderFrequency(EShaderFrequency Frequency, EShaderPlatform ShaderPlatform) {
    if (IsMobilePlatform(ShaderPlatform))
        return Frequency == SF_Vertex || Frequency == SF_Pixel || Frequency == SF_Compute;
    return true;
}
bool FShaderType::ShouldCompilePermutation(const FShaderPermutationParameters& Parameters) const {
    return ShouldCompileShaderFrequency((EShaderFrequency)Frequency, Parameters.Platform)
        && (*ShouldCompilePermutationRef)(Parameters);
}
```
—— `Shader.cpp:450-463`。

【事实】"移动平台没有 geometry/tessellation/hull"这类规则被抽到基类，**用户实现不必重复判断**，且**用户谓词只有在平台级合法时才会被调用**。

**闸门 2 —— 全局 shader：类型级先筛，perm 级在提交时筛**

`FGlobalShaderMapId` 构造函数（`GlobalShader.cpp:379-468`）：

```cpp
for (int32 PermutationId = 0; PermutationId < GlobalShaderType->GetPermutationCount(); PermutationId++) {
    if (GlobalShaderType->ShouldCompilePermutation(Platform, PermutationId, PermutationFlags)) { bList = true; break; }
}
if (bList) ShaderTypes.Add(GlobalShaderType);      // :404-416
```
【事实】**只要该类型有任意一个 perm 合法，整个类型进依赖表**；逐个 perm 的取舍发生在提交作业时（`ShaderCompiler.cpp:4745`）。管线则要求**全部 stage 都合法**才收录（`GlobalShader.cpp:426-444`，`NumStagesNeeded == StageTypes.Num()`）。

**闸门 3 —— 材质：缓存化的 Layout 解析器（本报告最推荐照抄的一处）**

`FMaterialShaderMapLayoutCache` 核心循环（`MaterialShader.cpp:3000-3098`）：

```cpp
for (FShaderType* BaseShaderType : SortedMaterialShaderTypes) {                       // :3008
    for (int32 PermutationId = 0; PermutationId < PermutationCount; ++PermutationId) {
        if (ShaderType->ShouldCompilePermutation(Platform, MaterialParameters, PermutationId, Flags)) {
            Layout.Shaders.Add(FShaderLayoutEntry(ShaderType, PermutationId));        // :3017
            Hasher.Update(&TypeName, sizeof(TypeName));                               // :3020
            Hasher.Update(&PermutationId, sizeof(PermutationId));                     // :3021
        }
    }
}
for (FVertexFactoryType* VertexFactoryType : FVertexFactoryType::GetSortedMaterialTypes()) {  // :3041
    if (!FMeshMaterialShaderType::ShouldCompileVertexFactoryPermutation(...)) continue;       // :3048-3051
    for (int32 PermutationId = 0; ...) {
        if (ShaderType->ShouldCompilePermutation(Platform, MaterialParameters, VertexFactoryType, PermutationId, Flags)) { ... }  // :3056
    }
}
Hasher.Final();  Hasher.GetHash(Layout.ShaderMapHash.Hash);                           // :3096-3097
```

- 缓存键 = `(EShaderPlatform, EShaderPermutationFlags, FMaterialShaderParameters)`；入口 `AcquireMaterialShaderMapLayout`（`MaterialShader.cpp:3107-3110`）；容器 `FMaterialShaderMapLayoutCache::Get()`（`:3100-3105`，内部 `TArray<TUniquePtr<FMaterialShaderMapLayout>>` + `FHashTable` + `FRWLock`）。
- 输出结构 `FMaterialShaderMapLayout`（`MaterialShaderMapLayout.h:42-47`）+ `FShaderMapLayout`（`:26-32`：`Platform` + `TArray<FShaderLayoutEntry>{Type*, PermutationId}` + `TArray<FShaderPipelineType*>`）。
- **`ShaderMapHash` 的语义**：只由"被接受的 `(Type, PermId)`"与"被接受的 Pipeline"滚动哈希而成（`:3019-3021`、`:3035-3036`、`:3064-3066`、`:3089-3090`），**被否掉的组合不参与**。

由此 `IsComplete` 变成一次标量比较（`MaterialShader.cpp:3122-3128`）：

```cpp
EShaderPermutationFlags Flags = ShaderMapId.GetPermutationFlags() & ~EShaderPermutationFlags::IsODSCOnly;
const FMaterialShaderMapLayout& Layout = AcquireMaterialShaderMapLayout(Platform, Flags, MaterialParameters);
if (Layout.ShaderMapHash == LocalContent->ShaderContentHash) return true;
```

【事实】运行期复核同一套判定用 lambda 收束：`ShouldCacheShaderType`（`MaterialShared.cpp:3887-3909`）—— 先 `ShouldCache(ShaderPlatform, ShaderType, VF)`（`:3889`），再对 material shader 调 `ShouldCompilePermutation`（`:3897`），对 mesh material shader 同时要求 `ShouldCompileVertexFactoryPermutation && ShouldCompilePermutation`（`:3903-3905`）；任一 stage 不合法即 `return false`（整条管线放弃，`:3970-3973`）。

### 4.2 裁决输入：`Flags` 不是手填，而是从布局参数推导

```cpp
struct FShaderPermutationParameters {   // ShaderPermutation.h:26-44
    const EShaderPlatform Platform;     // "Shader platform to compile to."
    const int32           PermutationId;
    const EShaderPermutationFlags Flags;
};
```
`EShaderPermutationFlags`：`None` / `HasEditorOnlyData` / `IsODSCOnly`（`ShaderPermutation.h:18-24`）；默认构造带 `HasEditorOnlyData`（`:38`，为向后兼容）。

产出点 `GetShaderPermutationFlags`：

```cpp
EShaderPermutationFlags Result = GAdditionalShaderPermutationFlags;
if (LayoutParams.WithEditorOnly()) Result |= EShaderPermutationFlags::HasEditorOnlyData;
return Result;
```
—— `Shader.cpp:2881-2889`。

【事实】**Flags 由 `FPlatformTypeLayoutParameters` 推导**，因此"编辑器专用数据"这种决策只有一处真理源，不会出现"key 说是 editor、实际编出来是 game"的错配。`IsODSCOnly` 则是**正交于平台**的第三态（`ShaderPermutation.h:22`），并被 `IsComplete` 显式排除（`MaterialShader.cpp:3122-3123`）。

### 4.3 轴原语与混合进制编码

| 原语 | 定义 | `PermutationCount` | 值 → id |
|---|---|---|---|
| `FShaderPermutationBool` | `ShaderPermutation.h:46-79` | `2`（`:53`） | `E ? 1 : 0`（`:62-65`） |
| `TShaderPermutationInt<T,Dim,First>` | `:82-122` | `TDimensionSize`（`:90`） | `E - First`，越界 `checkf`（`:105-107`） |
| `TShaderPermutationSparseInt<Ts...>` | `:125-196` | 递归累加（`:163`） | 线性搜索（`:172-179`），未命中 `checkf(false)`（`:144`） |
| `TShaderPermutationDomain<Ts...>` | `:227-463` | 各维乘积（`:379`） | 见下 |

四种原语统一 `IsMultiDimensional = false`，只有 `TShaderPermutationDomain` 是 `true`（`:236`、`:373`）—— 该标志唯一作用是**选择 `ModifyCompilationEnvironment` 的分派策略**。

```cpp
static constexpr int32 PermutationCount = Super::PermutationCount * TDimension::PermutationCount;   // :379
explicit TShaderPermutationDomain<TDimension, Ts...>(int32 PermutationId)
    : DimensionValue(TDimension::FromDimensionValueId(PermutationId % TDimension::PermutationCount))  // :389
    , Tail(PermutationId / TDimension::PermutationCount)                                              // :390
{ checkf(PermutationId >= 0 && PermutationId < PermutationCount, TEXT("Invalid shader permutation id %i."), PermutationId); }
int32 ToDimensionValueId() const {
    return TDimension::ToDimensionValueId(DimensionValue) + TDimension::PermutationCount * Tail.ToDimensionValueId();  // :432-435
}
```
【事实】`id` 的进制从头部维度开始，逐位 `%` / `/`；空域返回 0（`:279`、`:284`），故 `FShaderPermutationNone = TShaderPermutationDomain<>` 天然是 id 0（`:467`）。
【事实】`.Set<>/.Get<>` 用 `std::is_same_v` + 编译期 `static_assert(sizeof(...)==0)`（`:257`、`:267`）—— **维度写错名字是编译错误，不是运行期错误**。

宏（`ShaderPermutation.h:471-522`）：`SHADER_PERMUTATION_BOOL`、`SHADER_PERMUTATION_INT`、`SHADER_PERMUTATION_RANGE_INT`、`SHADER_PERMUTATION_SPARSE_INT`、`SHADER_PERMUTATION_ENUM_CLASS`。每个宏都生成 `static constexpr const TCHAR* DefineName`（`:474`、`:485`），**宏名即 HLSL 里的 `#define` 名，不可分叉**。

### 4.4 `ModifyCompilationEnvironment` 的语义：轴即 define，单点注入

域 → 编译宏只有两条分派（`ShaderPermutation.h:305-361`，`TShaderPermutationDomainSpetialization<bool>`）：

- `false`（叶维度）：直接 `OutEnvironment.SetDefine(TDimension::DefineName, TDimension::ToDefineValue(...))`（`:319`）。
- `true`（嵌套域）：先调子域自己的 `ModifyCompilationEnvironment`，再递归 Tail（`:343-347`）。

【事实】因此作者**只写"额外"的 define**，维度对应的 define 由 domain 自动产生；`DefineName` 与 `ToDefineValue` 同源，根除"C++ 侧叫 A、HLSL 侧叫 B"的命名漂移。

【事实】`FShaderType::ModifyCompilationEnvironment` 的**实现整体被 `#if WITH_EDITOR` 包住**（`Shader.cpp:476-573`，`#endif` 在 `:573`）；其声明与函数指针成员同样在编辑器块内（`Shader.h:1350-1370`、`:1576-1581`）。运行期不生成 define —— 因为运行期不编译。

【事实】框架侧另有一次"环境整体再哈希"，即 `_EMH_`（Environment Modification Hash）：全局在 `ShaderCompilerEditor.cpp:187-207`（对每个合法 perm 调 `SetupCompileEnvironment` 后 `SerializeEverythingButFiles`），材质在 `MaterialShader.cpp:283-319`。这是"define 与 key 一致性"的保险丝。

### 4.5 cook 期到底枚举了什么

| 对象 | 枚举粒度 | 数量级 | 证据 |
|---|---|---|---|
| 全局 shader | 类型 × perm（类型级先筛，perm 级提交时筛） | 类型数由注册表决定；**单类型 perm 峰值 832**（Nanite culling）/ **1304**（Substrate 下 `FDeferredLightPS`） | `GlobalShader.cpp:379-468`；`ShaderCompiler.cpp:4782-4791` |
| 材质 shader | 材质 × 类型 × perm ×（quality × feature level） | 材质数 × 该材质的合法 perm 数（由 Layout 决定） | `MaterialShader.cpp:3000-3098`；平台/质量/特性档进 id `MaterialShared.cpp:755-765` |
| mesh material | 再 × VF | 再乘 VF 数 | `MaterialShader.cpp:3041-3056` |
| pipeline | 全 stage 齐备才算 | 只收录 `NumStagesNeeded == StageTypes.Num()` 的 | `GlobalShader.cpp:426-444`；`MaterialShared.cpp:3970-3973` |

【事实】上限告警是 `ensure` + 人可读诊断，不是硬失败（`ShaderCompiler.cpp:4782-4791`）：
```cpp
int32 PermutationCountLimit = 832;      // Nanite culling 峰值
if (Substrate::IsSubstrateEnabled()) PermutationCountLimit = 1304;   // FDeferredLightPS 峰值
ensureMsgf(PermutationCountToCompile <= PermutationCountLimit,
           TEXT("Global shader %s has %i permutations: probably more than it needs."), ...);
```
并逐类型打印 `"%s (%i out of %i)"`（`:4793-4797`）—— **实际编译数 / 总声明数，让膨胀与裁剪都可见**。

### 4.6 "没编"与"编了但被丢弃"是两件事

| 情形 | 发生位置 | 结果 |
|---|---|---|
| 平台频率不支持（移动端 GS/HS/DS） | `Shader.cpp:450-457` | 枚举期丢弃，**无日志** |
| 作者谓词返回 false | `Shader.cpp:460-463` | 枚举期丢弃，**无日志** |
| 全局类型无任一合法 perm | `GlobalShader.cpp:404-416` | 整个类型不进依赖表 |
| 全局类型有合法 perm，但某个 perm 非法 | `ShaderCompiler.cpp:4745` | 提交期跳过该 perm |
| 管线任一 stage 非法 | `GlobalShader.cpp:426-444`；`MaterialShared.cpp:3970-3973` | 整条管线不收录 |
| `IsODSCOnly` | `MaterialShader.cpp:3122-3123` | 不进 map，只在 ODSC 请求时编 |
| 运行期 map 不完整（缺 perm） | `MaterialShader.cpp:3122-3128`；`MaterialShared.cpp:3136-3149` | `IsComplete=false` → 材质编译失败 → 降级或 Fatal（§6） |

【事实】`ShaderMapHash` 只覆盖"被接受项"，所以**"裁剪结果"与"完整性判据"是同一个数** —— 这是这套设计最省事的一处（`MaterialShader.cpp:3096-3097`、`:3122-3128`）。

---

## 5. 平台归属：编译目标是 cook 的属性，不是设备的属性

### 5.1 为什么它是 cook 属性：五条独立证据

| # | 证据 | 说明 | 出处 |
|---|---|---|---|
| 1 | `EShaderPlatform` 是 `uint16` **封闭枚举**，带 `static_assert(SP_NumPlatforms <= (1 << SP_NumBits))`；注释明令"不要在这里加新平台，只能加在 `SP_StaticPlatform_Last` 之下" | 平台集合在**编译期**就固定，因此可压成 16 位进 key（`Shader.h:705`、`:730`）、可当模板参数、可让编译器把无关分支编掉 | `RHIShaderPlatform.h:10-61`、`:30-31`、`:34-36`、`:58-61` |
| 2 | 平台能力~90 个 bitfield 全部**从磁盘 ini 解析**（`[ShaderPlatform <Name>]` section），`ShaderFormat` 缺失即 `checkf` 失败 | 一个平台"存在与否、能力如何"完全由 cook 机器磁盘上的 ini 决定，与运行机器无关 | `DataDrivenShaderPlatformInfo.cpp:369-501`、`:195-197`、`:172-189`（`MaxSamplers=16` 默认） |
| 3 | `bNeedsOfflineCompiler` 是显式能力位 | "这个平台必须离线编"写进平台描述本身 | `DataDrivenShaderPlatformInfo.h:74` |
| 4 | 编译 key 里带 **`ShaderFormatVersion(Format)`**，其值来自 `GetTargetPlatformManagerRef()` | 后端版本属于平台/target 侧信息，不进 key 就等于"换编译器不失效" | `ShaderCore.cpp:4156-4157`；`ShaderCompilerEditor.cpp:180-181` |
| 5 | 产物是**按平台命名、按平台分文件**的库 | 没有"一个库多平台"的形态 | `ShaderCodeLibrary.cpp:375-378`、`:1002-1006` |

【事实】cook 主循环确实是"遍历平台 → 遍历该平台的格式"：
```cpp
for (const ITargetPlatform* TargetPlatform : BeginContext.TargetPlatforms) {          // CookOnTheFlyServer.cpp:8890
    FConfigCacheIni::LoadLocalIniFile(PlatformIniFile, TEXT("Engine"), true, *TargetPlatform->IniPlatformName());   // :8896
    PlatformIniFile.GetBool(TEXT("DevOptions.Shaders"), TEXT("NeedsShaderStableKeys"), bNeedShaderStableKeys);        // :8897
    TArray<FName> ShaderFormats;
    TargetPlatform->GetAllTargetedShaderFormats(ShaderFormats);                       // :8906
    for (FName& Format : ShaderFormats) { ... NewDesc.bNeedsStableKeys / bNeedsDeterministicOrder ... }               // :8908-8917
    if (ShaderFormats.Num() > 0) FShaderLibraryCooker::CookShaderFormats(ShaderFormatsWithStableKeys);               // :8919
}
```

### 5.2 五步解析链：字符串入口，枚举落地

```
平台名(string)  →  ITargetPlatform  →  ShaderFormat[]  →  EShaderPlatform  →  {能力位 + ShaderPropertiesHash}
                   FindTargetPlatform    GetAllTargeted     ShaderFormatToLegacy    ParseDataDrivenShaderInfo
ShaderCompilerEditor.cpp:325   :342            :404        DataDrivenShaderPlatformInfo.cpp:369-501
```

- `FindTargetPlatform(Args.PlatformName)` 失败只 `Display` 日志并返回（`ShaderCompilerEditor.cpp:317-330`）。
- **一个 cook 目标可对应多个 `EShaderPlatform`**（同平台同时产 SM5/SM6），所以内层还要按格式再循环一次：
  ```cpp
  for (int32 FormatIndex = 0; FormatIndex < DesiredShaderFormats.Num(); FormatIndex++) {
      const EShaderPlatform ShaderPlatform = ShaderFormatToLegacyShaderPlatform(DesiredShaderFormats[FormatIndex]);   // :404
      if (ShaderPlatform == Args.ShaderPlatform || Args.ShaderPlatform == SP_NumPlatforms) { ... }                    // :407
  }
  ```
  —— `ShaderCompilerEditor.cpp:341-407`。
- `SP_NumPlatforms` 被当作"全部"的通配哨兵（`:407`）—— UE 用哨兵值代替 optional 的常见写法。
- `FShaderRecompileData` 第一字段是 `FString PlatformName`（`ShaderCompiler.h:1459`），随后 `EShaderPlatform ShaderPlatform = SP_NumPlatforms`（`:1462`）—— **字符串入口 + 枚举落地，两级平台标识并存**，因为字符串能跨进程/跨会话，枚举只在进程内。
- 反向映射：`LegacyShaderPlatformToShaderFormat(Platform) = FDataDrivenShaderPlatformInfo::GetShaderFormat(Platform)`，以及 `ShaderFormatToLegacyShaderPlatform` —— `RHIStrings.cpp:238-246`。

### 5.3 能力集合必须整体哈希成一个数

`FDataDrivenShaderPlatformInfo::Initialize`（`DataDrivenShaderPlatformInfo.cpp:205-229`）：

```cpp
Info.ShaderPropertiesHash = 0;
FString ShaderPropertiesString = Info.Name.GetPlainNameString();                       // :206
#define ADD_TO_PROPERTIES_STRING(SettingName, SettingValue)                            \
    ShaderPropertiesString += TEXT(#SettingName);                                      \
    ShaderPropertiesString += FString::Printf(TEXT("_%d"), SettingValue);              // :208-210
```

【事实】把**每一个能力项的名字+值**拼进一个字符串再哈希成 `ShaderPropertiesHash`。这是"平台能力变化必须使 shader key 失效"的最直接实现：任一能力位翻转 → 该散列变 → key 变，**不依赖任何人记得手动改版本号**。

【事实】`ParseDataDrivenShaderInfo` 强制 `ShaderFormat` 非空（`:195-197`）；`SetDefaultValues` 给保守默认（如 `MaxSamplers = 16`，`:188`）；新增字段必须同步 `ParseDataDrivenShaderInfo`，靠注释守住（`:137`）。

### 5.4 平台怎么到达编译 worker：随作业数据流过去，不是命令行开关

`FShaderCompilerInput`（`ShaderCompilerCore.h:188-238`）：

```cpp
FShaderTarget Target{ SF_NumFrequencies, SP_NumPlatforms };   // :190  频率 + 平台
FName ShaderFormat;                                           // :192
FName CompressionFormat;                                      // :193
FName ShaderPlatformName;                                     // :194
FString VirtualSourceFilePath, EntryPointName, ShaderName;
FShaderCompilerInputHash Hash;                                // :234
FShaderCompilerEnvironment Environment;                       // :237
TRefCountPtr<FSharedShaderCompilerEnvironment> SharedEnvironment;  // :238
```

手写序列化（`ShaderCore.cpp:4021-4062`，注释三次警告"改这里必须同时重编两端"）：

```cpp
Ar << Input.Target;                                                                    // :4024
{ FString ShaderFormatString(Input.ShaderFormat.ToString()); Ar << ShaderFormatString; ... }        // :4025-4029
{ ... CompressionFormat ... }                                                          // :4030-4034
{ FString ShaderPlatformNameString(Input.ShaderPlatformName.ToString()); Ar << ... }     // :4035-4039
Ar << Input.VirtualSourceFilePath << Input.EntryPointName << Input.ShaderName;          // :4041
Ar << Input.SupportedHardwareMask << Input.bCompilingForShaderPipeline << ...;          // :4043
Ar << Input.Hash;                                                                      // :4053
Input.Environment.SerializeCompilationDependencies(Ar);                                // :4054
// Note: skipping Input.SharedEnvironment, which is handled by ... to maintain sharing   // :4059
```

【事实】`FName` 一律降级成 `FString` 传输 —— **跨进程不能传 FName**（进程内 pool）。共享环境与参数结构只传索引（`ShaderCompilerCore.h:338-352`；任务文件 `ShaderCompilerUtil.cpp:276-297`，注释明说"these tend to be shared between jobs"）。

Worker 侧的选择（`ShaderCompileWorker.cpp:103-131`）：

```cpp
FModuleManager::Get().FindModules(SHADERFORMAT_MODULE_WILDCARD, Modules);              // :114
if (!Modules.Num()) ExitWithoutCrash(FSCWErrorCode::NoTargetShaderFormatsFound, TEXT("No target shader formats found!"));  // :116-119
IShaderFormat* Format = FModuleManager::LoadModuleChecked<IShaderFormatModule>(Modules[Index]).GetShaderFormat();          // :123
```
【事实】**worker 没有"平台"概念，只有"我能提供哪些 ShaderFormat"**；平台→格式的解析只在主进程完成。

分发（`ShaderCore.cpp:1893-1921`）：
```cpp
const IShaderFormat* Compiler = FindShaderFormat(Job.Input.ShaderFormat, ShaderFormats);   // :1897
if (!Compiler) UE_LOG(LogShaders, Fatal, TEXT("Can't compile shaders for format %s, couldn't load compiler dll"), ...);   // :1900
if (IsValidRef(Job.Input.SharedEnvironment)) Job.Input.Environment.Merge(*Job.Input.SharedEnvironment);                   // :1903-1906
FInternalShaderCompilerFunctions::CompileShaderInternal(Compiler, Job, WorkingDirectory, ...);                            // :1909
Job.bSucceeded = Job.Output.bSucceeded;                                                                                   // :1920
```
【事实】**找不到格式是 `Fatal`，不是跳过**（`:1900`）。这意味着"cook 目标平台没有对应的后端模块"是不可恢复的。

**三套版本号严格分离**（`ShaderCompilerCore.h:30-41`）：

```cpp
// this is for the protocol, not the data, bump if ... serialization ... changes.
inline const int32 ShaderCompileWorkerInputVersion  = 29;
inline const int32 ShaderCompileWorkerOutputVersion = 28;
inline const int32 ShaderCompileWorkerSingleJobHeader   = 'S';
inline const int32 ShaderCompileWorkerPipelineJobHeader = 'P';
// Modify this to invalidate _just_ the cache/DDC entries for individual shaders
inline static const FGuid UE_SHADER_CACHE_VERSION = FGuid("B04528D6-1A2C-44C8-A742-E7D497D3562C");
```
- 协议版本：进程间管道，两端不一致即 `ExitWithoutCrash(BadInputVersion, "… Did you forget to build ShaderCompilerWorker?")`（`ShaderCompileWorker.cpp:478-483`）。
- 缓存 GUID：只失效单 shader 的 DDC，**不导致 shader map 重建**（`ShaderCompilerCore.h:39-41` 注释明说）。
- 格式版本：各后端自报，`GetFormatVersionMap()`（`ShaderCompilerUtil.cpp:189-208`），并进 L1 key。

### 5.5 SPIR-V 的 target environment 由"格式 + 特性需求"推导，不由设备查询

`ETargetEnvironment` 只有四档（`ShaderConductorContext.h:104-111`）：`Vulkan_1_0 / 1_1 / 1_2 / 1_3`，默认 `Vulkan_1_1`；`FShaderConductorOptions::ShaderModel` 默认 `{6, 2}`（`:114`）。

Vulkan 后端的推导（`VulkanShaderCompiler.cpp:49-106`）：

```cpp
Version = FormatToVersion(Input.ShaderFormat);                                  // :85
if (Version == EVulkanShaderVersion::SM6) {
    MinimumTargetEnvironment = ETargetEnvironment::Vulkan_1_3;                  // :87-90
} else if (Input.IsRayTracingShader() || Input.Environment.CompilerFlags.Contains(CFLAG_InlineRayTracing)) {
    MinimumTargetEnvironment = ETargetEnvironment::Vulkan_1_2;                  // :91-94
} else {
    MinimumTargetEnvironment = ETargetEnvironment::Vulkan_1_1;                  // :95-98
}
bIsAndroid = IsAndroidShaderFormat(Input.ShaderFormat);                         // :100
bSupportsOfflineCompiler = Input.ShaderFormat == NAME_VULKAN_ES3_1_ANDROID
                         || Input.ShaderFormat == NAME_VULKAN_ES3_1
                         || Input.ShaderFormat == NAME_VULKAN_SM5_ANDROID;       // :102-105
```
未知格式 `checkf(0, "Invalid shader format passed to Vulkan shader compiler: %s")`（`:76`）。

落到 DXC 参数（`ShaderConductorContext.cpp:436-463`）：`Vulkan_1_0 → -fspv-target-env=vulkan1.0`、`1_1 → vulkan1.1`、`1_2 → vulkan1.2`、`1_3 → vulkan1.3`，`default: checkf(false, "Unexpected SPIR-V target environment: %d")`。

【事实】`bEnable16bitTypes` 时**强制** `-fspv-target-env=universal1.5` 并追加 `-enable-16bit-types`，绕开上游 ShaderConductor 未透传参数的缺陷（原注释："ShaderConductor.cpp forgot to pipedown enable16bitTypes, so work arround by adding the parameter manually in here."）—— `ShaderConductorContext.cpp:437-443`；`bEnable16bitTypes` 要求 SM6.2+（`:469-472` 的 `checkf`）。

【事实】`SM6` 不是"有没有编译器"的开关。它只影响：`EShaderPlatform` 取值（`RHIShaderPlatform.h:50-52`）、能力位 `bSupportsDxc`（`DataDrivenShaderPlatformInfo.h:89`）与 `EnablesHLSL2021ByDefault`（`:117`）、SPIR-V target env 档位（`VulkanShaderCompiler.cpp:87-90`）。

### 5.6 一个进程只服务一个运行时平台

【事实】`FShaderLibrariesCollection` 构造时绑定单个 `ShaderPlatform`，且 `InitForRuntime` 里 `check(GetRuntimeShaderPlatform() == ShaderPlatform)` —— `ShaderCodeLibrary.cpp:4290-4297`。
【事实】`GetFeatureLevelShaderPlatform` 只是查表：
```cpp
inline EShaderPlatform GetFeatureLevelShaderPlatform(const FStaticFeatureLevel InFeatureLevel) {
    return GRHIGlobals.ShaderPlatformForFeatureLevel[InFeatureLevel];
}
```
—— `RHIGlobals.h:965-969`；数组定义 `RHIGlobals.h:706`，宏 `GShaderPlatformForFeatureLevel` `:920`。

【事实】语义澄清：这**不是"从设备查平台"**，而是"当前进程在启动时把每个 feature level 绑定到哪个 shader platform"的查表。**cook 进程里这张表被填成目标平台；游戏进程里填成本机。同一个函数，两种世界** —— 这也是编辑器能对多个平台同时编译、而每个编译上下文只认一个 `EShaderPlatform` 的原因。

### 5.7 运行期设备"比 cook 目标更好"会怎样

这是本章唯一需要明确回答、且最容易踩坑的问题。可以从已读证据推出**确定的四条**：

1. **平台不会因为设备更好而被"升级"**：能力位来自磁盘 ini（`DataDrivenShaderPlatformInfo.cpp:379-421`），`SM6` 只是一个枚举值 + 能力位 + target env 档（§5.5）。运行期决定用哪个 `EShaderPlatform` 的是 `GRHIGlobals.ShaderPlatformForFeatureLevel` 这张启动期映射表（`RHIGlobals.h:706`、`:965-969`），不是设备查询。
2. **数据自己声明属于哪个平台**：库文件名里有 `Platform` 段（`ShaderCodeLibrary.cpp:375-378`），每张 shader map 里再内嵌一个 `FName ShaderPlatformName`（`ShaderMap.cpp:347-349`）；加载后回写 `ShaderPlatform`，**只有该值等于 `GMaxRHIShaderPlatform` 时才报缺资源**（`ShaderMap.cpp:387-407`）。所以"拿 SM5 的库给 SM6 设备用"在数据层面就无从发生 —— 名字与内嵌字段都对不上。
3. **该平台的库没被 cook 就是硬失败，不是降级**：`InitForRuntime` 里 "Global" 打开失败 → `Error` + MessageBox + `RequestExit`，无窗口平台直接 `Fatal`（`ShaderCodeLibrary.cpp:4330-4349`）；`OpenLibrary` 的回退链（单体 → pak chunk → loose 扫描，另加 `FShaderLibraryInstance` 的 native → IoStore → 单体）**全部在同一个平台名内找**（`ShaderCodeLibrary.cpp:3299-3450`、`:977-1047`），**没有任何一步去翻"更低平台"的库**。
4. **不存在"更高平台的库兜底更低设备"这条反向路径**：缺 `ShaderFormat` 编译后端是 `Fatal`（`ShaderCore.cpp:1900`）；cooked 运行期 `bAllowShaderCompiling = false`（`ShaderCompiler.cpp:5313-5317`），没有现编可退。

【建议】由此得到 Maho 的硬规则：**"设备更好"只能表现为"该设备能跑我们 cook 过的更高平台"**，因此 cook 必须把部署环境可能选中的**最高平台**包含在 `cook target` 列表里；运行期若设备映射到的平台没有对应库，只能 fatal（或明确地整平台回退到"另一个已 cook 的平台"——那属于**部署策略**，不是库格式能解决的事，且必须让启动器在打开库之前决定）。

【未验证】RHI 在启动时如何在多个候选平台之间挑选（例如 D3D12 在 SM5/SM6 之间的选择逻辑）三份侦察均未读到；本节只证明"库消费侧不猜测、不升级、不降级"。相关待补点见 §10。

### 5.8 cook 目标的多格式与"平台不是 1:1"

- 一个 `ITargetPlatform` 可产多个 `EShaderPlatform`（§5.2 的双层循环，`ShaderCompilerEditor.cpp:401-407`）。
- 同一引擎的"预览平台"走 `SP_CUSTOM_PLATFORM_FIRST … LAST`（`RHIShaderPlatform.h:55-56`），`IsCustomPlatform` 判定 `:92-95`。这是**唯一**被允许"在非目标平台上看另一个平台效果"的机制，且它同样依赖对应的 cooked 库。
- 平台扩展只能落在预留静态区（`DDPI_NUM_STATIC_SHADER_PLATFORMS = 16`）或 custom 段（`RHIShaderPlatform.h:34-36`、`:55-56`）。

---

## 6. 失败语义

### 6.1 总表：谁 fatal、谁 error、谁只是静默 miss

| # | 阶段 | 失败点 | 行为 | 级别 | 证据 |
|---|---|---|---|---|---|
| 1 | 运行期 | 库未打开 / 版本不符（"Global" 打不开） | `Error` + MessageBox + `RequestExit`；无窗口平台 `Fatal("part of the Global shader library is missing from %s")` | **致命（进程退出）** | `ShaderCodeLibrary.cpp:4330-4349` |
| 2 | 运行期 | 材质 map 的 `ResourceHash` 查不到 | `LoadResource` 返回空 → `Content`/`Resource` 二者缺一 → map 加载失败（返回 false，指针置空），并 `UE_LOG(LogShaders, Error, "Missing shader resource for hash '%s' for shader platform '%s' ... while serializing asset %s")`（`-nullrhi` 与非当前平台时抑制） | **Error + 降级** | `ShaderMap.cpp:392-448`（日志 `:401-407`） |
| 3 | 运行期 | 材质 shader map 缺失（cooked） | `LogMaterial` 打印 "Can't compile %s with cooked content, will use default material instead" → `SetGameThreadShaderMap(nullptr)` → 默认材质 | **Warning/Error + 降级** | `MaterialShared.cpp:3100-3129`（`:3124`） |
| 4 | 运行期 | **默认材质自身**缺失 | `UE_LOG(LogMaterial, Fatal, "Failed to find shader map for default material ... Please make sure cooking was successful")` | **Fatal** | `MaterialShared.cpp:3105-3121` |
| 5 | 运行期 | 全局 shader cache 文件缺失且无法编译 | 弹 "The global shader cache file '{0}' is missing … you did not cook content" → 窗口平台 Error+RequestExit，否则 `Fatal` | **致命** | `ShaderCompiler.cpp:5422-5441` |
| 6 | 运行期 | `GlobalShaderCache-*.bin` 某 section 反序列化失败 | `UE_LOG(LogShaders, Fatal, "Could not load section %d (of %d) of the global shadermap.")` | **Fatal** | `GlobalShader.cpp:795-812` |
| 7 | 运行期 | `RHICreate*Shader` 返回空且 `bRequired` | `UE_LOG(LogShaders, Fatal, "FShaderMapResource_SharedCode::InitRHI is unable to create a shader")` | **Fatal** | `ShaderCodeLibrary.cpp:1414-1432` |
| 8 | 运行期 | 访问 uncooked 的 shader map id | `UE_LOG(LogMaterial, Error, "Tried to access an uncooked shader map ID in a cooked application")` | **Error** | `MaterialShared.cpp:767-778` |
| 9 | 运行期 | 企图在 cooked 平台编译材质 | `Fatal("Trying to compile %s at run-time, which is not supported on consoles!")` | **Fatal** | `MaterialShader.cpp:2572-2576` |
| 10 | 运行期 | 企图 `SubmitJobs` | `check(!FPlatformProperties::RequiresCookedData())` | **断言** | `ShaderCompiler.cpp:1440` |
| 11 | cook | 单 shader 编译失败 | `Output.bSucceeded=false`（默认就是 false）+ `Errors[]` 非空，作业照常回填、计数照常递减 | **作业级失败** | `ShaderCompilerCore.h:493`、`:499-511`；`ShaderCompilerUtil.cpp:824-826` |
| 12 | cook | 全局 shader 缺 perm（`RequiresCookedData`） | `bErrorOnMissing = true` → `Fatal("Missing global shader %s's permutation %i, Please make sure cooking was successful.")`；Metal 额外弹框 | **Fatal** | `ShaderCompiler.cpp:4720-4724`、`:4751-4760` |
| 13 | cook | DefaultMaterial 编译失败 | `AreShaderErrorsFatal()` 为真 → `Fatal` | **Fatal** | `Material.cpp:2782-2828`（`:2809-2812`）；`ShaderCompiler.cpp:185-188` |
| 14 | cook | 普通材质编译失败 | 降级：默认材质顶上 + `Error`/`Warning`（受 `CVarMaterialLogErrorOnFailure` 与 `AreShaderErrorsFatal` 控制） | **Error/Warning + 降级** | `Material.cpp:2818-2821`、`:2786-2796` |
| 15 | cook | worker 崩溃 / 输出协议错乱 | `HandleWorkerCrash` 逐 job 落 `bSucceeded=false` + Error 项，读回 callstack/exception/hostname/OOM 统计；`LogQueuedCompileJobs` 逐 job 打印并**强制 `GLog->Flush()`**（"so we can track the crash before the cooker potentially crashes"） | **整批失败 + 日志** | `ShaderCompilerUtil.cpp:561-618`、`:526-557`（`:555-556`） |
| 16 | cook | 协议版本不符 | `ExitWithoutCrash(BadInputVersion, "… expecting input version %d, got %d … Did you forget to build ShaderCompilerWorker?")` | **worker 退出** | `ShaderCompileWorker.cpp:478-483` |
| 17 | cook | 找不到 ShaderFormat 后端 | `Fatal("Can't compile shaders for format %s, couldn't load compiler dll")` | **Fatal** | `ShaderCore.cpp:1893-1921`（`:1900`） |
| 18 | cook | 共享 shader library 保存失败 | `LogCookerMessage(ErrorString, Error)`，注释："This is fatal … but we don't want to assert and crash the editor" | **cook Error** | `CookOnTheFlyServer.cpp:9227-9232` |
| 19 | cook | PSO 缓存 commandlet 非 0 返回 | `LogCookerMessage("UShaderPipelineCacheToolsCommandlet failed %d", Error)` | **cook Error** | `CookOnTheFlyServer.cpp:9149-9154` |
| 20 | cook | `.spc` 无法加载 | `IgnoreObsoleteStableCacheFiles=0`（默认）时"building the cache (and usually the whole cook) will fail"；设 1 才降级 warning | **cook 失败 / 可降级** | `ShaderPipelineCacheToolsCommandlet.cpp:88-95` |
| 21 | cook | 稳定缓存文件读不出 / 保存为空 | `UE_LOG(..., Fatal, ...)`；`SaveBinaryPipelineCacheFile` 得 0 字节即 `Fatal` | **Fatal** | `ShaderPipelineCacheToolsCommandlet.cpp:2603`、`:2240`、`:2244-2251` |
| 22 | cook | 多进程 cook 的 shader library 消息损坏 | `Error "Shaders will be missing from the cook."` | **Error（不中止）** | `CookOnTheFlyServer.cpp:8866-8868` |
| 23 | cook | 收尾时存在任何 Error | `if (GWarn->GetNumErrors() != 0 \|\| ...ReadOnly) { 跳过 publish / zen 提交 }` | **阻断发布，不崩溃** | `CookOnTheFlyServer.cpp:9969`；`LogCook` 的 `FMessageLog` `:323-333` |
| 24 | cook（迭代） | 加载旧库时版本不符 | `Warning`（不致命），照常重新收集 | **Warning** | `ShaderCodeLibrary.cpp:2268-2272` |
| 25 | PSO 回放 | 代码库里没有该 shader | 跳过该条并统计 `MissingShaders`；条目**保留**在 `OrderedCompileTasks` 等代码库后续加载 | **Warning + 跳过** | `ShaderPipelineCache.cpp:2136-2155`、`:1457-1465`、`:1975-1997` |
| 26 | PSO 回放 | 回放产生的 PSO 编译失败 | 写回 `FPipelineCacheFlagInvalidPSO`（`EngineFlags bit0`），下次 `GetOrderedPSOHashes` 直接跳过 | **持久化拉黑** | `PipelineFileCache.cpp:3924-3965`、`:332`、`:3025-3028`、`:3065-3071` |
| 27 | PSO 回放 | 回放的 PSO 不在缓存里（`bFromPSOFileCache=true` 却查不到） | `Warning "PSO from the cache was not found in the cache!"` 并**强制不算新 PSO** | **Warning（一致性自检）** | `PipelineFileCache.cpp:3681-3686` |
| 28 | PSO 文件 | Magic/Version/GameVersion/Platform 任一不符、TOC/EOF 校验失败 | 整文件忽略，并打印具体哪一项不同；`SetError()` | **整文件跳过** | `PipelineFileCache.cpp:1959`、`:1985-1994`、`:1810-1831`、`:1974-1981` |
| 29 | PSO 写盘 | 写前 journal / 写后 rename | 先写 `.jnl` 头，成功才写正式文件，成功后删 journal；下次启动发现 `.jnl` 存在则删旧缓存重来 | **崩溃安全** | `PipelineFileCache.cpp:2444-2473`、`:2905-2908`、`:2332-2346`、`:2540-2546` |
| 30 | 打包 | `.assetinfo.json` 缺失 | IoStore 打包**直接失败返回** | **打包失败** | `IoStoreUtilities.cpp:2204-2210` |

### 6.2 四条不变量（比表更重要）

1. **"成功"必须显式置位**：`FShaderCompilerOutput::bSucceeded` 默认 `false`（`ShaderCompilerCore.h:493`），失败是默认态。
2. **"成功"与"可寻址"绑定**：
   ```cpp
   checkf(CurrentJob->Output.OutputHash != FSHAHash() || !CurrentJob->bSucceeded,
          TEXT("OutputHash for a successful job was not set in the shader compile worker!"));
   ```
   —— `ShaderCompilerUtil.cpp:513-514`。编出来但没 key 的东西**等于没编**，在读回时就炸。
3. **计数归零 = 完成，与成败解耦**：每个 job `PendingShaderMap->NumPendingJobs.Increment()`（`ShaderCompiler.cpp:1461-1468`），完成即递减（`ShaderCompilerThreadRunnable.cpp:477-482`）。否则一个失败作业会让流水线**永远等下去**。
4. **不可替代的资源硬失败，可替代的资源允许降级**：DefaultMaterial 与全局 shader → Fatal；普通材质 → 默认材质 + Error/Warning（§6.1 #12-#14）。

### 6.3 三条"陈旧"语义各不相同

| 类型 | 判定方式 | 后果 | 证据 |
|---|---|---|---|
| **格式版本陈旧** | 库版本整数 ≠ 常量 | 整库不打开 → 表现为全新 miss | `ShaderCodeLibrary.cpp:1010-1012`；`ShaderCodeArchive.cpp:1973-1975` |
| **内容陈旧** | 内容哈希变化 → 新 key 找不到 | 逐条 miss（不会"发现整个库过期"） | `ShaderMap.cpp:401-407` |
| **PSO 文件陈旧** | `GameVersion`（changelist 或 config 覆盖）≠ 当前 | 整文件忽略 + 明确日志 | `PipelineFileCache.cpp:1959`、`:1985-1994`；`ShaderPipelineCache.cpp:646-667` |

【事实】`GameVersion` 来源：编辑器中优先读 `FBuildVersion` 的 `CompatibleChangelist`（避免预编译二进制的 CL 与内容不同步），否则用 `FEngineVersion::Current().GetChangelist()`，最后可被 `[ShaderPipelineCache.CacheFile] GameVersion=` 覆盖（`ShaderPipelineCache.cpp:646-667`）；`Initialize` 里 `GameVersion==0` 时回落到 CL（`PipelineFileCache.cpp:3231-3242`）。

### 6.4 失败如何传导到"构建红"

【事实】UE 没有"任何 shader 编译失败即中止 cook"的开关。实际语义是**分级**：
- commandlet 退出码 / `FMessageLog("LogCook")` 的 Error 数驱动 `GetNumErrors()`，收尾时只阻断 publish（`CookOnTheFlyServer.cpp:9969`）；
- 真正 `check()` 崩溃的只有"无法读写缓存文件"这类不可恢复 I/O（`ShaderPipelineCacheToolsCommandlet.cpp:2240-2251`、`:2603`）与上表 #12/#13/#17。
- `-NoShaderCompile` / `-PrecompiledShadersOnly` 只是**禁止编译**（`ShaderCore.cpp:861-864`），语义不是"严格模式"。

【建议】Maho 若需要严格模式，必须自己在 cook 工具上层加策略（例如"任何 shader 编译失败 → 退出码 1"），UE 没有现成开关可抄。

---

## 7. 可复用清单（REUSE-01 … REUSE-36）

> 每条给三件事：**复用什么**（数据布局 / 算法 / 策略）、**UE 出处**、**Maho 适配**。
> Maho 前提（对齐 `docs/MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md`）：无 UObject、无 DDC 树、只有 Vulkan SPIR-V、`.mpak` + VFS、**单进程 cook 工具**；F7 产物是进 `.mpak` 的 `ShaderLibrary.bin`（`MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md:231`），`ProgramKey` 由 cook 与运行期共用（`:110-116`），ship 配置 miss = FATAL（`:287`）。

### 7.1 变体域与裁决（政策层，最该先抄）

| 编号 | 复用什么 | UE 出处 | Maho 适配 |
|---|---|---|---|
| **REUSE-01** | **混合进制标量坐标**：各维基数连乘，`id` 逐位 `%`/`/`，第一维最低位；空域 = 0 | `ShaderPermutation.h:379`、`:388-393`、`:432-435`、`:467` | 一个 `uint32 programVariantId` 即可进日志/序列化/缓存键。**代价必须写进设计文档：维度顺序一旦发布永不可变**；若必须改，同时 bump 缓存命名空间版本（对应 UE 的 `UE_SHADER_CACHE_VERSION`，`ShaderCompilerCore.h:39-41`） |
| **REUSE-02** | **轴即宏名单一真理源**：宏同时生成 `DefineName` 与 `ToDefineValue` | `ShaderPermutation.h:471-522`、`:474`、`:485` | Maho 的 GLSL 侧 `#define` 名与 C++ 侧常量由**同一个声明**生成（现有 `@MAHO_UBO_BLOCK@` 式代码生成器可承接），根除命名漂移 |
| **REUSE-03** | **合法集合缓存 + 集合哈希**：以 `(Platform, Flags, Params)` 缓存"该平台合法 `(Type,PermId,Pipeline,VF)` 集合"，并把**被接受项**滚动哈希成 `ShaderMapHash` | `MaterialShader.cpp:3000-3110`（`:3017-3021`）、`MaterialShaderMapLayout.h:42-47` | Maho 的 program manifest 直接存 `layoutHash`；运行期"该档位需要哪些 program"用**一次标量比较**判定完整性，替代 N 次 set 查找 |
| **REUSE-04** | **缓存键三元**：`(Platform, PermutationFlags, Params)`，Flags 正交于平台（编辑器态 / ODSC 态不塞进平台枚举） | `MaterialShader.cpp:3107-3110`；`ShaderPermutation.h:18-24`；`Shader.cpp:2881-2889` | Maho 至少保留一位"cook 模式"正交标志（如 `bDebugInfo`），但**诊断类参数不得进 key**（见 REUSE-12 的旁路） |
| **REUSE-05** | **两级裁决 + 枚举期即丢弃**：基类先按平台/频率短路，再调作者谓词；非法组合**不进作业队列、不报错** | `Shader.cpp:450-463`；`GlobalShader.cpp:404-416`；`ShaderCompiler.cpp:4745`；`MaterialShared.cpp:3970-3973` | Maho 的 `EnumerateVariants` 第一步就要产出"合法集合"，**没有合法性谓词的变体不许进 manifest**；否则 F7 会把非法组合编成 SPIR-V |
| **REUSE-06** | **置换爆炸的可观测守门线**：`ensure` + 可读上限（832 / 1304）+ 逐类型打印 `实际编译数 / 总声明数` | `ShaderCompiler.cpp:4782-4797` | Maho 无 `ensure`，改为**构建期硬上限**（超限即构建失败）+ 日志打印 `legal/total` 两个数；这是唯一能防止"变体悄悄翻倍"的机制 |

### 7.2 Key 派生（决定"两次 cook 是否一致"）

| 编号 | 复用什么 | UE 出处 | Maho 适配 |
|---|---|---|---|
| **REUSE-07** | **三层 key 职责分离**：L0 身份元组（`{TypeName, PermId, SourceHash(platform)}`）／L1 单 shader 编译输入哈希／L2 集合 key | `Shader.h:2114-2124`；`ShaderCore.cpp:4144-4199`；`ShaderCompilerEditor.cpp:177-210`；`MaterialShader.cpp:246-327` | Maho 的 `ProgramKey` 属 L1（内容定址），`layoutHash` 属 L2。**禁止把进程内指针哈希当持久键**（反例 `ShaderCompilerJobTypes.h:311`，它用 `GetTypeHash(指针)`，重启即全 miss） |
| **REUSE-08** | **L1 key 的字段清单**：`缓存版本 + ShaderFormatVersion + Target(Freq,Platform) + EntryPoint + bCompilingForShaderPipeline + 序列化 Environment + UESHADERMETADATA 指令 + 预处理后源码 + 参数结构 LayoutSignature` | `ShaderCore.cpp:4144-4199`（`:4153-4192`） | Maho 对应：`engineShaderAbiVersion + shadercVersion + stage + platformId + entryPoint + sortedDefines + 展开后的 GLSL 文本(或 parts 字节) + UBO layout hash`。**要点是哈希"真正喂给后端的文本"，不是声明**（`:4182`） |
| **REUSE-09** | **集合按内容签名排序再入 key**（不是按名字/字母序） | `ShaderCore.cpp:3628-3642`（注释 "for ddc keys we care about stability not alphabetical ordering by name"） | Maho 的 `sortedDefines` 必须**按名字排序**（define 名稳定），而引用资源列表**按 layout 签名排序**；两者不可混用同一套比较 |
| **REUSE-10** | **管线 key 用 256 位大整数加法合成各 stage 哈希**，使 stage 顺序不影响 key | `ShaderCore.cpp:4084-4106`、`:4091-4103` | Maho 若做 multi-stage program（如 VS+FS 合并 key），用 `uint64` 加法即可（stage 数 ≤ 5，无溢出风险），语义与 UE 一致 |
| **REUSE-11** | **"成功即可寻址"不变量**：`checkf(OutputHash != 0 \|\| !bSucceeded)`；同 `InputHash` 只允许一个 in-flight，其余进 wait list；提优先级不得改 hash | `ShaderCompilerUtil.cpp:513-514`；`ShaderCompilerJobCache.cpp:1404-1457`、`:1207` | Maho 单进程 cook 仍可能重复遇到同一 key（多个材质引用同一 program）：**必须做 in-flight 去重**，否则同一 program 会被 shaderc 编 N 次 |
| **REUSE-12** | **诊断参数不进 key，但提供强制旁路** | `ShaderCompiler.cpp:2542-2544`（`bBypassCache`） | Maho 的 `--dump-spirv` / `--emit-debug-info` 不得改变 `ProgramKey`；重编时必须显式旁路缓存，否则"开了诊断却全是 cache hit" |

### 7.3 库文件与索引（数据布局，F7 直接落地）

| 编号 | 复用什么 | UE 出处 | Maho 适配 |
|---|---|---|---|
| **REUSE-13** | **库文件 = 版本头 + N 张扁平表 + 一段连续 blob；`Offset` 相对 blob 区起点** | `ShaderCodeArchive.cpp:1162-1179`；`ShaderCodeLibrary.cpp:2570-2580`；`ShaderCodeArchive.cpp:1278` | Maho 的 `ShaderLibrary.bin`：`[magic/version/platformId][tables][spirv blobs...]`，一次 `ReadFile`/一次 mmap 即用，无指针无重定位。**字段一律显式定长**（UE 的 `FShaderCodeEntry` 因未 pack 存在填充差异，`ShaderCodeArchive.h:66-85`） |
| **REUSE-14** | **CSR 布局**：`ShaderIndices[]`（flat）+ `{offset,count}` 区间表，替代 per-map 动态数组 | `ShaderCodeArchive.h:44-55`、`:114-117` | 一张 program map = 一组 `VkShaderModule` + stage 列表；CSR 天然 cache 友好、可 mmap |
| **REUSE-15** | **哈希表是派生数据，不入盘**；文件只存 hash 数组，加载期重建；若数组按 hash 有序则**直接二分，连表都不要** | `ShaderCodeArchive.cpp:631-651`；`Containers/HashTable.h:395-424`；`ShaderResource.cpp:256-259` | **Maho 选后者**：hash 数组按升序写入 + `std::lower_bound`。这是"最省事且最适合瘦引擎"的组合（UE 自己在内存态就是这么做的） |
| **REUSE-16** | **预读区间合并**：每张 map 的 `[offset,size)` 排序后合并间隙 ≤ 1024 B 的区间 | `ShaderCodeArchive.cpp:547-584` | 可选。Maho 若按 program 一次性读整段 blob 则不需要；若逐 module 读，把"IO 完成"挂到 pack 加载依赖上（`AsyncLoading2.cpp:6830-6853` 的模式） |
| **REUSE-17** | **组压缩**：按"被同一组 map 引用"聚簇 → 整组压/解；组 id = 组内 hash ‖ 各自 uncompressed size ‖ 格式名；压缩不划算就存原样 | `ShaderCodeArchive.cpp:1538-1620`、`:1669-1692`、`:1636-1656`；`ShaderCodeArchive.h:566-570` | Maho 的 SPIR-V 通常已相当紧凑，组压缩前必须先测"压缩收益 > 0"；组 id **必须混入 `platformId` 与 `spirvVersion`**（对应 UE 混入 FormatName 的理由：`ShaderCodeArchive.cpp:1678-1692`） |
| **REUSE-18** | **逻辑库 + 多物理 component 分离**；查找按**打开顺序**线性扫 | `ShaderCodeLibrary.cpp:238-295`、`:3608-3621`、`:5001-5033` | Maho 的"主库 + 若干 DLC/chunk 库"用同一模型；库数量是个位数，**线性扫完全够，不要 hash 索引** |
| **REUSE-19** | **版本/平台严格相等 → 当作该库不存在；不引入 build-id** | `ShaderCodeLibrary.cpp:1010-1035`；`ShaderCodeArchive.cpp:1973-1975` | Maho 库头放 `formatVersion(u32) + platformId(u16) + spirvVersion(u16) + engineShaderAbi(u32)`；任一不等 → 不加载 + 报明确字段。**内容哈希本身就是版本号**，不要另做一个"过期检测" |

### 7.4 清单 / chunk / 确定性

| 编号 | 复用什么 | UE 出处 | Maho 适配 |
|---|---|---|---|
| **REUSE-20** | **两级资产清单**：包内只放 `map key` + 平台名 + `bShared` 位（**绝不把字节码塞进资产**）；包外放 `mapKey → [assetName]` 的版本化 JSON | `ShaderMap.cpp:338-408`；`ShaderCodeArchive.cpp:655-708`、`:743-749` | Maho：`.mmat`/场景包内只放 `ProgramKey` 列表；包外 manifest（带 `AssetInfoVersion`）是 F7 cook 与运行期对账的唯一依据。**写入前排序**（UE 本树补丁 `:672-695` 的理由就是确定性） |
| **REUSE-21** | **chunk 划分放在 cook 后处理**，按"资产 → map"映射切；**无关联资产的 map 进每个 chunk 兜底**；chunk 内 index 重映射回全库 | `ShaderCodeArchive.cpp:811-880`（兜底 `:823-827`，重映射 `:862-876`）；`ShaderLibraryChunkDataGenerator.cpp:16-67` | Maho 对应"关卡/场景组 → 资产 id 列表 → program 集合"。若不做 chunk，则**必须**有一份"全量库"，否则漏 shader 时只能靠运行期 FATAL 发现 |
| **REUSE-22** | **确定性输出**：保存前按 hash 排序 module 与 map、段内排序 index，所有排序的 tie-break 显式化 | `ShaderCodeLibrary.cpp:2391-2521`；`ShaderCodeArchive.cpp:1598-1620`、`:1636-1656` | Maho 的验收就是"两次 cook 字节一致"。**排序键不许含指针、时间、路径**；tie-break 必须是 `(hash, index)` 这类全序 |
| **REUSE-23** | **每包预读清单**：包级存它需要的 map key 列表，加载前发起 IO 并把完成事件挂加载依赖 | `PackageStore.h:37-43`；`AsyncLoading2.cpp:6830-6853`；`ShaderCodeLibrary.cpp:4164-4176` | Maho 的 `.mpak` 索引已经能给出"这个 pack 需要哪些 program"；把它写进 pack header，运行期就能在解包阶段并行预热 |
| **REUSE-24** | **包级 miss 分级**：必须加载的（内置/全局/默认材质）启动期一次校验 + fatal；可选的（材质）日志 + fallback | `ShaderCodeLibrary.cpp:4330-4349`；`MaterialShared.cpp:3100-3129`；`ShaderCompiler.cpp:5422-5441` | Maho F7 已定"ship miss = FATAL"（`MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md:287`）——**必须同时区分"内置 program"与"内容 program"**，否则一张坏材质会让整局起不来 |

### 7.5 PSO 缓存（F5 直接落地）

| 编号 | 复用什么 | UE 出处 | Maho 适配 |
|---|---|---|---|
| **REUSE-25** | **容器格式**：`[Header(Magic,Version,GameVersion,Platform,Guid,TOC offset,LastGC)] [blob...] [TOC] [EOF magic]`；TOC 在尾部以支持追加式增量保存；EOF magic 检测截断；每字段按版本条件读取 | `PipelineFileCache.cpp:290-316`、`:1782-1899`、`:1820-1831`、`:402-447` | Maho 的 PSO 记录文件直接照这个形状；`Platform` 槽换成 `(vulkanApiVersion, deviceClass)`；`EOF magic` 必须有（`.mpak` 截断是现实故障） |
| **REUSE-26** | **键 = 32 位内容哈希分桶 + 全量 `operator==`**；新增字段必须同时进 hash / equal / 序列化 / 字符串化**四处** | `PipelineFileCache.cpp:1181-1279`、`:1639-1708`；`:1244-1248` 与 `:1688` 的对照 | Maho 的 PSO key 必须存**全量状态**（shader 组合 + 顶点布局 + 混合/深度/光栅 + RT 格式 + VRS…），不能只存 hash。**"字段漏进 hash"只是碰撞，"字段没序列化"是无法回放** |
| **REUSE-27** | **跨构建稳定化**：录制存真实 hash → 打包期用 build-agnostic 稳定键重解析成当前构建的 hash | `ShaderPipelineCacheToolsCommandlet.cpp:3030-3035`、`:2489-2856`；`PipelineCacheUtilities.cpp:58-111` | Maho 的 `ProgramKey` 已含内容哈希，若 program 会随构建变化，**必须有这一层**；否则每次改 shader 都要重录 PSO。稳定键 = `(program 逻辑名, stage, defines)` |
| **REUSE-28** | **两种保存模式 + journal 崩溃安全 + 空结果不落盘**：`Incremental`（追加 + 重写 TOC）/ `BoundPSOsOnly`（合并、剔除未 bind、重排、写独立文件）；先写 `.jnl`，成功才写正式文件；0 条不产生文件 | `PipelineFileCache.h:320-324`；`PipelineFileCache.cpp:2420-2935`、`:2444-2473`、`:2905-2908`、`:2332-2346`、`:2869-2879` | Maho F5 至少要有 `BoundPSOsOnly`（录制跑不全是常态）；journal 是廉价的健壮性，**建议直接抄** |
| **REUSE-29** | **拒绝规则集中在一处 + 逐项打印差异**：`Magic + Version + GameVersion + Platform` 四元组 | `PipelineFileCache.cpp:1959`、`:1985-1994` | Maho 改为 `Magic + formatVersion + engineBuildId + vulkanApiVersion + deviceClass`，失败时打印**哪一项**不同（这是 TA 能自查的关键） |
| **REUSE-30** | **批处理三档预算 + 时间闭环 + inflight 门控 + 可暂停**：Background 1/帧、Fast 50/帧 + 16 ms、Precompile 50/帧；每批测耗时后 `BatchSize±1`（下限 1）；`MinPrecompileTasksInFlight=10`；`PauseBatching/ResumeBatching` 引用计数 | `ShaderPipelineCache.cpp:60-95`、`:787-818`、`:1497-1531`、`:1940-1958`、`:765-833` | Maho 的"每帧最多 N 个 + 最多 M ms，取先到者"；加载屏期间的暂停必须能包住"引擎初始化完成"广播（`LaunchEngineLoop.cpp:4723-4735`） |
| **REUSE-31** | **单一把"剩余数量"做进度**：汇总文件缓存任务 + 异步 PSO 预缓存请求；`IsPrecompiling()` 时**至少返回 1** 防"假零完成" | `ShaderPipelineCache.cpp:835-861`、`:1839-1846`；`PipelineStateCache.h:202`；`KismetRenderingLibrary.cpp:976-979` | Maho 的加载屏 `while(remaining>0) tick;`；remaining 必须包含 VFS 异步读的未完成数，否则最后一帧会突然卡一下 |

### 7.6 失败语义与可观测性

| 编号 | 复用什么 | UE 出处 | Maho 适配 |
|---|---|---|---|
| **REUSE-32** | **失败四级分层**：条目级（缺 shader 跳过并保留重试 / 坏条目持久拉黑）→ 文件级（版本不符整文件忽略）→ cook 级（构建 Error，阻断发布）→ 进程级 Fatal（仅不可恢复 I/O） | `ShaderPipelineCache.cpp:2136-2155`、`:1457-1465`；`PipelineFileCache.cpp:3924-3965`；`CookOnTheFlyServer.cpp:9227-9232`、`:9969`；`ShaderPipelineCacheToolsCommandlet.cpp:2240-2251` | Maho 应显式写清"哪一级会让构建红"：**录制/回放不完整 = warning；缓存构建失败 = 构建 error；I/O 失败 = 立即失败** |
| **REUSE-33** | **录制可观测性内建**：逐条打印 `WRITE(hash/type/bind/create/first/last/mask/shaders/state)` 与 `DROP reason=notbound\|noreader` | `PipelineFileCache.cpp:145-172`、`:2808-2838`、`:2751-2778` | "为什么这条没进录制"必须可回答；Maho 的两个原因同样成立：没被真正绑定 / 引用了已不存在的库 |
| **REUSE-34** | **跨进程禁令**：池化标识一律降级成字符串传输；共享对象只传索引；协议版本 / 数据版本 / 仅失效缓存的版本三套分离 | `ShaderCore.cpp:4025-4039`、`:4059`；`ShaderCompilerCore.h:338-352`、`:30-41` | Maho 是单进程，**不需要** 29/28 协议，但**仍需要三套版本**：(a) 库格式版本，(b) shader ABI 版本（进 key），(c) 仅失效程序缓存的 GUID |
| **REUSE-35** | **惰性注册 + 统一 CommitAll**：静态初始化只登记 accessor，启动中段统一构造 | `Shader.h:1615-1638` | Maho 的 program 注册表（若有）照此避开静态初始化顺序问题 |
| **REUSE-36** | **库名/文件名编码完整身份**：`<Library>-<ShaderFormat>-<Platform>`，format 段允许 `-` | `ShaderCodeLibrary.cpp:375-378`、`:89`、`:1002-1006` | Maho：`<lib>.<platformId>.<spirvMajorMinor>.bin`；**文件名即索引的一部分**，debug 时一眼看出拿错的是哪个平台 |

---

## 8. 明确不可照搬

| # | UE 机制 | 为什么不能进 Maho | 出处 |
|---|---|---|---|
| 1 | `FMemoryImage` / `FShaderMapContent` 冻结内存镜像 | 依赖 UObject 类型布局系统 + `FPlatformTypeLayoutParameters`，是"把 C++ 对象图按平台 ABI 冻成字节"的方案；Maho 没有 UObject，也不该有 | `ShaderMap.cpp:311-336`、`:380-425` |
| 2 | `FShaderMapPointerTable` | 把 `FShaderType`/`FVertexFactoryType` 名字表打进流，为运行期反射服务；Maho 的 program 身份是编译期常量/字符串 id | `ShaderMap.cpp:633-706` |
| 3 | DDC 树 / 分层 bucket / `FShaderJobCache` 的 DDC 后端 | 需要一整棵派生数据目录 + 命名空间 + 失效链。Maho 只有"库文件 + 可选 per-chunk 文件"，**一层就够** | `ShaderCompilerJobCache.cpp:136`、`:1777-1868`、`:2314-2330` |
| 4 | `GlobalShaderCache-*.bin` 的"按源文件名分 section" | 那是"编译按文件组织"的副产品；Maho 直接"一张全局 map + 一张全局 module 表" | `GlobalShader.h:122-138`；`GlobalShader.cpp:601-611`、`:779-812` |
| 5 | `.shk` 稳定键全套 + `EMergeRule::OverwriteUnmodifiedWarnModified` | 为 PSO cache 与编辑器服务；Maho 只需"稳定键 CSV 供 PSO 预热"这一半，**可选** | `ShaderCodeLibrary.cpp:2888-3068`、`:2911-2937`；`PipelineCacheUtilities.cpp:27-53` |
| 6 | 多 CookWorker 的 compact-binary 传输 / `FShaderLibraryCollector` | 分布式 cook 专用。Maho 是单进程 cook 工具；若将来并行，用"每 worker 输出独立库 + 最后合并"更简单 | `ShaderCodeLibrary.cpp:3798-3922`；`CookOnTheFlyServer.cpp:8814-8869` |
| 7 | `IFileCacheHandle` / pak 抽象 + native shader library 三级回退（`.metallib`） | Maho 只有 VFS 一层，"native library"这条路不存在；三级回退退化为"库文件 → 报错" | `ShaderCodeArchive.cpp:1170`、`:1278`；`ShaderCodeLibrary.cpp:985-1047` |
| 8 | `ShaderCompileWorker` 子进程 + 任务文件协议（InputVersion 29 / OutputVersion 28） | Maho 单进程 cook，直接调 shaderc；引一套 IPC 协议只会增加"两端版本不一致"这一整类故障 | `ShaderCompiler.cpp:1569-1628`；`ShaderCompilerUtil.cpp:245-440`；`ShaderCompilerCore.h:30-41` |
| 9 | 用 `#if WITH_EDITOR` 在同一个类布局上"挖掉"编译能力 | 那是 UE 为了**一个二进制同时当编辑器和游戏**付出的代价（函数指针 vtable 条件编译）。Maho 用**模块边界 + `MAHO_SHIP_SPIRV_ONLY` 编译期门控**更干净（现有方案 `MAHO_RENDERING_FOUNDATION_FINAL_FORM_PLAN.md:220-227`） | `Shader.h:1287-1292`、`:1327-1331`、`:1350-1370`、`:1576-1581`；`Shader.cpp:476-573` |
| 10 | ODSC（运行期按需编译） | 与"ship 只含 SPIR-V + 无编译器"直接冲突；它是 UE 为超大项目做的折中，Maho 若需要，代价是重新引入 shaderc | `ShaderCompiler.cpp:4486-4496`、`:5282-5290`；`ShaderPermutation.h:22`；`MaterialShader.cpp:3122-3123` |
| 11 | PSO 的 `UsageMask` 五段比较函数（`7<<(6*3+3)` / `7<<(6*3)` / `63<<12` / `63<<6` / `63`） | 那是 UE 特定画质/播放列表维度的编码；Maho 若档位维度不同，照抄位布局只会得到"永远不相交"。**抄思想（一条记录覆盖多档），不要抄位布局** | `ShaderPipelineCache.cpp:2073-2080`；`PipelineFileCache.cpp:239-243` |
| 12 | 编辑器交互式重试（`MessageBoxExt("…Retry compilation?")` / `UE_DEBUG_BREAK`） | 单进程 cook 工具里没有"人坐在前面点 Yes"的场景；对应物是"退出码 + 错误日志" | `ShaderCompiler.cpp:2440-2478` |
| 13 | 三个互相独立的"不编译"开关（`bNoShaderCompilation` / `bAllowForIncompleteShaderMaps` / `SkipShaderCompilation(true)`） | 语义重叠且各不相同，混用会造成"以为关了其实没关"。Maho 只需**一个** `MAHO_SHIP_SPIRV_ONLY` | `ShaderCompiler.h:989`、`:992`；`CookOnTheFlyServer.cpp:11657-11661` |
| 14 | 每张 shader map 内嵌 `FName ShaderPlatformName` | 库文件本身已按平台分文件（`ShaderCodeLibrary.cpp:375-378`），逐 map 重复存一个平台名是 UE 为"单库可混放"留的余量；Maho 在**库头存一个 `platformId`** 即可，逐条目再存只增加不一致风险 | `ShaderMap.cpp:347-349`、`:387-407` |
| 15 | 把 `ShaderFormatVersion` 从全局 `GetTargetPlatformManagerRef()` 里取 | 隐式全局依赖，单测里无法构造"两个后端版本"。Maho 应把 `shadercVersion` 作为**显式入参**传进 key 函数 | `ShaderCore.cpp:4156-4157` |
| 16 | `PreloadEntries` 的独立表 | UE 自己都没在通用路径消费它（§0.1 #6）。Maho 若要预读，直接把"每张 map 的连续区间"算出来即可，不必多一张盘上表 | `ShaderCodeArchive.h:121`；`ShaderCodeArchive.cpp:1310-1345` |

---

## 9. 对 Maho F7 的直接结论

> 12 条，每条都是**可写进需求单的祈使句**，后面括号里是它对得上的 UE 机制与验收方式。

1. **运行期的库键必须"无源可算"。** 给定 `(program 逻辑名, stage, 有序 defines, platformId)` 就能算出 `ProgramKey` 并查到 SPIR-V；运行期**不许读 GLSL 文本、不许重新预处理、不许重算内容哈希**。cook 与运行期必须调用**同一个** key 函数（UE 的对应物是 `ShaderMap.cpp:351-368` 只往包里写 20 字节 `ResourceHash`，而这个键由 `ShaderResource.cpp:232-243` 在 cook 侧对有序 shader 哈希数组一次算定）。验收：ship 产物里 grep 不到任何 `.glsl` 文本仍能命中全部 program。

2. **cook 目标平台必须是输入，永远不能由设备推导。** 平台标识（`platformId` + `spirvVersion` + `shadercVersion`）只能来自 cook 命令行/manifest，不能来自 `vkGetPhysicalDeviceProperties`、不能来自"本机装了什么驱动"（UE：能力位来自磁盘 ini `DataDrivenShaderPlatformInfo.cpp:379-421`，平台枚举编译期封闭 `RHIShaderPlatform.h:10-61`）。验收：同一份内容在两台不同 GPU 的机器上 cook，`ShaderLibrary.bin` 字节一致。

3. **变体合法性裁决只在 cook 侧发生并冻结。** 运行期不重复枚举、不重复裁决，只拿 `layoutHash` 做**一次标量比较**判断"这一档需要的东西齐不齐"（UE：`MaterialShader.cpp:3096-3097` + `:3122-3128`）。验收：删掉 manifest 里一条合法变体 → 启动即失败，而不是某帧画面变黑。

4. **非法组合必须"不编译"，且这个数字必须可见。** cook 日志必须打印每个 program 的 `legal/total`，总数超硬上限即**构建失败**（UE 用 `ensure` + 832/1304 的上限，`ShaderCompiler.cpp:4782-4797`；Maho 无 `ensure`，所以必须是硬失败）。验收：故意加一个恒假轴 → 日志显示 `legal` 少一档，SPIR-V 数量不变。

5. **模块键必须排除 debug/可选数据；map 键必须是有序模块键数组的哈希。** Maho 用 `SHA-256(SPIR-V words)`（**不含** debug info / 源码行号 / 任意可选附件），map 键 = `SHA-256(sorted module keys)`。这是"去重免费"和"与插入顺序无关"的唯一来源（UE：`ShaderCore.cpp:1396-1412` 的注释 + `ShaderResource.cpp:232-243` 的 `LowerBound` 有序插入）。验收：同一 SPIR-V 被两个 program 引用时，库里只出现一份；打乱 cook 顺序后字节不变。

6. **库文件必须是显式定宽的扁平结构，禁止 `struct` 直写。** `[magic/formatVersion/platformId/spirvVersion][map 表][module 表][index 表][key 数组][blob]`，`offset` 相对 blob 区起点（UE：`ShaderCodeArchive.cpp:1162-1179`、`:1278`；反例：UE 自己的 `FShaderCodeEntry` 因未 pack 而存在填充差异，`ShaderCodeArchive.h:66-85`）。验收：用 Python 单独解析该文件能列出全部 program（不依赖 C++ ABI）。

7. **版本/平台不匹配 = 整库拒绝，绝不做兼容；拒绝原因必须逐字段打印。** 不要发明 build-id 做"过期检测"——内容哈希本身就是版本号（UE：`ShaderCodeLibrary.cpp:1010-1035`、`ShaderCodeArchive.cpp:1973-1975`、`PipelineFileCache.cpp:1985-1994` 的"逐项打印哪一项不同"）。验收：改一个字节的 `platformId` → 报出"platformId 不匹配（期望 X，实际 Y）"，而不是"加载失败"。

8. **miss 语义必须先分级再实现，且日志必须带三元组 `(ProgramKey, platformId, 请求它的资产)`。** 内置/全局 program 缺失 → 无条件 FATAL；内容 program 缺失 → ship FATAL、dev 降级到 pink/fallback（UE：`ShaderCodeLibrary.cpp:4330-4349` 的全局 fatal vs `MaterialShared.cpp:3100-3129` 的材质降级；日志三元组见 `ShaderMap.cpp:401-407`）。这一条直接决定 F7b 的验收能不能写清楚。

9. **确定性是验收项，不是"尽量"。** 两次 cook 的 `ShaderLibrary.bin` 必须字节一致；所有排序（module、map、index、manifest 条目）的 tie-break 必须显式且只依赖内容（UE：`ShaderCodeLibrary.cpp:2391-2521`、`ShaderCodeArchive.cpp:1598-1620`、`:1636-1656`）。验收：`certutil -hashfile` 两次一致；故意打乱输入顺序仍一致。

10. **单进程 cook 不需要 IPC 与 DDC，但仍需要三套版本号。** (a) 库格式版本（拒绝旧库）；(b) shader ABI 版本 = `shadercVersion + platformId + spirvVersion`（进 `ProgramKey`，升级即全量失效）；(c) 仅失效程序缓存的 GUID（对应 `UE_SHADER_CACHE_VERSION`，`ShaderCompilerCore.h:39-41`）。**不要**引入 UE 的 29/28 协议版本（`ShaderCompiler.cpp:1569-1628` 的子进程模型不适用，见 §8 #8）。

11. **PSO 记录必须存全量状态、必须能跨构建、必须条目级容错。** 记录文件用 `[Header][blob][TOC][EOF]`（`PipelineFileCache.cpp:290-316`）；key = 32 位 hash 分桶 + 全量相等（`:1181-1279`、`:1639-1708`）；跨构建靠稳定键重解析（`ShaderPipelineCacheToolsCommandlet.cpp:3030-3035`）；缺 shader 的条目**跳过不 fatal**，坏条目写 `InvalidPSO` 持久拉黑（`ShaderPipelineCache.cpp:2136-2155`；`PipelineFileCache.cpp:3924-3965`）。验收：删一个 program → PSO 回放少一条并记 warning，游戏仍起。

12. **加载期必须能回答"还剩多少"，且诊断参数不得污染 key。** 单一 `remaining` = 文件缓存任务 + VFS 异步读未完成数，`isPrecompiling` 时至少返回 1 防"假零完成"（`ShaderPipelineCache.cpp:835-861`、`:1839-1846`）；`--dump-spirv` / `--emit-debug-info` 不进 `ProgramKey`，但必须能强制旁路缓存（`ShaderCompiler.cpp:2542-2544`）。验收：加载屏结束时 `remaining == 0`，且第一帧 `vkCreateGraphicsPipelines` 调用次数为 0（或等于预期残余数）。

---

## 10. 边界、未验证与不覆盖

### 10.1 三份侦察共同确认的"没有这回事"

- **没有 `PLATFORM_USES_SHADERCOMPILER`**：全 `Engine/Source` grep 0 命中；真实的开关组见 §0.1 #7 与 `ShaderCore.cpp:840-865`。
- **没有"编译失败即中止 cook"的开关**：UE 是分级失败（§6.4），`-NoShaderCompile` / `-PrecompiledShadersOnly` 只是禁止编译（`ShaderCore.cpp:861-864`）。
- **没有离线枚举 PSO 的手段**：`ShaderPipelineCache.h:55-60` 明说只能收集真正被用到的 PSO，离线只做合并/展开。
- **没有 `ShaderCodeLibrary.manifest`**、**没有 `-sharecode`**、**没有 `FShaderMapHash`**、**没有 `FShaderResourceCodeEntry`**（§0.1 #1-#4）。

### 10.2 未读、未验证（不影响本文结论，但影响"照着改"）

| # | 未验证项 | 影响 | 出处 |
|---|---|---|---|
| 1 | `FIoStoreShaderCodeArchive::CreateShader` 内部逐行 | 只影响 IoStore 路径的微优化；与 Maho 无关 | `ShaderCodeArchive.cpp:2381+` |
| 2 | `FShaderCodeArchive::WaitForPreload` 内部 | 只影响预读等待语义 | `ShaderCodeArchive.cpp:1356-1378` |
| 3 | `PackageStore` 里 `ShaderMapHashes` 由哪段 cook 代码填充 | 只验证了消费端，未验证生产端 | `AsyncLoading2.cpp:6830-6853` |
| 4 | native library（Metal `.metallib`）对 `PreloadEntries` 的实际使用 | 仅从"`FSerializedShaderArchive` 被整体传入 `IShaderFormat::CreateShaderArchive`"推断 | `ShaderCodeLibrary.cpp:2649-2665` |
| 5 | **RHI 启动时如何在多个候选 `EShaderPlatform` 之间挑选**（如 D3D12 的 SM5/SM6 选择） | §5.7 只证明了"库消费侧不猜测、不升级、不降级" | 三份侦察均未读到 |
| 6 | 分布式 cook（XGE / CookDirector）的任务切分 | 与 Maho 单进程无关 | `ShaderCodeLibrary.cpp:3798-3922` |
| 7 | `ShaderPreprocessor` 独立预处理阶段与 preprocess-only 缓存路径 | 会影响"预处理后源码进 key"的落地细节 | 未勘察 |
| 8 | ODSC 全套（`OnDemandShaderCompilation.cpp`） | Maho 明确不做（§8 #10） | `OnDemandShaderCompilation.cpp:17-36` |

行号基准：本报告全部行号基于本机工作副本（`ShaderCodeLibrary.cpp` 5105 行、`ShaderCodeArchive.cpp` 2516 行、`ShaderMap.cpp` 1112 行、`PipelineFileCache.cpp` 4625 行、`ShaderPipelineCache.cpp` 2276 行、`CookOnTheFlyServer.cpp` 13535 行、`ShaderPipelineCacheToolsCommandlet.cpp` 3042 行、`PipelineCacheUtilities.cpp` 1064 行）。换版本必然漂移。

### 10.3 三份侦察之间的差异与处理

| # | A 的说法 | B / C 的说法 | 处理 |
|---|---|---|---|
| 1 | `IsUsingShaderCodeLibrary()` 在 `CookOnTheFlyServer.cpp:1232-1235` | C 记作 `:1232-1236` | 取并集 `:1232-1236` |
| 2 | `FShaderLibraryCooker::AddShaderCode` 转调点在 `ShaderCodeLibrary.cpp:3783-3795` | C 记 `:4629-4637`；A 另记 `FEditorShaderCodeArchive::AddShaderCode` 在 `:1636-1694` | 三层并存，不矛盾：cooker 静态入口（`:4629-4637`）→ 转调（`:3783-3795`）→ 实现（`:1636-1694`）。本报告按层次分别引用 |
| 3 | `.shk` 命名 `ShaderStableInfo-<Lib>-<F>-<P>.shk`（中间目录）`ShaderCodeLibrary.cpp:380-383` | C 记最终路径 `Metadata/PipelineCaches/ShaderStableInfo-<Library>-<Platform>.shk`（`:4750-4845`） | 同一文件的两个阶段路径，两个引用都保留 |
| 4 | "`.shk` 运行期不需要"（`:380-383` 注释） | C："`.shk` 运行时也可加载"（`PipelineCacheUtilities.h:7-8`） | 不矛盾：代码编进运行时（`WITH_EDITOR \|\| !SHIPPING`），但默认路径不消费 |
| 5 | 单体库版本 `GShaderCodeArchiveVersion = 2` | IoStore 头 `CurrentVersion = 1` | 两套独立格式，各自常量，不要混用 |
| 6 | A 提到 `PreloadEntries` 由 `Finalize` 生成 | C 未提及 | 保留 A 的"生成了但通用路径不消费"这一校正（§3.4） |
| 7 | C 的 PSO 版本 `VariableRateShading = 30` | Epic 原版到 29 | 标【本树补丁】，不把它当 5.6 基线 |

---

## 附录 A：符号速查（UE → 职责 → 出处）

| 符号 | 职责 | 出处 |
|---|---|---|
| `FShaderType` | 类型注册 + 函数指针 vtable + `TotalPermutationCount` | `Shader.h:1557-1582`、`:1523-1526` |
| `FShaderTypeRegistration` / `CommitAll` | 惰性注册 + 统一构造 | `Shader.h:1615-1638` |
| `FShaderPermutationParameters` | 裁决输入（Platform / PermutationId / Flags） | `ShaderPermutation.h:26-44` |
| `EShaderPermutationFlags` | 正交于平台的产物类别 | `ShaderPermutation.h:18-24` |
| `TShaderPermutationDomain` | 轴容器 + 混合进制编解码 + define 注入 | `ShaderPermutation.h:364-463` |
| `FShaderPermutationBool` / `TShaderPermutationInt` / `TShaderPermutationSparseInt` | 三种非多维原语 | `ShaderPermutation.h:46-196` |
| `SHADER_PERMUTATION_*`（5 个宏） | 作者声明入口；生成 `DefineName` | `ShaderPermutation.h:471-522` |
| `ShouldCompilePermutation` | **唯一存在性裁决** | `Shader.cpp:450-463` |
| `ModifyCompilationEnvironment` | 生成 defines（editor-only 实现） | `Shader.cpp:476-573` |
| `FShaderTypeDependency` | 可序列化身份三元组 `{TypeName, PermId, SourceHash}` | `Shader.h:2114-2124` |
| `FShaderKey` / `FShaderId` | 内存去重键 / 跨会话稳定 id（Platform 压 16 bit） | `Shader.h:671-706`、`:712-756` |
| `FShaderCompilerInput` / `Output` | 跨进程数据契约（Input 29 / Output 28） | `ShaderCompilerCore.h:188-238`、`:486-517`、`:30-41` |
| `FShaderCompileJob::GetInputHash` | **单 shader 持久 key**（Blake3） | `ShaderCore.cpp:4144-4199` |
| `FShaderCompileJobKey::MakeHash` | **进程内**去重哈希（指针），不可持久化 | `ShaderCompilerJobTypes.h:311` |
| `AppendShaderDependencies` | map key 的依赖展开 + 集合按 layout 签名排序 | `ShaderCore.cpp:3501-3643` |
| `_EMH_` | 编译环境整体哈希（define 一致性保险丝） | `ShaderCompilerEditor.cpp:187-207`；`MaterialShader.cpp:283-319` |
| `FGlobalShaderMapId` | 全局 map 身份 + 类型级枚举 | `GlobalShader.cpp:379-468` |
| `FMaterialShaderMapId::CookedShaderMapIdHash` | 材质 map 的 cooked 身份（20 B） | `MaterialShared.h:1126-1215`；`MaterialShader.cpp:1141-1163` |
| `FMaterialShaderMapLayout` / `ShaderMapHash` | 合法集物化 + 完整性指纹 | `MaterialShaderMapLayout.h:26-49`；`MaterialShader.cpp:3096-3097` |
| `FShaderMapResourceCode` / `ResourceHash` | 字节码归集、去重、map 键 | `ShaderResource.cpp:232-303` |
| `FShaderMapBase::Serialize` | **唯一落盘/读盘入口** | `ShaderMap.cpp:311-468` |
| `FSerializedShaderArchive` | 库文件格式（6 表 + 2 派生表） | `ShaderCodeArchive.h:88-128` |
| `FShaderMapEntry` / `FShaderCodeEntry` | CSR 区间 / blob 表项 | `ShaderCodeArchive.h:44-55`、`:66-85` |
| `FShaderLibraryCooker` | 库构建门面（editor-only） | `ShaderCodeLibrary.h:269-272`；`ShaderCodeLibrary.cpp:4573-4637` |
| `FShaderCodeLibrary::InitForRuntime` | 运行期挂载（缺失即致命） | `ShaderCodeLibrary.cpp:4290-4352` |
| `FShaderCodeLibrary::LoadResource` | 运行期唯一查询 | `ShaderCodeLibrary.cpp:4412-4421`、`:3638-3657` |
| `FShaderCodeArchive::CreateShader` | 读 blob + 解压 + 建 RHI 对象 | `ShaderCodeArchive.cpp:1408-1493` |
| `FShaderResourceTable` | 运行期资源表 + `ResourceTableLayoutHashes` | `RHIResources.h:788-848` |
| `EShaderPlatform` | 编译期封闭平台枚举（uint16） | `RHIShaderPlatform.h:10-61` |
| `FDataDrivenShaderPlatformInfo::ShaderPropertiesHash` | 能力集合整体哈希 | `DataDrivenShaderPlatformInfo.cpp:205-229` |
| `FPipelineCacheFileFormatPSO` | PSO 全量描述子 | `PipelineFileCache.h:105-233`；`PipelineFileCache.cpp:1281-1456` |
| `FPipelineFileCacheManager` | 录制 / 保存 / 拒绝 | `PipelineFileCache.cpp:1949-2028`、`:2420-2935`、`:3657-3746` |
| `FShaderPipelineCache` | 回放：分批 / 预算 / mask / 进度 | `ShaderPipelineCache.h:29-78, 94-99`；`ShaderPipelineCache.cpp:1008-1251`、`:835-861` |
| `NumPrecompilesRemaining` | 加载屏唯一进度源 | `ShaderPipelineCache.cpp:835-861`；`KismetRenderingLibrary.cpp:976-979` |
| `FStableShaderKeyAndValue` | 构建无关的 shader 稳定键 | `ShaderCodeLibrary.h:120-174`；`ShaderCodeLibrary.cpp:637-653` |

## 附录 B：一句话对照（UE → Maho）

| UE | Maho 对应物 | 差异 |
|---|---|---|
| `FShaderType` + `TotalPermutationCount` | program 声明（编译期常量） | 无反射、无函数指针 vtable |
| `TShaderPermutationDomain` | `FVariantAxes` / 位映射 | 同构，须保留"维度顺序不可变"约束 |
| `EShaderPlatform`（uint16） | `platformId`（small int） | 只有 Vulkan 若干档 |
| `ShaderPropertiesHash` | 由 cook 命令行/manifest 给出的平台描述串 | 不从设备读 |
| `FShaderCompileJob::GetInputHash`（Blake3） | `ProgramKey`（SHA-256） | 同职责 |
| `ShaderCompileWorker` 子进程 | 进程内 shaderc 调用 | 无 IPC、无协议版本 |
| DDC 树 | 无（可选：一层 `Saved/ShaderCache`） | 不建树 |
| `FSerializedShaderArchive` + blob | `ShaderLibrary.bin`（进 `.mpak`） | 定宽表 + 有序 key 数组 + 二分 |
| `.assetinfo.json` | cook manifest（`ProgramKey → asset`） | 同职责，版本化 + 排序 |
| `.rec.upipelinecache` / `.stable.upipelinecache` | PSO 记录文件（扩现有容器） | 同结构、平台槽换 Vulkan 版本/设备档 |
| `FShaderPipelineCache` 回放 | 加载期 PSO 预热 | 同职责，先做"每帧 N 个 / M ms" |

## 附录 C：本报告刻意没写的

1. **Maho 侧任何代码/头文件/构建脚本**：本任务只允许写这一个 `.md`（与 `docs/ue_distill/` 下其它蒸馏报告同规矩）。
2. **UE 的 Editor 侧 widget / 蓝图暴露**：与 F7 无关，只保留 `KismetRenderingLibrary.cpp:976-979` 作为"进度需要对外可读"的证据。
3. **Nanite / RayTracing / Substrate 专用通道**：只在"置换上限 1304（`ShaderCompiler.cpp:4782-4791`）/ RT target env 1.2（`VulkanShaderCompiler.cpp:91-94`）/ RT payload 大小不匹配导致回放链脆（`ShaderPipelineCache.cpp:1182-1228`）"三处被引用，未展开。
4. **具体压缩算法参数**（Oodle 档位、zstd 级别）：UE 只给"压缩不划算就存原样"这条策略（`ShaderCodeArchive.h:566-570`），参数必须按 Maho 自己的体积/时间实测决定。

---

**（完）**