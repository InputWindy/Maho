# UE 5.6 Shader Permutation 全链路蒸馏（轴 → 裁决 → defines → key → cook → 运行期 → PSO）

> **来源**：合并两份只读侦察结果 —— A《permutation core》（C++ 侧建模与裁决）、B《cook + PSO precache》（落盘、运行期查询、PSO 录制回放）。
> **UE 根**：本机检出的 UE 5.6 源码树（下文 `Engine/Source/...:行号` 均相对该树的 `Engine/` 上级目录）。该树带厂商定制补丁（源码内有 `PM ENGINE MOD` 标记）；凡此类路径一律标【本树补丁】，不当原版 UE。
> **Maho 根**：本仓库根（下文 `Plugins/...:行号`、`docs/...` 均相对仓库根），现状锚点见 §7.1。
> **约束**：只读侦察，未修改任何 UE 文件；本报告是唯一写入物。

**证据标签**：【事实】= UE 源码可验证（附 file:line）；【本树补丁】= 该树独有、非原版；【建议】= 我的架构判断，无源码背书。

---

## 0. 读法与前提纠正

### 0.1 五个"听起来存在、实际不存在"的符号

先纠正，否则后面的引用会指向空气（全 `Engine/Source` 检索 0 命中）：

| 被点名的东西 | 实际对应物 | 证据 |
|---|---|---|
| `FShaderType::GetPermutationKey` | `AppendShaderDependencies(FShaderKeyGenerator&, ...)` | `Engine/Source/Runtime/RenderCore/Private/ShaderCore.cpp:3501` |
| `FShaderType::GetEnvironmentHash` | 两个字面量 `_EMH_`（Environment Modification Hash） | 全局 `Engine/Source/Runtime/Engine/Private/ShaderCompiler/ShaderCompilerEditor.cpp:187-207`；材质 `Engine/Source/Runtime/Engine/Private/Materials/MaterialShader.cpp:283-319` |
| `ShaderLibraryCooker.cpp/.h` | `FShaderLibraryCooker` 是 `ShaderCodeLibrary.h:272` 里的 struct（整段在 `#if WITH_EDITOR`，269-270），实现在 `ShaderCodeLibrary.cpp:4573-4910` | — |
| `PSOCache.*` | `Runtime/RHI/Public/PipelineFileCache.h` + `Runtime/Engine/Public/PSOPrecache.h` | 两套东西，见 §3.5 |
| `ShaderCompilerJobQueue.*` / `PipelineCache/` 目录 | `FShaderCompilingManager`（`ShaderCompiler.h:875`）+ `FShaderCompileJobKey`（`ShaderCompilerJobTypes.h:305`）；目录拆成 `PipelineCacheUtilities.*` / `ShaderPipelineCache.*` / `PipelineStateCache.*` | — |

实际存在的三个 hash 成员：`FShaderType::GetSourceHash`（`Shader.h:1375`）、`FShaderPipelineType::GetSourceHash`（`Shader.h:2022`）、`FVertexFactoryType::GetSourceHash`（`VertexFactory.h:440`）——**都只哈希源文件，不含 defines、不含 PermutationId**。

### 0.2 十条结论速查（先看这个，细节在后）

| # | 结论 | 关键证据 |
|---|---|---|
| 1 | 轴是**类型**（tag struct + `DefineName`），不是字符串表；一个 domain 压成一个 `int32`，第一维是最低位 | `ShaderPermutation.h:47-122, 432-435` |
| 2 | 每加一维**自动**产生一个 define（domain 自己 `SetDefine`），作者只写"额外"的 define | `ShaderPermutation.h:310-321`；`Shader.h:1669-1680` |
| 3 | 裁决是**每 shader 类型一个**静态谓词，不是全局注册表；非法组合=静默不编译，**绝不报错** | `Shader.cpp:460-463`；`GlobalShader.cpp:404-411` |
| 4 | 轴进 key 只有"一个整数"：`PermutationId`；define 名与值**不进**那条字节流 | `ShaderCore.cpp:3529-3534` |
| 5 | define 与 key 的一致性靠 `_EMH_`（对编译环境整体再哈希一次）兜底，这是 UE 唯一的保险丝 | `ShaderCompilerEditor.cpp:187-207` |
| 6 | shader 代码**没有独立 cook 入口**：保存包时顺手把代码注册进共享库 | `ShaderMap.cpp:338-366` |
| 7 | 库的身份是**内容寻址**：`ResourceHash = SHA1(有序的 shader hash 数组)`；包内只留 20 字节 | `ShaderResource.cpp:232-243`；`ShaderMap.cpp:353-354` |
| 8 | 运行期只有一个查询：`LoadResource(ResourceHash)`；miss 分四级，最重的是 Fatal，**没有回退自编译** | `ShaderCodeLibrary.cpp:1414-1428, 4338-4348`；`ShaderMap.cpp:392-408` |
| 9 | PSO **不能离线枚举**，只能运行期录制；离线只做"合并/展开" | `ShaderPipelineCache.h:58` |
| 10 | "首帧零编译"是引擎机制，"零建管线"UE 只承诺**减免**，不承诺零 | `PipelineFileCache.cpp:3657`；`ShaderPipelineCache.h:58` |

### 0.3 一句话总览

**UE 的 permutation 是一套"编译期笛卡尔积的裁剪器"**：内容集（shader 类型 × 全 permutation × VF）→ 逐条裁决出合法集（Layout）→ 合法集逐条生成编译环境（defines）→ defines 与轴一起塌缩成 DDC key → 只有被 cook 的包才把结果写进内容寻址的共享库 → 运行期按 key 单点查表 → PSO 另起一条"录制—合并—回放"的链路。**全链路没有一个中心注册表，所有强约束都来自模板实例化与类型系统。**

---

## 1. 工业实践总览与模块入口索引

### 1.1 分层总览

```
▼ 作者层  每个 shader 类型自带一份 domain，互相不共享
    轴声明 · FPermutationDomain · 三个静态钩子
    RenderCore/Public/ShaderPermutation.h, Shader.h
▼ 注册层  进程内注册表，非磁盘
    FShaderType / FShaderPipelineType / FVertexFactoryType
    按 HashedName 有序插入 → 枚举顺序与注册顺序无关
▼ 裁决层  唯一产物：Layout + 指纹
    ShouldCompilePermutation 家族 → FMaterialShaderMapLayout
▼ 身份层  key 由三段拼成：平台 / 依赖 / 环境哈希
    AppendShaderDependencies + _EMH_ + ShaderMapAppendKeyString
▼ 编译层  可多线程/分布式，结果按 hash 归集
    FShaderCompilingManager + FShaderCompileJobKey
▼ 落盘层  内容寻址的共享库 + 包内 20 字节指针
    FShaderLibraryCooker / FSerializedShaderArchive / .ushaderbytecode
▼ 运行期层  只读单点查表 + fail-fast
    FShaderCodeLibrary::LoadResource
▼ PSO 层  与上面六层正交的另一条链路
    PipelineFileCache 录制 · .shk 稳定 key · commandlet 展开 · 分批回放
```

### 1.2 模块入口索引（架构设计时按这张表找落点）

| # | 模块 / 类 | 职责 | 入口（file:line） |
|---|---|---|---|
| 1 | `FShaderPermutationParameters` | 三个 const 字段：平台 / id / 产物类别 | `RenderCore/Public/ShaderPermutation.h:26-44` |
| 2 | `TShaderPermutationDomain` | 轴的类型化容器、混合基数编解码、define 注入 | `ShaderPermutation.h:364-463` |
| 3 | `FShaderPermutationBool/Int/SparseInt` | 三种非多维原语 | `ShaderPermutation.h:47-196` |
| 4 | `FShaderType` + `IMPLEMENT_SHADER_TYPE` | 注册、函数指针 vtable、`TotalPermutationCount` | `RenderCore/Public/Shader.h:1570-1581, 1755-1774` |
| 5 | `ShouldCompilePermutation` | **唯一存在性裁决**（频率门 + 作者谓词） | `RenderCore/Private/Shader.cpp:460-463` |
| 6 | `ModifyCompilationEnvironment` | 生成 defines（domain 自动 + 作者 + 框架注入） | `Shader.cpp:478-544` |
| 7 | `ValidateCompiledResult` | 产物合法性校验（唯一可报错的钩子） | `Shader.cpp:546-549` |
| 8 | `FShaderCompilerEnvironment` | defines 容器；哈希模式（注入 Hasher） | `RenderCore/Public/ShaderCore.h:568`；`Private/ShaderCore.cpp:1051, 1117-1128` |
| 9 | `FShaderCompilerDefinitions` | 插入序数组 + 哈希索引（不排序） | `RenderCore/Internal/ShaderCompilerDefinitions.h:465-470` |
| 10 | `AppendShaderDependencies` | key 的字节表（shader / pipeline / VF / UB 四段） | `ShaderCore.cpp:3501-3643` |
| 11 | `FGlobalShaderMapId::AppendKeyString` | 全局 map key 拼装 | `Private/GlobalShader.cpp:470-494` |
| 12 | `FMaterialShaderMapLayout` | 合法集物化 + 指纹 | `Engine/Private/Materials/MaterialShaderMapLayout.h:26-47`；`MaterialShader.cpp:2997-3098` |
| 13 | `FShaderCompilingManager` | 编译调度（Prepare/Submit/ProcessAsync） | `Engine/Public/ShaderCompiler.h:875, 1211, 1225, 1271` |
| 14 | `FShaderCompileJobKey` | job 身份 = (Type, VFType, PermutationId) | `RenderCore/Public/ShaderCompilerJobTypes.h:305` |
| 15 | `FShaderMapResourceCode` | 字节码归集、去重、`ResourceHash` | `RenderCore/Private/ShaderResource.cpp:232-303` |
| 16 | `FShaderMapBase::Serialize` | **唯一落盘入口**（保存包时触发） | `RenderCore/Private/ShaderMap.cpp:338-366` |
| 17 | `FSerializedShaderArchive` | 库文件格式（6 数组 + 2 索引） | `RenderCore/Public/ShaderCodeArchive.h:88-128` |
| 18 | `FShaderLibraryCooker` / `FEditorShaderCodeArchive` | 库构建、chunk、保存 | `ShaderCodeLibrary.h:272`；`ShaderCodeLibrary.cpp:4573-4910` |
| 19 | `FShaderCodeLibrary::InitForRuntime` | 运行期挂载（缺失即 Fatal） | `ShaderCodeLibrary.cpp:4290-4352` |
| 20 | `FShaderCodeLibrary::LoadResource` | 运行期唯一查询 | `ShaderCodeLibrary.cpp:4412-4418, 3638-3657` |
| 21 | `CookOnTheFlyServer` | cook 生命周期四段 + 并发闸门 | `UnrealEd/Private/CookOnTheFlyServer.cpp:8873, 8948, 9215, 9227` |
| 22 | `FPipelineCacheFileFormatPSO` | PSO 全量描述子（不是 hash 简写） | `RHI/Public/PipelineFileCache.h:105-233` |
| 23 | `FPipelineFileCacheManager` | PSO 录制/保存 | `RHI/Private/PipelineFileCache.cpp:3657-3748` |
| 24 | `FStableShaderKeyAndValue` | **构建无关**的 shader 稳定 key | `ShaderCodeLibrary.h:120-174`；`ShaderCodeLibrary.cpp:637-653` |
| 25 | `UShaderPipelineCacheToolsCommandlet` | 离线合并/展开 PSO 缓存 | `UnrealEd/Private/Commandlets/ShaderPipelineCacheToolsCommandlet.cpp:841, 1072, 2489` |
| 26 | `FShaderPipelineCache` | 回放：分批 + 时间预算 + 掩码 | `RenderCore/Public/ShaderPipelineCache.h:58, 94-132`；`Private/ShaderPipelineCache.cpp:1530-1586, 2073-2080` |
| 27 | `PSOPrecache` | 另一条：运行期按组件/材质预建 | `Engine/Private/PSOPrecache.cpp:101, 198` |

### 1.3 三类 shader 与一条 VF 通道：只有一种机制，三层包装

| 维度 | Global | Material | MeshMaterial |
|---|---|---|---|
| 参数结构 | `FGlobalShaderPermutationParameters`（+`GlobalShaderName`，`GlobalShader.h:72-80`） | `FMaterialShaderPermutationParameters`（+`FMaterialShaderParameters`，`MaterialShader.h:44-52`） | `FMeshMaterialShaderPermutationParameters`（+`VertexFactoryType`，`MeshMaterialShader.h:32-41`） |
| 枚举入口 | 扫全局类型表过滤出 Global（`GlobalShader.cpp:395-417`） | 每材质 × 每 shader 类型（`MaterialShader.cpp:3001-3013`） | 再加 × 每 VF（`MaterialShader.cpp:3041-3056`） |
| 归属 map | 按 shader 文件分 section（`GlobalShader.h:122-138`） | 每 (材质, 质量档, 特性档) 一份 | 同上，内部再按 VF 分（`MaterialShader.cpp:3172-3176`） |
| 组合规模 | 类型数 × P | 材质数 × P × Quality × FeatureLevel | × VF 数 |
| 特有校验 | `ShouldCompilePipeline`（`GlobalShader.cpp:501-513`） | 同名（`MaterialShader.cpp:1801-1813`） | 再加 `ShouldCompileVertexFactoryPipeline`（`MeshMaterialShader.cpp:211-224`） |

【事实】三类的 `FPermutationDomain` 是**同一个模板体系**，差异只在参数结构附加信息与多重循环（`MeshMaterialShader.cpp:187-195`）。

【事实】VF 那条路径**刻意不继承** `FShaderPermutationParameters`：`FVertexFactoryShaderPermutationParameters` 是独立结构（`MeshMaterialShader.h:43-64`）。这是"VF 是隐式轴、不是 PermutationId 维度"的类型级证据。

### 1.4 编译期 / 运行期边界总表

| 维度 | 分类 | 进 key | 运行期可变 | 证据 |
|---|---|---|---|---|
| `EShaderPlatform` | 编译期轴（平台唯一身份，无独立 ShaderModel 字段） | 是（format 名 + 版本 + LayoutParams + 平台 cvar） | 否（换平台=换整张 map） | `ShaderCompilerEditor.cpp:180-183` |
| `EShaderPermutationFlags` | 编译期"产物类别"，**不是轴取值** | 是（派生自 LayoutParams） | 否 | `Shader.cpp:2881-2889` |
| `PermutationId` | 编译期轴（domain 塌缩） | 是 | 否 | `ShaderCore.cpp:3529-3534` |
| `ERHIFeatureLevel` | 全局：**折叠进平台**；材质：独立轴 | 材质：是 | 材质侧是选择器 | `RHIGlobals.h:966-969`；`MaterialShared.h:1147-1148` |
| `EMaterialQualityLevel` | 编译期轴 **+** 运行期选择器 | 是 | 选择器 | `MaterialShared.h:1141-1145`；`Material.cpp:3018-3025` |
| 材质 static switch | 编译期轴（材质侧，与 PermutationId 正交） | 是（`StaticSwitchParameters`） | 否 | `StaticParameterSet.h:88-145`；`HLSLMaterialTranslator.cpp:9244-9253` |
| 材质标量/纹理参数 | 运行期参数 | 否（只哈希纹理引用） | 是 | `MaterialShared.h:1193` |
| shader 参数（UB/绑定） | 运行期参数 | 否 | 是 | 正是 `ValidateCompiledResult` 校验的对象（`ShaderCompiler.cpp:588`） |

【事实】判据只有一条：**出现在某条 DDC key 字节流里 ⇒ 编译期轴；从 cvar/运行期状态 `Get()` 出来选"已编译产物"⇒ 运行期选择器**。"编译期轴 + 运行期选择器"的中间态在 UE 是常态（QualityLevel）。

### 1.5 工业实践的五条主线

1. **轴即类型**，不是配置项。轴的 `DefineName` 是唯一身份，`ToDimensionValueId / ToDefineValue / FromDimensionValueId` 三函数成对（`ShaderPermutation.h:47-122, 471-522`）。
2. **三层钩子分工**：存在性 / 内容 / 合法性，**只有最后一个允许报错**（§4.2）。
3. **内容寻址**：库的身份来自内容 hash，不是名字或版本号（`ShaderResource.cpp:232-243`）。
4. **两套缓存**：shader map 级 DDC（含 `_EMH_`）与单 job 级缓存（含完整 Environment，`ShaderCompilerCore.h:233-234`）——两级各自失效。
5. **fail-fast**：缺 Global 库/缺必需 shader 直接 Fatal，不做"运行时兜底编译"（cooked 运行期根本不存在编译路径，`MaterialShader.cpp:1838-2061` 的 DDC 全在 `#if WITH_EDITOR`）。

---

## 2. 核心架构与数据流

### 2.1 主链（轴声明 → 裁决 → defines → key → cook → 运行期查询 → PSO 预缓存）

```
▼ 0  作者侧：轴声明（每个 shader 类型各自一份，互不共享）
      class FAxis : SHADER_PERMUTATION_BOOL("VISUALIZE");      ShaderPermutation.h:47-79
      using FPermutationDomain = TShaderPermutationDomain<FA,FB,FC>;
          PermutationCount = Π count_i                         :378-379
      ────────────────────────────────────────────────────────────────────
      IMPLEMENT_SHADER_TYPE 装配（Shader.h:1755-1774）
      → FShaderType{TotalPermutationCount, 三个函数指针}
▼ 1  裁决：存在性
      for id ∈ [0, PermutationCount)
        ShouldCompilePermutation = 频率门 && 作者谓词           Shader.cpp:460-463
        ├ false → 静默丢弃：不编、不报错、不留记录              GlobalShader.cpp:404-411
        └ true  → 保留 (Type, id) [+ VF 再乘一层谓词]           MeshMaterialShader.cpp:192
      产物：FMaterialShaderMapLayout{Shaders, Pipelines, MeshShaderMaps, Hash}
                                                     MaterialShader.cpp:2997-3098
▼ 2  defines：内容
      domain 逐维自动 SetDefine(DefineName, value)              :310-321
      + 作者 ModifyCompilationEnvironment（只写额外的）          Shader.cpp:478-544
      + 框架注入：函数名 define / BindingLayout / RT payload     :482, 497, 530
      + VF include 注入（必须先于 shader）                       VertexFactory.h:455-475
      产物：FShaderCompilerEnvironment（插入序数组，不排序）      ShaderCompilerDefinitions.h:465-470
      ──────────────┬────────────────────────────────────────────────────
                    │ 3a 内容哈希                3b 身份
                    ▼                            ▼
      _EMH_ = BLAKE3(env 按调用序)      AppendShaderDependencies（有序字节表）
      ShaderCompilerEditor.cpp:187-207  ShaderCore.cpp:3501-3643
      MaterialShader.cpp:283-319         · Type 名 + PermutationId + RT 参数
                                         · SourceHash（.usf include 闭包）
                                         · 参数元数据 layout hash
                                         · VF 名 + VFSourceHash + VF layout
                                         · 引用 UB（按 layout signature 排序）
                    └────────────┬───────┘
                                 ▼
▼ 3+4  DDC key（两条路径汇合）
      Global  : GSM_<GUID>_<Format>_<FmtVer>_<ShaderMapAppendKey>_<LayoutParams>_
                <LayoutHash>_<每依赖(Name,Id,RT,Hash,UB)>_<ini defines hash>_EMH_
      Material: MATSM_<...>_<QualityLevel/FeatureLevel/StaticSwitch>_EMH_
                _<AttributeMap>_<GBuffer>_<TranslatorVersion>
                                                ShaderCompilerEditor.cpp:177-210
▼ 5  cook：编译 → 归集 → 入库（唯一落盘入口是"保存包"）
      FShaderCompilingManager（多线程/分布式）                  ShaderCompiler.h:875
      → 字节码按 hash 有序插入去重（LowerBound）                ShaderResource.cpp:281-303
      → ResourceHash = SHA1(有序 ShaderHashes)                  :232-243
      → 保存包时 FShaderMapBase::Serialize：包内只写 20B hash    ShaderMap.cpp:338-366
      → 代码本体 → FShaderLibraryCooker::AddShaderCode → 共享库
      → .ushaderbytecode：6 数组 + 加载期重建两张哈希表           ShaderCodeArchive.h:88-128
      → 分块：由 asset→map 关联推导，无手写清单                   ShaderCodeArchive.cpp:818-839
▼ 6  运行期：查询（单点、只读、不编译）
      InitForRuntime → 挂载 Global/Plugin 库，缺失即 Fatal       ShaderCodeLibrary.cpp:4290-4352
      LoadResource(ResourceHash) → 遍历库栈线性查找              :4412-4418, 3638-3657
      CreateRHIShaderOrCrash(bRequired) → 缺且必需 = Fatal       :1414-1428
▼ 7  PSO 预缓存（与上面正交的独立链路）
      录制：CacheGraphicsPSO（全量描述子，含 shader hash）       PipelineFileCache.cpp:3657
      → .shk stable key（构建无关，不是字节码 hash）             PipelineCacheUtilities.cpp:393
      → commandlet build / Expand → .upipelinecache             :2489 / :1072
      回放：分批 + 毫秒预算 + 自适应 + GameUsageMask             ShaderPipelineCache.cpp:1530, 2073
      另一条：运行期 PSOPrecache（按组件/材质即时请求）           PSOPrecache.cpp:101, 198
```

### 2.2 七个阶段各自回答了什么问题（别把它们混成一个）

| 阶段 | 回答的问题 | 输入 | 输出 | 失败语义 |
|---|---|---|---|---|
| 0 轴声明 | 这个 shader 有多少种**可能的**代码形状 | 作者写的 domain | `PermutationCount` | 编译失败（模板实例化） |
| 1 裁决 | 其中**哪些**要存在 | `(Platform, id, Flags, Material?, VF?)` | `(Type, id)` 子集 + Layout 指纹 | 静默丢弃 |
| 2 defines | 每一种生成**什么**代码 | 同上 | 编译环境 | 无（纯函数，写错就编错） |
| 3 key | 怎么**唯一识别**它 | 依赖 + Layout + 平台 + env | DDC key 字符串 | 无 |
| 4 cook | 怎么**变成字节** | 合法集 | 共享库 + 包内指针 | 编译失败 → 整张 map 不 finalize |
| 5 归集 | 怎么**去重** | 并发编译结果 | 有序 hash 数组 | 无 |
| 6 查询 | 运行期怎么**取到** | `ResourceHash` | shader 对象 | Error / Fatal 四级 |
| 7 PSO | 怎么**少建管线** | 录制集合 + 掩码 | 分批预建 | 统计计数 |

### 2.3 两条独立路径 + 一条保险丝（本报告最重要的一张图）

```
     轴 ──┬──> PermutationId（整数）──> DDC key        （路径 C：身份）
          │
          └──> defines（键值对）──────> HLSL 编译输入   （路径 B：内容）
                     │
                     └──> _EMH_ ─────> 同一个 DDC key   （路径 E：保险丝）
```

【事实】路径 C 与路径 B 在 UE 里**没有任何代码保证一致**：`PermutationId` 与 defines 是两次独立推导（`ShaderCore.cpp:3529-3534` 只有整数；`Shader.cpp:478-544` 才产 defines）。【事实】`_EMH_` 是唯一兜底：define 变了但 `PermutationId` 没变时，靠它让缓存失效（`ShaderCompilerEditor.cpp:187-207`）。

【建议】这个"两条路径 + 一条保险丝"的结构是**可消除的**：若 key 直接由 defines 派生（内容寻址），路径 C 与 B 合并为一条，保险丝就不需要了。Maho 应该合并，而不是照抄保险丝（理由与代价见 §7.2、§8.4）。

### 2.4 cook 期时序（四段生命周期，全在 `CookOnTheFlyServer.cpp`）

| 阶段 | 入口 | 动作 |
|---|---|---|
| 开编 | `:5608-5609` | `SkipShaderCompilation(false)` / `SetAllowForIncompleteShaderMaps(false)` |
| 起库 | `:8873` → `:8879` / `:8919` | `InitForCooking` / `CookShaderFormats` |
| 加载期跑 | `:2315-2318`（注册 `:2345`） | `TickShaderCompilingManager` → `ProcessAsyncResults(TimeSlice,false)` |
| 收库 | `:8948` → `:8957` / `:8965` | `SaveGlobalShaderMapFiles` / `OpenShaderLibrary` |
| 装填 | `:9215` | `FinishPopulateShaderLibrary` |
| 落盘 | `:9227` / 分块 `ShaderLibraryChunkDataGenerator.cpp:64` | `SaveShaderLibraryWithoutChunking` / `SaveShaderLibraryChunk` |

【事实】库开关是 `PackagingSettings->bShareMaterialShaderCode`（`CookOnTheFlyServer.cpp:1235`）；并发闸门 `:4388`（`MaxConcurrentShaderJobs`）、`:5409`（`MaxPrecacheShaderJobs`）。

【事实】cook 期**没有任何"遍历所有材质生成清单"的代码**。谁被 cook，谁的 shader map 被序列化，谁的代码就进库（`ShaderMap.cpp:338-366`）。

### 2.5 PSO 链路（与 shader 链路唯一的耦合点是 shader hash）

```
运行期真建 PSO
  └─录制─> {全量 PSO 描述子}
       ├─> .upipelinecache（本机回放用）
       └─> .shk stable key（构建无关：类名/材质/轴/频率/平台）
cook 期 commandlet build
  ├─ 把录制集合里"同 hash 的其它 stable shader"作为候选排列
  ├─ GeneratePermutations（Commandlet:841）→ 展开成完整集合
  └─ 输出 %s_%s.stable.upipelinecache（CookOnTheFlyServer.cpp:9085, 9098-9149）
运行期回放
  └─ 分批 + BatchTime + GameUsageMask → 命中则省掉驱动编译
```

【事实】PSO key 内嵌 shader hash，所以 shader 一变 PSO key 自动失效，不需要额外版本号（`PipelineFileCache.h:118-156, 232`）。

---

## 3. 关键数据结构与内存/落盘布局

### 3.1 permutation domain

**参数结构**（3 个字段，全 const，`ShaderPermutation.h:26-44`）：

| 字段 | 类型 | 语义 | 常见误解 |
|---|---|---|---|
| `Platform` | `EShaderPlatform` | 平台**唯一身份**；format/着色器模型/平台特性全由它定 | 以为还有独立 ShaderModel 字段 |
| `PermutationId` | `int32` | 该类型在其 domain 内的混合基数索引 | 以为基类知道维度含义（不知道） |
| `Flags` | `EShaderPermutationFlags` | **产物类别**（编辑器数据 / ODSC-only），不是轴取值 | 以为可以塞业务维度 |

**Flags 只有 2 位**（`ShaderPermutation.h:17-24`）：
- bit0 `HasEditorOnlyData`：产物含编辑器专用数据；产出口唯一（`Shader.cpp:2881-2889`，`GAdditionalShaderPermutationFlags` 只允许启动时设一次，`Shader.cpp:2873-2879`）。
- bit1 `IsODSCOnly`：仅在按需编译时存在，**不进 shader map**；`IsComplete` 会剔除（`MaterialShader.cpp:3122-3123`；`GlobalShader.cpp:657-658`）。它**不由** `GetShaderPermutationFlags` 产生，是调用方按需 OR 进去的（例：`DebugViewModeRendering.cpp:157`）。

**编码**（混合基数，第一维最低位）：

```
id  = Σ v_i · Π_{j<i} c_j           // 编码：v0 + c0·(v1 + c1·(v2 + …))
v_i = (id / Π_{j<i} c_j) % c_i      // 解码：先 % c0，再 / c0 递归
```
【事实】`ShaderPermutation.h:432-435`（编码）、`:388-393`（解码）、`:378-379`（计数），`id=0` 是原点（`:208-210`）。对 `TShaderPermutationDomain<A(2),B(3)>`：`id = a + 2b`，范围 `[0,6)`。

**注入点**：`IMPLEMENT_SHADER_TYPE` 把 `PermutationCount` 写进 `FShaderType::TotalPermutationCount`（`Shader.h:1766`，同构展开另有 `:1788, 1810, 1834, 1856` 五处）。

**哨兵**：`kUniqueShaderPermutationId = 0` 用于 pipeline / `ShouldCompilePipeline` 这类"不关心具体 permutation"的场景（`Shader.h:122`；`GlobalShader.cpp:505`、`MaterialShader.cpp:1803`、`MeshMaterialShader.cpp:199`）。

**空间成本**：一个 domain = 一个 `int32`（`TotalPermutationCount` 再一个 int32）。序列化只有 `{FHashedName, int32, FSHAHash}`（`Shader.h:2070-2124`，`PermutationId` 自 `FRenderingObjectVersion::ShaderPermutationId` 起才写，`:2096-2099`）。

### 3.2 shader type 注册表与 vtable

【事实】注册用的是**裸函数指针 vtable**，不是虚函数：12 个成员（`Shader.h:1570-1581`），类型定义 `Shader.h:1283-1291`，装配宏 `SHADER_TYPE_VTABLE`（`:1744-1751`）与 `SHADER_TYPE_EDITOR_VTABLE`（`:1729-1732`）。

【事实】关键脚手架 `SHADER_DECLARE_EDITOR_VTABLE`（`Shader.h:1669-1680`）把"domain define 注入"变成全自动：每个 shader 作者都无需手写各维 define。

【事实】注册表按 `HashedName` 有序插入（`Shader.cpp:305-307` 的 `Algo::LowerBoundBy` + `Insert`），所以枚举顺序与注册顺序无关——这是可复现的第一块基石。

### 3.3 shader map（内存 image，不是字段序列化）

| 结构 | 内容 | 证据 |
|---|---|---|
| `FShaderMapContent` | `ShaderHash` 哈希表 + 四个平行数组 `ShaderTypes / ShaderPermutations / Shaders / ShaderPipelines` | `Shader.h:2507-2513` |
| `FindOrAddShader(TypeName, PermutationId, Shader)` | 唯一索引键是 `(FHashedName, int32)` | 声明 `Shader.h:2410`，调用 `MaterialShader.cpp:2791, 2804` |
| 落盘方式 | **memory image 冻结**（`FMemoryImageWriter` → `Flatten` → `SaveToArchive`），不是逐字段 `Ar <<` | `ShaderMap.cpp:321-336` |
| 包内指针 | 只写 `ResourceHash`（20 字节） | `ShaderMap.cpp:353-354` |

【事实】"内容"只是一个 `(TypeName, PermutationId) → FShader*` 的索引，**不含字节码**（`Shader.h:2507-2513`）。

### 3.4 shader code library / archive

| 字段 | 行 | 语义 |
|---|---|---|
| `ShaderMapHashes` | `ShaderCodeArchive.h:100` | 库内所有 map 的 key（= `ResourceHash`） |
| `ShaderHashes` | `:103` | 去重后的 shader 级 key（有序） |
| `ShaderMapEntries` | `:106` | `{ShaderIndicesOffset, NumShaders, FirstPreloadIndex, NumPreloadEntries}`（`:44-55`） |
| `ShaderEntries` | `:109` | `{Offset, Size, UncompressedSize, Frequency}`（`:66-82`） |
| `PreloadEntries` | `:112` | 预读段 `{Offset, Size}` |
| `ShaderIndices` | `:117` | map→shader 的扁平索引 |
| `ShaderMapHashTable` / `ShaderHashTable` | `:127-128` | 运行期 `FHashTable`，**不写盘、加载时重建** |

【事实】序列化顺序固定为上述 6 数组（`ShaderCodeArchive.cpp:620-626`）；加载时按 `GetTypeHash(FSHAHash)` 重建索引，容量 `Min(0x10000, 1<<CeilLogTwo(N))`（`:631-651`）。
【事实】`Finalize()` 只做两件事：累加 `Entry.Offset`（`:538-545`）、把每个 map 的 shader 区间合并成**间隙 ≤1024 字节**的预读段（`:547-584`）。
【事实】外层容器版本硬编码：`GShaderCodeArchiveVersion = 2` / `GShaderPipelineArchiveVersion = 1`（`ShaderCodeLibrary.cpp:75-76`），写盘时先写版本再写 `SerializedShaders`（`:2570-2580`）。

### 3.5 pipeline cache：两套东西，别混淆

| | `PipelineFileCache`（文件回放） | `PSOPrecache`（运行期预建） |
|---|---|---|
| 触发 | `r.ShaderPipelineCache.Enabled` + 缓存文件 | `r.PSOPrecache.*` |
| 数据 | `FPipelineCacheFileFormatPSO` 全量描述子 | `FPSOPrecacheParams`（位域 union） |
| 粒度 | 一次一批 PSO | 按组件/材质请求 |
| 证据 | `PipelineFileCache.h:105-233`；`ShaderPipelineCache.cpp:60-91` | `PSOPrecache.h:29-53, 430`；`PSOPrecache.cpp:101, 198` |

【事实】`FPipelineCacheFileFormatPSO` 是**全量描述子**，不是 hash 简写：图形侧含 5 个 shader hash、顶点布局、Blend/Rasterizer/DepthStencil 状态、RT 格式数组、MSAA、PrimitiveType、Subpass、MultiView、VRS、DepthBounds（`PipelineFileCache.h:118-156`）；计算侧只有一个 ComputeShader hash（`:109-117`）；RT 侧 `{ShaderHash, Frequency, ShaderBindingLayout}`（`:180-206`）；哈希 `GetTypeHash`（`:232`）。

【事实】保存粒度 `SaveMode`：`Incremental`（追加）/ `BoundPSOsOnly`（只留本次真正用过的）（`PipelineFileCache.h:320-324`）；顺序策略 `PSOOrder`：`Default / FirstToLatestUsed / MostToLeastUsed`（`:326-331`）。

【事实】stable key 字段 11 个：`ClassNameAndObjectPath / ShaderType / ShaderClass / MaterialDomain / FeatureLevel / QualityLevel / TargetFrequency / TargetPlatform / VFType / PermutationId / PipelineHash / KeyHash / OutputHash`（`ShaderCodeLibrary.h:120-174`），`ComputeKeyHash` 在 `ShaderCodeLibrary.cpp:637-653`。

### 3.6 落盘字节布局对照表（写 Maho 格式时按这个对）

| 产物 | 头 | 主体 | 索引 | 可复现性 |
|---|---|---|---|---|
| 包内 shader map | 无（memory image 自带版本） | `ResourceHash`（20B）+ 冻结的 memory image | 无 | 依赖 image 布局参数 |
| `.ushaderbytecode` | `uint32` 版本 | 6 个 TArray 顺序直写 + 扁平字节码 | 加载时重建 2 张 `FHashTable` | 数组顺序 = hash 序（本树另有显式排序） |
| `.shk` | `Header.NumEntries` + 头 | `TSet` 直出（**无排序**） | 无 | **弱**（同插入序才一致） |
| `.upipelinecache` | magic/version（本树 `MAHO`/`CACH`，Maho 侧） | PSO 描述子数组 | 无 | 依赖 `PSOOrder` |
| ShaderMap key 字符串 | — | 平台段 + 依赖段 + `_EMH_` | — | 依赖"只排不稳定集合"策略 |

### 3.7 规模量级（决定 Maho 需不需要这套复杂度）

| 量 | UE 实数 | 证据 |
|---|---|---|
| 单类型 permutation 上限的"作者期望值" | **300**（检查被注释掉，因为存量 shader 超标） | `ShaderCompiler.cpp:4948-4954` |
| 单 shader 文件 key 拼接代码 | **约 1180 行**手写 `KeyGen.Append` | `Shader.cpp:1692-2871` |
| `FShaderType` vtable 钩子 | 12 个裸函数指针 | `Shader.h:1570-1581` |
| `IMPLEMENT_SHADER_TYPE` 同构宏 | 6 个 | `Shader.h:1755-1864` |
| 预读段合并阈值 | 1024 字节 | `ShaderCodeArchive.cpp:547-584` |
| 索引重建容量上限 | `0x10000` | `ShaderCodeArchive.cpp:634-650` |

【建议】Maho 单场景 shader 类型数在数十量级、轴 12 个左右、合法组合目标"可枚举量级"（F4 验收原文），**不需要**1180 行 key、不需要 12 函数指针 vtable、不需要 300 上限的门禁注释掉这种妥协。

---

## 4. 唯一裁决点与"新增轴强制更新"的工业机制

### 4.1 "唯一裁决点"在 UE 到底是什么

**结论：不是全局单点，而是"每 shader 类型唯一 + 三个调用者 + 两层门"。**

| 层级 | 谓词 | 语义 | 证据 |
|---|---|---|---|
| 类型级（第一道门，**唯一**） | `FShaderType::ShouldCompilePermutation` | 频率门 && 作者谓词 | `Shader.cpp:460-463` |
| 类型级（VF 并列谓词） | `ShouldCompileVertexFactoryPermutation` → `VFType->ShouldCache` | VF 是否服务这个 shader | `MeshMaterialShader.cpp:192-195`；`VertexFactory.h:331, 445-448` |
| 实例级（第二道门） | `Material->ShouldCache` | 该材质实例是否要这个组合 | `MaterialShader.cpp:2357, 3140, 3174` |
| 管线级 | `ShouldCompilePipeline` / `ShouldCompileVertexFactoryPipeline` | pipeline 组合是否合法 | `GlobalShader.cpp:501-513`；`MeshMaterialShader.cpp:211-224` |

**三个调用者**（同一个谓词，被三处扫描）：
1. 全局 map id 构造：`GlobalShader.cpp:404-411`（id 升序）。
2. 材质 Layout 构造：`MaterialShader.cpp:3015, 3048, 3056`。
3. PSO 预缓存：`ShaderCompiler.cpp:4934-4946`（同时查 `ShouldPrecachePermutation`）。

**唯一产物**：`FMaterialShaderMapLayout` —— 一个 map 一份，带 `ShaderMapHash` 指纹（`MaterialShaderMapLayout.h:26-47`；`MaterialShader.cpp:2997-3098`），进程内缓存（`FMaterialShaderMapLayoutCache`，`MaterialShader.cpp:2938-2967`，取用 `:3107-3109`）。

【事实】指纹只吃有序的 `(TypeName, PermutationId)`（`MaterialShader.cpp:3020-3021, 3096-3097`）——**不吃源码 hash**。这是有意的：源码变了应该由 `SourceHash`/`_EMH_` 失效，不该重排布局。

### 4.2 三个钩子的契约矩阵

| 作者意图 | 正确钩子 | 结果 | 源码 |
|---|---|---|---|
| 这个组合不该存在（平台不支持 / 与另一维冲突） | `ShouldCompilePermutation` 返回 false | **不编译，无声**；运行期 `IsComplete` 可能 Warning | `Shader.cpp:460-463` |
| 变了组合就要变 HLSL | `ModifyCompilationEnvironment` 加 define | 编出不同代码 | `Shader.cpp:478-544` |
| 编出来了但用法非法（绑了不该绑的参数） | `ValidateCompiledResult` + `OutError` | **编译失败**，整张 map 不 finalize | `Shader.cpp:546-549`；`ShaderCompiler.cpp:576-609, 2049-2093` |
| 组合不合法是**编程错误** | `checkf` | 编译期/启动期崩（最快的失败） | 例：`Shader.cpp:507, 515-516, 522` |

【事实】`ShouldCompilePermutation` 的早退语义：先看平台是否支持该 frequency，再问作者（`Shader.cpp:460-463`），避免作者每处写 `IsFeatureLevelSupported`。
【事实】`ModifyCompilationEnvironment` 必须是**纯函数**，且 define 写入**顺序敏感**（理由见 §5.2）；domain 的 define 先、作者的后（`Shader.h:1670-1675`）。
【事实】`ValidateCompiledResult` **只看 `FShaderParameterMap`，看不到轴组合**——它校验的是"产物里绑了什么"，不是"这个组合合不合法"（`Shader.cpp:546-549`；典型用例 `BasePassRendering.h:361-370`）。
【事实】VF 那条校验路径是"错误数组变长即失败，**忽略返回值**"，是历史不一致处（`ShaderCompiler.cpp:598-605`）。

### 4.3 新增一个轴：UE 靠 7 类机制强制（逐条证据）

**前提纠正：UE 没有"加轴就强制全局更新"的机制，而且这是刻意的**——每个 shader 类型自带 `FPermutationDomain`，加轴只影响你改的那个类。真正的强约束是"少写东西就编译不过"。

| # | 机制 | 强制度 | 证据 |
|---|---|---|---|
| M1 | **模板实例化**：`IMPLEMENT_SHADER_TYPE` 引用 `ShaderClass::FPermutationDomain::PermutationCount` | 编译期（最强）：漏写 `FPermutationDomain` 直接失败 | `Shader.h:1766`（另 `:1788, 1810, 1834, 1856`） |
| M2 | **未知维度 static_assert**：`Get<不存在的轴>()` 立即失败；用 `sizeof(T)==0` 绕开 clang 对 `static_assert(false)` 的提前求值 | 编译期 | `ShaderPermutation.h:257, 267`（注释解释原因 `:253-256`） |
| M3 | **X-macro 单一真源 + 长度断言**：类型名表与枚举等长 | 编译期 | `Shader.h:1246-1253, 1264-1270, 1602-1613, 1611`；同类手法 `MaterialShared.cpp:229` |
| M4 | **运行期 checkf**：id 越界 / bool 非 0-1 / sparse 未命中 / 空 domain | 运行期（立刻炸） | `ShaderPermutation.h:76, 106, 119, 144, 151, 246, 392, 454` |
| M5 | **版本闸门**：`PermutationId` 只在某 ObjectVersion 之后序列化 | 序列化兼容 | `Shader.h:2096-2099` |
| M6 | **覆盖度检查**：`IsComplete` 逐条比对"应有"与"实有"，缺失即 Warning | 运行期（唯一实际兜底） | `MaterialShader.cpp:3113-3165`；`GlobalShader.cpp:657-658` |
| M7 | **自动失效**：新维自动改 `PermutationCount` 与 `_EMH_` → 全量失效 DDC | 无需作者做任何事 | `ShaderCore.cpp:3529-3534`；`ShaderCompilerEditor.cpp:187-207` |

**M1 的细节**（为什么它真的能兜住）：`SHADER_DECLARE_EDITOR_VTABLE` 里实例化 `typename ShaderClass::FPermutationDomain PermutationVector(Parameters.PermutationId)`，要求 domain 有 `explicit (int32)` 构造；下一行的 `static_cast<const typename ShaderClass::FPermutationParameters&>(Parameters)` 要求 `FPermutationParameters` 确实派生自 `FShaderPermutationParameters`（`Shader.h:1669-1680`）。

**M7 为什么成立**：domain 每维都会自动 `SetDefine(DefineName, value)`（`ShaderPermutation.h:310-321`），所以"加一维"必然引入一个新 define，`_EMH_` 必然变 → key 必然变 → 旧缓存整体失效。**不需要也不要手动 bump 版本号。**

### 4.4 UE 没做到的那一环（这条对 Maho 最关键）

| 缺口 | 现象 | 后果 | 证据 |
|---|---|---|---|
| G-a 无"轴被读"证明 | 轴加了但没人读它 | 只产生**死 permutation**（因为 define 自动生成，代码不读而已）——不编错，只是浪费 | 机制见 `ShaderPermutation.h:310-321`；无任何断言 |
| G-b 非法无可读原因 | `false` 无理由、无日志 | 排查"为什么这张图少了某 pass"只能靠 `IsComplete` 的 Warning | `GlobalShader.cpp:404-411` |
| G-c CI 不失败 | 缺组合只在运行期 Warning | 出包漏变体在 CI 上是绿的 | `MaterialShader.cpp:3136-3149` |
| G-d 组合爆炸无门禁 | 300 上限检查被**注释掉** | 只能靠人肉控制 | `ShaderCompiler.cpp:4948-4954` |
| G-e VF 不计入 `PermutationCount` | 全排列扫描必须嵌套 VF 循环，漏了循环=漏变体 | 组合数说不清 | `MaterialShader.cpp:3041-3056, 3172-3183` |

【建议】这五个缺口是 Maho 可以**结构性超越** UE 的地方，不是"UE 也这样所以我们也这样"。具体做法见 §8.3 门禁 G4/G5/G7。

### 4.5 UE 机制 → Maho F4 对应物

| UE 机制 | Maho 对应物 | 强度对比 |
|---|---|---|
| M1 模板实例化 | 轴表为 `constexpr` 单一真源，计数派生（§8.1） | 等价 |
| M2 未知维度 static_assert | 轴表查找失败 = 编译期错误（`constexpr` 查表 + `static_assert`） | 等价 |
| M3 X-macro 长度断言 | 轴↔bit 双射 `static_assert`（§8.3 G1） | **更强**（多一条"无孤儿位"） |
| M4 运行期 checkf | 同（断言 + Sandbox 单测） | 等价 |
| M5 版本闸门 | Maho 无序列化轴，用**黄金 key 测试**替代（§8.3 G7） | **更强**（可回归） |
| M6 运行期覆盖度 | **构建期**覆盖矩阵 + cook 门禁（§8.3 G5） | **更强**（提前到 CI） |
| M7 自动失效 | key 由 defines 派生，天然自动 | **更强**（不靠保险丝） |

---

## 5. 复杂数学 / 算法与可复用清单

### 5.1 混合基数编码（本域唯一的"数学"）

**定义**：轴 `i` 有 `c_i` 个取值，取值 id 为 `v_i ∈ [0, c_i)`；全序 id：

```
id  = Σ_{i=0..n-1} v_i · Π_{j<i} c_j
range = [0, Π c_i)
```

**正运算**（编码，第一维最快变化）：
```cpp
id = v0 + c0 * (v1 + c1 * (v2 + ... ))      // 等价于右折叠
```

**逆运算**（解码，取模 + 整除，O(n)）：
```cpp
for (i = 0; i < n; ++i) { v_i = id % c_i; id /= c_i; }
```

【事实】UE 实现：编码 `ShaderPermutation.h:432-435`（`TDimension::ToDimensionValueId(v) + Count * Tail.ToDimensionValueId()`），解码 `:388-393`（`% Count` + `/ Count` 递归），计数 `:378-379`。

**性质与工程含义**：

| 性质 | 含义 |
|---|---|
| 存储 O(1)（一个 int32） | 序列化/比较/哈希/存盘全是一个整数 |
| 编码 O(n)、解码 O(n) | n 是轴数（Maho ≈ 12），可忽略 |
| 双射（当且仅当 `v_i < c_i`） | 越界必须 checkf，否则两个不同组合撞同一个 id |
| 第一维最低位 | 在**最前**加一维会让所有旧 id 语义全变；在**末尾**加一维且取 0 值时旧 id 不变 |
| 乘法无溢出保护 | 【事实】`ShaderPermutation.h:379` 是裸 `int32` 乘法，`checkf` 用的是溢出后的值（`：392`） |

【建议】Maho 的轴数虽小，但"溢出无保护"这条不要继承：用 `constexpr` 带检查的乘法，`count` 超过 `uint32` 上限直接编译失败（§8.1 约束 5）。同时**不要**把混合基数 id 当作对外身份——它丢掉了"哪个轴不同"的信息，诊断价值为零（§8.4）。

**复杂度对比**：UE 的 `TShaderPermutationSparseInt` 反解是**递归线性搜索**（`ShaderPermutation.h:172-179`），每次 `Get`/格式化都可能走 O(N)。【建议】Maho 用静态表 + 二分或直接线性查表（N≤8 时线性更快且无分支预测惩罚）。

### 5.2 哈希与指纹（四个不同的哈希，别混）

| 哈希 | 输入 | 算法 | 用途 | 证据 |
|---|---|---|---|---|
| `SourceHash` | 某个 `.usf` 的**include 闭包**（按平台缓存） | SHA1 | 判断"源文件变了没" | `Shader.cpp:584-587`；`ShaderCore.cpp:3058-3119`；VF 同构 `VertexFactory.cpp:187-189` |
| `_EMH_` | 编译环境的**有序 define 流** + 其它 env 字段 | BLAKE3（注入式 Hasher） | 兜住"define 变了但 PermutationId 没变" | `ShaderCore.cpp:1051, 1117-1128`；`ShaderCompilerEditor.cpp:187-207` |
| `ResourceHash` | **有序**的 shader 字节码 hash 数组 | SHA1 | 库/包的身份（内容寻址） | `ShaderResource.cpp:232-243` |
| `ShaderMapHash` | 有序的 `(TypeName, PermutationId)` | 未指定（增量 Hasher） | 裁决结果指纹 | `MaterialShader.cpp:3020-3021, 3096-3097` |

**`_EMH_` 的关键实现细节**（这是全篇最值得抄的一条）：
【事实】`FShaderCompilerEnvironment(FMemoryHasherBlake3&)` 构造一个"哈希模式"的环境（`ShaderCore.cpp:1051`，声明 `ShaderCore.h:568`）；此模式下 `SetDefine` 不走 map，而是**按调用顺序**把 Name/Value 字节直接灌进 Hasher（`ShaderCore.cpp:1117-1128`）。
【事实】⇒ **同一组 define 换一个写入顺序，`_EMH_` 就变**。这是"`ModifyCompilationEnvironment` 必须是确定性纯函数"的硬性技术原因，而 UE 没有任何断言检查这一点。

【建议】Maho 应当**利用**这个性质而不是继承它的脆弱性：把 define 收集成 `std::vector` → 排序 → 逐条喂 hasher。这样"顺序"这个自由度被消除，同一集合必同 hash，且与代码书写顺序无关。代价是失去"写入顺序本身也是语义"的表达力——但 Maho 的 define 都是独立宏，不存在这个需求。

**全局侧 `_EMH_` 的遍历顺序**（【事实】必须与真实编译顺序严格一致）：
外层按 `ShaderTypeDependencies` 顺序、内层按 `PermutationId` 升序（`ShaderCompilerEditor.cpp:189-201`）；MeshMaterial 再嵌 `VertexFactoryTypeDependencies`，且**VF 的 `ModifyCompilationEnvironment` 必须先于 shader 的**（`MaterialShader.cpp:302-313`，注释 `:310-311`）。

### 5.3 有序插入去重 + 预读段合并

**有序插入去重**（`ShaderResource.cpp:281-292`）：
```
Index = LowerBound(ShaderHashes, InHash)
if (Index == Num || ShaderHashes[Index] != InHash)  Insert(InHash, Index)
else                                                只合并 editor-only 数据与 warning
```
复杂度 O(N) 搬移 + O(log N) 查找；N = 该 map 的 shader 数（几十~几百）。
性质：**数组顺序与并发完成顺序无关** → 同一内容必得同一数组 → 同一 `ResourceHash`。这是"两次 cook 逐字节一致"的根。

**预读段合并**（`ShaderCodeArchive.cpp:547-584`）：
```
按 offset 排序所有 shader 区间
贪心合并：相邻区间间隙 ≤ 1024B → 合成一个 PreloadEntry
目的：把每个 map 的随机 I/O 次数压到"预读段数"
```
复杂度 O(N log N)（排序主导）。这是**参数化实现**，Maho 可以直接搬参数（1024 可调）。

### 5.4 两级索引重建（容量公式）

【事实】加载时按 `GetTypeHash(FSHAHash)` 重建两张 `FHashTable`，容量 `Min(0x10000, 1 << CeilLogTwo(N))`（`ShaderCodeArchive.cpp:631-651`）。

**为什么值得抄**：索引不落盘 ⇒ 文件里没有指针/偏移冗余 ⇒ 文件可被任意工具重排 ⇒ 且容量是 N 的**纯函数**，重建结果与插入顺序无关（只要遍历顺序确定）。

【建议】Maho 的 `ShaderLibrary.bin` 同样"只存 6 数组 + 加载重建"，但容量公式可以用更简单的 `N*2` 上取整——**语义不变**（不落盘），只是分布不同。

### 5.5 PSO 分批自适应控制（一个极简控制律）

【事实】三档 `BatchMode`：`Background / Fast / Precompile`（`ShaderPipelineCache.h:94-99`），每档两个旋钮：条数 + 毫秒预算（`ShaderPipelineCache.cpp:60-91`）。
【事实】每批取 `min(剩余, BatchSize)` 条（`:1530-1549`），按上一批耗时相对 `BatchTime` 的方向做 `BatchSize ± 1`（`:1940-1955`）。
【事实】并发保护：`PipelineStateCache::GetNumActivePipelinePrecompileTasks() < shaderpipeline.MinPrecompileTasksInFlight`（`:1510-1527`）。

**控制律（我的归纳，非源码原文）**：
```
BatchSize_{k+1} = clamp(BatchSize_k + sign(BatchTime - Elapsed_k), 1, MaxBatchSize)
```
这是一阶 bang-bang 控制，无积分项、无震荡抑制——够用，因为目标只是"每批别超时太多"。

### 5.6 可复用清单（带移植分类）

| # | 算法/机制 | 要点 | 出处 | 分类 | 移植代价 |
|---|---|---|---|---|---|
| R1 | 混合基数编解码 | 见 §5.1 | `ShaderPermutation.h:388-393, 432-435` | **direct-port** | 低（30 行） |
| R2 | 轴即类型（tag struct + DefineName + 三函数） | 一份定义服务编号/define/反解/打印 | `ShaderPermutation.h:47-122` | **adapt-interface** | 中（模板→constexpr 表） |
| R3 | `_EMH_`：编译环境整体哈希进 key | 见 §5.2 | `ShaderCore.cpp:1117-1128` | **adapt-interface** | 中（改排序） |
| R4 | `ResourceHash = SHA1(有序 hash 数组)` | 内容寻址的根 | `ShaderResource.cpp:232-243` | **direct-port** | 低 |
| R5 | 有序插入去重 | LowerBound + Insert | `ShaderResource.cpp:281-292` | **direct-port** | 低 |
| R6 | 预读段合并（≤1024B） | 贪心 | `ShaderCodeArchive.cpp:547-584` | **direct-port** | 低 |
| R7 | 两级索引不落盘 + 加载重建 | 容量是 N 的纯函数 | `ShaderCodeArchive.cpp:631-651` | **direct-port** | 低 |
| R8 | Layout 物化 + 指纹 | 合法集是数据结构，不是 if 链 | `MaterialShaderMapLayout.h:26-47` | **adapt-interface** | 中 |
| R9 | stable key（构建无关） | PSO 不绑字节码 hash | `ShaderCodeLibrary.h:120-174` | **adapt-interface** | 中（字段砍到 4 个） |
| R10 | PSO 分批 + 时间预算 + 自适应 | 见 §5.5 | `ShaderPipelineCache.cpp:1530-1586, 1940-1955` | **direct-port** | 低 |
| R11 | 确定性输出排序 | 排 hash 不排名字 | `ShaderCodeLibrary.cpp:2391-2520`【本树补丁】 | **direct-port** | 低 |
| R12 | UB 按 layout signature 排序 | 不按名字 | `ShaderCore.cpp:3628-3642` | **direct-port** | 低 |
| R13 | 四层去重分工 | 见 §6.3 | `MaterialShader.cpp:2353, 2368`；`Shader.h:2410`；`ShaderResource.cpp:281`；`ShaderCodeArchive.cpp:140-202` | **reference-only** | 高（Maho 无四层） |
| R14 | `GameUsageMask` 5 桶位段 | Fortnite 业务形状 | `ShaderPipelineCache.cpp:2073-2080` | **reference-only** | — |
| R15 | `SparseInt` 递归线性搜索 | O(N) 且难调试 | `ShaderPermutation.h:126-196` | **reference-only**（反面教材） | — |
| R16 | 巨型 key 字符串拼接 | 1180 行手写 | `Shader.cpp:1692-2871` | **reference-only**（反面教材） | — |
| R17 | 12 函数指针 vtable + 6 宏 | 加钩子改 5 处 | `Shader.h:1570-1581, 1755-1864` | **reference-only**（反面教材） | — |

---

## 6. 工业避坑与边界条件

### 6.1 非法组合：静默是设计，不是 bug

【事实】`ShouldCompilePermutation == false` 的完整后果链：
1. 上游只是把 id 从依赖列表里跳过（`GlobalShader.cpp:404-411`；`MaterialShader.cpp:293-307` 的 `if (bVFShouldCache && bShaderShouldCache)`）。
2. **没有 error，没有 log**。
3. 后果在**运行期**才可能暴露：`FMaterialShaderMap::IsComplete` 比对"应有"与"实有"，缺失即 `UE_LOG(LogMaterial, Warning, "Incomplete material %s, missing FMaterialShader (%s, %d).")`（`MaterialShader.cpp:3136-3149`；VF 缺失 `:3182`；`(Type,Perm)` 缺失 `:3186`；pipeline 缺失 `:3160, 3208`）。

**漏 cook 的五级暴露链**（从轻到重）：

| 级 | 症状 | 证据 |
|---|---|---|
| 1 | cook 期 `Incomplete material ...` Warning | `MaterialShader.cpp:3144` 等 |
| 2 | 运行期 `Missing shader resource for hash ...` Error | `ShaderMap.cpp:403` |
| 3 | 真要建 shader 且必需 → `Fatal: unable to create a shader` | `ShaderCodeLibrary.cpp:1424` |
| 4 | 启动时 Global 库缺失 → Fatal + 弹框 | `ShaderCodeLibrary.cpp:4338-4348` |
| 5 | PSO 回放统计 `had missing shaders` | `ShaderPipelineCache.cpp:2177` |

【建议】Maho 必须把第 1 级做成**构建失败**，而不是 Warning。UE 的五级里只有第 3/4 级会阻断，而它们发生在玩家机器上。

### 6.2 平台差异

| 差异点 | UE 做法 | 证据 | 对 Maho 的含义 |
|---|---|---|---|
| FeatureLevel | 全局侧**折叠进 `EShaderPlatform`**（无独立轴） | `RHIGlobals.h:966-969` | Maho 单平台（Vulkan），无需此抽象 |
| ShaderModel | 隐含在 format 名里（如 `PCD3D_SM6`） | `ShaderCompilerEditor.cpp:180` | Maho 用 SPIR-V target 版本进 key |
| 编译器版本 | `ShaderFormatVersion` 进 key | `ShaderCompilerEditor.cpp:181` | Maho 应把 shaderc/SPIRV-Tools 版本进 key（否则换工具链不失效） |
| 平台分支 cvar | 平台 cvar 文本进 key | `Shader.cpp:1704-1725, 1884-1892` | **禁止照搬**（§7.4） |
| 原生 shader 归档 | Metal 等平台走 `IShaderFormat::CreateShaderArchive` | `ShaderCodeLibrary.cpp:2649-2674` | Maho 不需要 |
| ODSC-only | 不进 map，`IsComplete` 剔除 | `MaterialShader.cpp:3122-3123` | Maho 无按需编译，不需要该 flag |
| 32/64 位与字段对齐 | `FPlatformTypeLayoutParameters.AppendKeyString` | `GlobalShader.cpp:474`；`MemoryLayout.h:798-816` | Maho 无 memory image，不需要 |

### 6.3 可复现性：两次 cook 为什么能逐字节一致

**结构性保证（原版 UE 就有，10 条）**：

| # | 保证 | 证据 |
|---|---|---|
| 1 | shader 进入数组时按 hash 有序插入（与并发完成顺序无关） | `ShaderResource.cpp:281-285` |
| 2 | `ResourceHash` = 有序 hash 数组的 SHA1 | `ShaderResource.cpp:232-243` |
| 3 | 归档 offset 由数组下标累加，无空洞 | `ShaderCodeArchive.cpp:538-545` |
| 4 | 写盘顺序固定为 6 数组 | `ShaderCodeArchive.cpp:620-626` |
| 5 | 加载期哈希表按序重建，容量是 N 的纯函数 | `ShaderCodeArchive.cpp:634-650` |
| 6 | shader 类型枚举按 `HashedName` 有序 | `Shader.cpp:305-307, 403` |
| 7 | 布局指纹只吃有序 `(TypeName, PermutationId)` | `MaterialShader.cpp:3020-3021, 3096-3097` |
| 8 | 分块按 parent 添加顺序遍历，无并行不确定 | `ShaderCodeArchive.cpp:818` |
| 9 | 同 chunk 重复调用被去重 | `ShaderCodeLibrary.cpp:4030-4033` |
| 10 | 版本号常量硬编码写入文件头 | `ShaderCodeLibrary.cpp:75-76, 2572` |

**本树补丁（不是原版）**：`SortForDeterministicOutput`（`ShaderCodeLibrary.cpp:2390-2520`，`bNeedsDeterministicOrder` 控制）：shader 按 hash 排（`:2410-2416`）、map 按 hash 排（`:2461-2467`）、map 内索引段再排（`:2492-2493`），排完重建两张哈希表（`:2504-2519`），调用点在 `SaveToDisk`（`:2564-2568`）。

**反例（原版 UE 的真实短板）**：`.shk` stable key 文件是 `TSet` 直出、**没有排序**（`PipelineCacheUtilities.cpp:402-405, 420-461`；`Values` 是 `TSet`，`ShaderCodeLibrary.cpp:3155`）。⇒ 原版 UE 的 `.shk` 逐字节可复现是"同插入序"的弱保证，不是排序强保证。

【建议】Maho 的 `ShaderVariant.manifest` 必须显式排序后写。这条是**零成本的正确性**，没有理由不抄 PM 补丁而抄原版缺陷。

### 6.4 miss 语义（四种，必须分清）

| 场景 | 行为 | 证据 |
|---|---|---|
| 启动时 Global 库缺失 | **Fatal** + 弹框 + `RequestExit` | `ShaderCodeLibrary.cpp:4338-4348`（Fatal 在 `:4346`） |
| 加载某 map 找不到 `ResourceHash` | **Error 日志**，Resource 为空，不中断 | `ShaderMap.cpp:397-407` |
| 后续真要建 RHI shader 且 `bRequired` | **Fatal** | `ShaderCodeLibrary.cpp:1420-1425`；`bRequired=false` 返回 null 并打 Log（`:1101-1102`） |
| 单 shader 级 hash 不在库 | `ContainsShaderCode` 返回 false，调用方决定 | `ShaderCodeLibrary.cpp:4394-4408, 3696-3708` |

【事实】**没有"静默 fallback 到自编译"**：cooked 运行期不存在编译路径；fallback 只存在于 editor/DDC 路径（`MaterialShader.cpp:1838-2061` 整段 `#if WITH_EDITOR`）。

【建议】Maho 保持这个四级语义，但把第 2 级（map 级）在 ship 下也升级为 Fatal——因为 Maho 没有"部分 shader 缺失仍能画"的降级路径。

### 6.5 首帧成本：引擎机制 vs 项目配置

**引擎机制（改代码才有，配置关不掉，7 条）**：

| # | 机制 | 证据 |
|---|---|---|
| 1 | shader map 内容随包（memory image），字节码外置共享库，运行期无编译路径 | `ShaderMap.cpp:311-368, 392-414` |
| 2 | 启动即挂载 Global/Plugin 库，缺失 Fatal（fail fast） | `ShaderCodeLibrary.cpp:4290-4352` |
| 3 | 包加载期批量预读 shader map | `ShaderCodeLibrary.cpp:112-118, 4389-4392, 4164-4176` |
| 4 | 加载即建 RHI shader（`r.CreateShadersOnLoad`） | `ShaderCodeArchive.cpp:113-117` |
| 5 | PSO 文件回放：分批 + 时间预算 + 自适应 + 暂停/恢复 | `ShaderPipelineCache.cpp:60-91, 1530-1586, 1940-1955` |
| 6 | 运行期 PSO 预建（不依赖文件） | `PSOPrecache.cpp:101, 198` |
| 7 | 预读段物理布局优化（≤1024B 合并） | `ShaderCodeArchive.cpp:547-584` |

**项目配置（ini / 打包设置，10 条）**：

| 配置 | 位置 | 影响 |
|---|---|---|
| `bShareMaterialShaderCode` | `ShaderCodeLibrary.cpp:4301`；`CookOnTheFlyServer.cpp:1235` | 走库还是内联；**零编译的前提** |
| `bSharedMaterialNativeLibraries` | `CookOnTheFlyServer.cpp:8879` | 平台原生归档 |
| `bDeterministicShaderCodeOrder` | `CookOnTheFlyServer.cpp:8900-8904`；`ShaderCodeLibrary.cpp:4743` | 触发确定性排序 |
| `bNeedsShaderStableKeys` | `CookOnTheFlyServer.cpp:8883-8898` | 生成 `.shk`，PSO 缓存的**前提**（注释 `:8893`） |
| `bDoNotChunkShaderLib` | `ShaderLibraryChunkDataGenerator.cpp:27` | 关 shader 分块 |
| `bDoNotChunkPSOCache` | `PipelineCacheChunkDataGenerator.cpp:22` | 关 PSO 分块 |
| `r.ShaderPipelineCache.Enabled` + `LastOpened` | `ShaderPipelineCache.h:36, 46` | 是否回放 |
| `r.PSOPrecache.*` | `PSOPrecache.cpp:17-73` | 运行期预建开关 |
| `r.ShaderCodeLibrary.PreloadShaderMaps`（默认 **1**） | `ShaderCodeLibrary.cpp:112-118, 4389-4392` | 加载期预读 |
| `r.CreateShadersOnLoad` | `ShaderCodeArchive.cpp:113-117` | 加载即建对象 |

**边界（必须写进设计文档）**：UE 保证的是"**无 shader 编译**"，不是"**零管线创建**"。PSO 只能靠"录制过的集合"减免；未录到的组合首帧仍走真实创建（`PipelineFileCache.cpp:3657` 的 `CacheGraphicsPSO` 就是给未命中打点用的）。想"零建管线"必须自己做到"内容集全覆盖 + 回放完成后再开门 + 掩码精确"，UE 只给前两个轮子。

### 6.6 组合爆炸与规模

| 风险 | 数据 | 证据 |
|---|---|---|
| 单类型 permutation 过多 | 作者自认 >300 就是"probably more than it needs"，但检查被注释掉 | `ShaderCompiler.cpp:4948-4954` |
| VF 组合数日志被 `#if 0` | 连统计都不敢开 | `MeshMaterialShader.cpp:238-244` |
| `PermutationCount` 乘法溢出 | 裸 int32，无保护；4~6 个 bool 轴即上千 | `ShaderPermutation.h:379` |
| VF 不计入 `PermutationCount` | 组合数无法静态表达，必须双层循环 | `MaterialShader.cpp:3041-3056` |
| 全排列扫描成本 | 每个材质 × 每类型 × 每 id × 每 VF | `MaterialShader.cpp:2997-3098` |

【建议】Maho 在 cook 工具里**必须**打印"合法组合数 / 全组合数 / 每个轴的单轴贡献"，并设硬上限（超过即失败）。这是 UE 想做而做不到的（存量超标只能注释）。

### 6.7 维护性债（照搬即继承）

| 债 | 证据 | 后果 |
|---|---|---|
| 1180 行手写 key 流，且出现缩进/花括号层级错乱 | `Shader.cpp:1692-2871`（注释 `:1727-1728`，事故 `:1748-1752`） | 每加一个 cvar 就要来加一行 → 注册表腐化 |
| 6 个同构 `IMPLEMENT_SHADER_TYPE*` 宏，源码自带 `// todo: this should replace ...` | `Shader.h:1755-1864`（todo `:1823`） | 改一个 vtable 签名要同步 3 份参数列表 |
| 12 个裸函数指针 vtable | `Shader.h:1570-1581` | 加一个钩子改 5 处，编译器不帮你找全 |
| 三套语义重叠的谓词 | `ShouldCompilePermutation` / `ShouldPrecachePermutation`（`Shader.h:824-829`）/ `ShouldCompileVertexFactoryPermutation`（`MeshMaterialShader.cpp:192`） | 作者写两遍同样条件，否则运行期 `ensureMsgf` 抱怨（`GlobalShader.h:200-202`） |
| 正在收拢的 API | `GetIntegerValue` / `ContainsDefinition` 已 deprecated，注释："no longer allowed outside of the core shader system"（`ShaderCore.h:602-610`） | "define 不是公共查询接口"这一课是后来才补的 |
| 文档腐化 | `GetNumShaders()` 恒返回 0（`Shader.h:1517-1521`）；banner 过期（`ShaderPermutation.h:3-5`，`Shader.h:1255-1260`） | 读注释会被误导 |
| C++11 遗留的双类 + 拼写错误 | `TShaderPermutationDomainSpetialization`（`ShaderPermutation.h:303-306`），`bool` 模板参数分发（`:400, 408, 422`） | 纯语言限制的产物，C++20 不需要 |

### 6.8 边界条件清单（可直接变成断言）

| # | 条件 | UE 是否检查 | 证据 | Maho 应做 |
|---|---|---|---|---|
| B1 | `id ∈ [0, PermutationCount)` | 是（checkf） | `ShaderPermutation.h:392` | 同 |
| B2 | `PermutationCount` 不溢出 | **否** | `:379` | 编译期检查 |
| B3 | domain 不得为空 | 是 | `:454` | 同 |
| B4 | bool 轴 id ∈ {0,1} | 是 | `:76` | 用枚举，天然排除 |
| B5 | int 轴 id ∈ [0, count) | 是 | `:106, 119` | 同 |
| B6 | sparse 值必须命中表 | 是（checkf(false)） | `:144, 151` | 同 |
| B7 | 同一 id 两次构造的 EMH 必须相同 | **否**（无断言） | `ShaderCore.cpp:1117-1128` | 用排序消除该自由度 |
| B8 | 每个轴至少被一个合法组合使用 | **否** | — | 构建期覆盖矩阵 |
| B9 | 每个 bit 有对应轴、每个轴有对应 bit | **否** | — | `static_assert` 双射 |
| B10 | `.shk` 写出顺序确定 | **否**（TSet 直出） | `PipelineCacheUtilities.cpp:420` | 显式排序 |
| B11 | 每种 shader 类型都有裁决器 | 部分（模板实例化只保证 domain 存在） | `Shader.h:1766` | 表 + `static_assert` 非空 |
| B12 | 合法集非空（否则该材质必然缺 shader） | 否 | — | cook 期失败 |

---

## 7. 对 Maho 的落地裁剪建议

### 7.1 判据锚点（Maho 现状，全部可验证）

| 事实 | 证据 |
|---|---|
| 现有 **14 个裸位** `KDrawVariant*`，是 bitmask 不是轴表 | `Plugins/GPUDriven/Private/GPUDrivenInternal.h:173-295` |
| 位之间**不是正交向量空间**：VSM 位与 CSM 位会被同一段代码一起读（VSM 用 CSM 位决定采样），二者独立置位 | `GPUDrivenModule.cpp:350-376, 6993, 7254` |
| 三个 blend 位（512/1024/2048）本就是一个 4 值轴 | `GPUDrivenInternal.h:240-271` |
| RHI 侧 PSO 录制**已落地**（不是设计） | `Plugins/RHI/Public/RHI/IRHI.h:2005, 1079, 1089, 2107-2126` |
| PSO key 集合的输出语义已定：`loaded ∪ recorded`，**ASCENDING**，逐字节一致是排序的性质 | `IRHI.h:2116-2126` |
| 材质 shader 的 key 已"哈希发射后源码"而非只哈希置换 | `Plugins/Material/Private/MaterialModule.cpp:97-108` |
| 三产物已定：`ShaderLibrary.bin` / `ShaderVariant.manifest` / `PipelineCache.bin` | `docs/MAHO_OFFLINE_SHADER_AND_PSO_PIPELINE_PLAN.md:23-27` |
| 缺失：`ResolveShaderVariant` / `FVariantAxes` / 轴表 / cook 工具 | 全库检索无匹配 |

【事实】现有 14 个位：`LinearOutput(1)` `CsmShadow(2)` `StandardDepth(4)` `DepthBias(8)` `Environment(16)` `ClusteredLights(32)` `FroxelLightGrid(64)` `SurfaceCacheGi(128)` `VirtualShadowMap(256)` `AlphaBlend(512)` `AdditiveBlend(1024)` `PremultipliedBlend(2048)` `IndirectLighting(4096)` `VoxelSdfAo(8192)`（`GPUDrivenInternal.h:173-295`）。

【建议】**14 位 ≠ 14 轴**。至少三处要收缩：
- blend 三位 → 一个 4 值轴 `Blend{Opaque, Alpha, Additive, Premul}`；
- `StandardDepth` → 一个 2 值轴 `DepthConvention{ReverseZ, Standard}`（当前默认 reverse-Z 是隐式的，没有位）；
- `CsmShadow` + `VirtualShadowMap` **暂不能**合成一个轴：两者会被同一段代码一起读（`GPUDrivenModule.cpp:352`，VSM 用 CSM 位决定采样），且各自独立置位（`:6993, :7254`）。所以要么是"两轴 + 显式合法集"，要么是"三值轴 `{None,CSM,VSM}`"——**取决于"两位同时置"是否可达，必须先静态验证**（§8.1）。裁决器就是把这件事说清楚的地方，而不是靠 bitmask 的巧合。

粗算：14 位 → 11~12 轴；全组合约 **1.6 万（ShadingPath 作两轴）~ 2.4 万（作三值轴）**，合法组合预计收敛到 1~2k 量级（需 cook 期实测打印，作为 F4 验收）。

### 7.2 必须照搬的约束（语义红线，改了就是设计错误）

| # | 约束 | UE 出处 | Maho 落点 | 违反后果 |
|---|---|---|---|---|
| C1 | **合法性只有一个判定函数**，且只在类型级 | `Shader.cpp:460-463` | `ResolveShaderVariant`（每 `EShaderKind` 一个实现） | 两份判定必然漂移 → cook 与运行期不一致 |
| C2 | **非法 = 不生成 + 不报错 + 记录原因** | `GlobalShader.cpp:404-411` | `bLegal=false` + `Reason` 字符串进 manifest | 若报错则任何"预留轴"都无法上线；若无原因则无法诊断 |
| C3 | **defines 必须由同一函数产出，且排序** | `ShaderCore.cpp:1117-1128`（UE 是插入序，Maho 改排序） | `FVariantResolution.Defines` 排序后返回 | 不排序 → 同集合不同 key → 缓存命中率崩 |
| C4 | **key 必须含"内容"而不只是"轴编号"** | `_EMH_` 的存在本身（`ShaderCompilerEditor.cpp:187-207`） | `ProgramKey = Hash(source + sorted defines + stage + platform + toolchain)` | 只哈希轴 → 改 emitter 不改 key → 用旧 SPIR-V（Maho 已踩过，见 `MaterialModule.cpp:87-93` 注释） |
| C5 | **库身份 = 内容寻址，不是名字/版本** | `ShaderResource.cpp:232-243` | `ShaderLibrary.bin` 的 map 级 key | 改内容不换 key → 静默跑旧字节码 |
| C6 | **索引不落盘，加载重建** | `ShaderCodeArchive.cpp:631-651` | 同上 | 文件里带偏移 → 任何重排/压缩都破坏 |
| C7 | **写出顺序必须显式确定** | `ShaderCodeLibrary.cpp:2391-2520`【本树补丁】；反例 `PipelineCacheUtilities.cpp:420` | manifest / library / PSOKeySet 三处都排序后写 | 逐字节可复现只在同插入序成立 |
| C8 | **ship 下 miss = FATAL** | `ShaderCodeLibrary.cpp:1424, 4346` | `AcquireProgram` / `AcquirePipeline` | 静默卡帧，缺陷延后到玩家 |
| C9 | **平台/工具链版本进 key** | `ShaderCompilerEditor.cpp:180-181` | shaderc + SPIRV-Tools 版本号 | 换工具链不失效 → 旧 SPIR-V 继续用 |
| C10 | **"产物类别"不能当轴** | `EShaderPermutationFlags` 语义（`ShaderPermutation.h:17-24`） | Maho 无此概念，若将来要 dev/ship 分叉，用同一机制而不是塞轴 | 轴空间被非轴维度污染 |

### 7.3 可简化但不可改变语义的部分

| # | UE 做法 | Maho 简化 | 必须保留的语义 | 如何证明没变 |
|---|---|---|---|---|
| S1 | `TShaderPermutationDomain` 模板递归 + `bool` 分发特化（`ShaderPermutation.h:303-422`） | `constexpr` 轴描述数组 + 循环 | 轴数/取值数/define 名/编解码双射 | 单测：全组合 encode→decode 回原值 |
| S2 | BLAKE3 增量哈希 + 注入式 Hasher（`ShaderCore.cpp:1051`） | Maho 现有 `FMaterialHasher` / `Hash128` | "同一 define 集合必同 hash、跨平台稳定" | 黄金 key 表（§8.3 G7） |
| S3 | `FName` / `FCompactFullName` 压缩（`ShaderCodeLibrary.h:94-117`） | `std::string_view` + 索引表 | 名字只用于诊断，不参与身份 | 删掉名字后 key 不变 |
| S4 | 6 个 `IMPLEMENT_*` 宏 + 12 函数指针 vtable | 一张 `constexpr` 表 + 函数指针数组 | 每种 kind 恰好一个裁决器 | `static_assert` 表长 == kind 数 |
| S5 | 预读段 ≤1024B 合并 | 顺序布局（不合并） | 文件偏移确定、无空洞 | 两次 cook 字节一致 |
| S6 | PSO 分批自适应（`ShaderPipelineCache.cpp:1940-1955`） | 固定批量 + 时间预算（不自适应） | 每帧预算可控、可暂停/恢复 | 首帧耗时与 miss 计数 |
| S7 | 11 字段 stable key（`ShaderCodeLibrary.h:120-174`） | 4 字段：`kind + materialPath + axes + frequency` | 构建无关（不含字节码 hash） | 改编译器后 key 不变、旧 PSO 仍可匹配 |
| S8 | `GameUsageMask` 5 桶位段（`ShaderPipelineCache.cpp:2079`） | 显式 `FVariantMask{quality, pass}` 结构 | 子集筛选语义 | 掩码测试 |
| S9 | 三层 DDC（全局/材质/job） | 一层（Maho 已有 `MakeStageDdcKey`） | key 覆盖"发射后源码"，不只置换 | 改 emitter 必 miss |

### 7.4 禁止照搬的 UE 历史包袱

| # | 包袱 | 出处 | 为什么是负债 |
|---|---|---|---|
| X1 | 1180 行手写 key 拼接流 | `Shader.cpp:1692-2871` | 每加 cvar 加一行，必然腐化；应改为"声明式 key part 清单 + 统一遍历" |
| X2 | 全局 cvar 白名单进 key（`ShaderMapAppendKey` 式） | `Shader.cpp:1696-1725` | 任何 cvar 改动全量失效；应改为"本 shader 显式声明依赖的 cvar" |
| X3 | 6 个同构宏 + 12 函数指针 vtable | `Shader.h:1570-1581, 1755-1864` | 改签名要人工同步 5 处 |
| X4 | `bool` 模板分发 + `Spetialization` 拼写 | `ShaderPermutation.h:303-422` | 纯 C++11 限制的化石 |
| X5 | `TShaderPermutationSparseInt` 递归线性搜索 | `ShaderPermutation.h:126-196` | O(N) 且非法值靠 `checkf(false)` 兜 |
| X6 | ChunkId / pak 挂载 / `FNamedShaderLibrary` 栈 / IoStore 变体 | `ShaderCodeArchive.h:649`；`ShaderCodeLibrary.cpp:1954-1977, 3533` | Maho 用 `.mpak` + 单挂载点，整套"chunk 号进文件名 / chunk 内再建 archive"无用 |
| X7 | 多 CookWorker / CookDirector 的 `CopyToCompactBinaryAndClear` 协议 | `ShaderCodeLibrary.h:317-320`；`ShaderCodeLibrary.cpp:3798-3878` | 单进程 cook 不需要跨进程搬库 |
| X8 | 平台原生 shader 归档（`PackageNativeShaderLibrary`） | `ShaderCodeLibrary.cpp:2649-2674, 4081-4095` | 只有 Metal 类平台需要；Maho 的 SPIR-V 就是终态 |
| X9 | `IShaderFormat` / `ShaderFormatToLegacyShaderPlatform` 格式矩阵 | `ShaderCodeLibrary.cpp:3712-3718, 4621-3772` | 单平台单格式，这层抽象纯开销 |
| X10 | ODSC-only flag / `HasEditorOnlyData` 双产物 | `ShaderPermutation.h:17-24` | Maho 无编辑器内按需编译，无 editor-only 数据 |
| X11 | `FShaderCompilerEnvironment::GetIntegerValue` 式"define 查询接口" | `ShaderCore.h:602-610`（已 deprecated） | define 是写侧概念，读侧查询会诱导第二套真相 |
| X12 | 巨型 `FShaderType::ShouldPrecachePermutation` 与 `ShouldCompilePermutation` 并列 | `Shader.h:824-829` | 两个几乎同构的谓词，作者必须写两遍 |

### 7.5 三个"UE 没做好、Maho 应该直接做对"的点

1. **`.shk` 不排序**（`PipelineCacheUtilities.cpp:420-461`）→ Maho 三产物全部显式排序写出，并把"两次产出字节一致"做成 Sandbox 单测。
2. **PSO 无法离线枚举**（`ShaderPipelineCache.h:58` 自述）→ Maho 若承诺"零建管线"，必须补 UE 缺的那一环：由 `ResolveShaderVariant` 的合法集 **× 状态组合**正向生成 PSO 需求，再用录制集合做校验。否则"这次没跑到"的 PSO 永远进不了缓存。
3. **`Incomplete material` 只在 dev 可见**（`MaterialShader.cpp:3136-3192`）→ Maho 在 ship 下也要给**带 key 的** ERROR/FATAL，并让 miss 计数进 Sandbox 断言。

### 7.6 与现有 plan 的差异（需要修正的四处）

| # | 现有 plan 说法 | 侦察事实 | 修正建议 |
|---|---|---|---|
| D1 | `Defines` 排序后参与 key（`MAHO_OFFLINE_...:79-80`） | UE 是**插入序**参与 EMH，且顺序敏感（`ShaderCore.cpp:1117-1128`） | **保留排序**（这是 Maho 的改进），但要在报告/注释里写明"这是刻意偏离 UE"，避免后来者"对齐 UE"改回去 |
| D2 | `bLegal=false` 不编不报错（`:79`） | UE 确认（`GlobalShader.cpp:404-411`），但代价是无诊断（`MaterialShader.cpp:3144` 是唯一窗口） | 加 `Reason` 字段写进 manifest；cook 结束打印"非法组合 Top N 原因" |
| D3 | F4 验收"新增轴不更新裁决器就编译失败"（`MAHO_RENDERING_...:151`） | UE **做不到**这一点（轴加了但没人读只会产生死 permutation，因为 define 自动生成） | 必须靠 §8.3 的 G4（`kAxesConsumed` 掩码）+ G5（覆盖矩阵）实现，不能假设"用模板就会自动失败" |
| D4 | 14 个裸位 → 轴表（`:145`） | 位之间不正交，blend 三位是一个轴，VSM/CSM 两位互相引用（`GPUDrivenModule.cpp:352`） | 轴数不是 14；先做"位→轴"映射表并验证双射，见 §8.1 |

---

## 8. 对 Maho F4（轴 + 裁决器）的具体设计启示

### 8.1 轴表如何声明

**核心原则：轴表是唯一真源；计数、位映射、define 名、合法取值全部从它派生，任何地方不得硬编码第二份。**

```cpp
// 轴的身份：强类型枚举，不用裸 int
enum class EAxis : std::uint8_t {
    OutputSpace, ShadingPath, DepthConvention, DepthBias, Environment,
    ClusteredLights, FroxelGrid, SurfaceCacheGi,
    Blend, IndirectLighting, VoxelSdfAo, VertexAttribs,
    Count
};

// 取值：每轴一个强类型枚举，显式给值（不用隐式 0..N-1）
enum class EBlend : std::uint8_t { Opaque = 0, Alpha, Additive, Premul, Count };

// 轴描述：constexpr 表，一行一轴
struct FAxisDesc {
    EAxis        Id;
    const char*  Name;          // "Blend"，只用于诊断
    const char*  DefinePrefix;  // "GD_BLEND"，define 名的唯一来源
    std::uint32_t Count;        // 取值数，必须 == 对应枚举的 Count
    // 逐取值映射到旧 KDrawVariant* 位：0 = 该取值无对应位（"无位"也是一个取值）
    std::span<const std::uint32_t> LegacyBitForValue;
    bool         bInterface;    // 是否是"接口维度"（见下）
};
inline constexpr FAxisDesc kAxes[] = { /* ... */ };
```

**六条硬约束**：

1. **一轴一枚举，不用裸 int**。理由：UE 的 `TShaderPermutationInt` 允许任意起点（`ShaderPermutation.h:83-122`），结果 HLSL 里看到的值与 id 不同（`ToDefineValue` 返回 `valueId + TFirstValue`），这是"id 与值两套数"的隐患。Maho 的轴值就是 define 值，两者同一。
2. **`Count` 必须由枚举派生**，不允许 `kAxes[i].Count = 4` 与 `EBlend::Count` 各写一遍：
   `static_assert(kAxes[AxisIndex(EBlend)].Count == uint32_t(EBlend::Count));`
   UE 的 `SHADER_PERMUTATION_ENUM_CLASS` 用 `static_cast<int32>(MAX)` 当 count，但**没有**校验枚举连续（`ShaderPermutation.h:521-522`）——Maho 必须补 `static_assert`：`EBlend::Opaque==0 && ... && EBlend::Count==4`。
3. **接口维度要显式标记**。Maho 没有 UE 的 `#include` 注入机制（`VertexFactory.h:458-470`），顶点的接口差异只能用 define 表达（`GD_VERTEX_ATTRIBS` 之类）。这类轴与"行为轴"的差别是：它改变的是**接口契约**（属性布局/UB 布局），不是代码路径。标记 `bInterface` 让 cook 能单独校验"接口维度 × 顶点布局"的合法性，而不是和 11 个行为轴混在一个笛卡尔积里。
4. **多值轴不占位**。`Blend` 一个新轴替掉 3 个旧位；`LegacyBitForValue` 允许一个轴对应多个位（甚至非连续位，如 `ShadingPath{None=0, CSM=2, VSM=256}`）。**不允许**为了兼容旧位而把 4 值轴硬拆成 2 个 bool 位——那会让"互斥"这个语义永久丢失。
5. **计数乘积必须带溢出检查**：
   ```cpp
   constexpr std::uint32_t MulOrZero(std::uint32_t a, std::uint32_t b) {
       return (a != 0 && b > 0xFFFFFFFFu / a) ? 0u : a * b;   // 0 = 溢出哨兵
   }
   static_assert(MulOrZero(TotalCount, NewAxisCount) != 0, "axis product overflows uint32");
   ```
   UE 此处无保护（`ShaderPermutation.h:379`）。
6. **旧位映射必须"全覆盖且不重复"**：
   ```cpp
   static_assert(NoOrphanBit(kAxes));    // 14 个 KDrawVariant* 位每个都出现在某轴的 LegacyBitForValue 里
   static_assert(NoReusedBit(kAxes));    // 同一个位不得出现在两个轴/两个取值上
   ```
   `GPUDrivenInternal.h:173-295` 的 14 个位必须全部被覆盖，否则编译失败。注意**不要**写"一位一轴"的断言——`Blend` 一个轴就吃 3 个位。

**轴表落地后的形态**（建议）：

| 轴 | 取值 | 旧位 | 类别 |
|---|---|---|---|
| `OutputSpace` | HDR / LDR | 1 | 行为 |
| `ShadingPath` | None / CSM / VSM（三值 vs 两轴**待验证**） | 2, 256 | 行为（两位互相引用，见 §7.1 与下方说明） |
| `DepthConvention` | ReverseZ / Standard | 4 | 行为（`Standard` 位，`ReverseZ` 为 0） |
| `DepthBias` | Off / On | 8 | 行为 |
| `Environment` | Off / On | 16 | 行为 |
| `ClusteredLights` | Off / On | 32 | 行为 |
| `FroxelGrid` | Off / On | 64 | 行为 |
| `SurfaceCacheGi` | Off / On | 128 | 行为 |
| `IndirectLighting` | Off / On | 4096 | 行为（与 `SurfaceCacheGi` 有依赖，裁决器表达） |
| `VoxelSdfAo` | Off / On | 8192 | 行为（依赖 `IndirectLighting`） |
| `Blend` | Opaque / Alpha / Additive / Premul | 512, 1024, 2048 | 行为 |
| `VertexAttribs` | pos / pos+n / pos+tn / pos+tn+c | 无（新增） | **接口** |

【建议】`ShadingPath` 用一个多值轴（VSM/CSM）而不是两个 bool：因为"两者同时为假"（无阴影）也是一个合法取值，应该是 `ShadingPath{None, CSM, VSM}` 三值。这比 14 位里的"两位都不置"隐式表达清楚得多。但注意 `GPUDrivenModule.cpp:350-376` 的现有代码把两位当独立输入读——抽取时必须**先验证**"两位同时置位"是否可达；若不可达则三值轴成立，若可达则保持两轴 + 显式合法集。**这条必须在 F4 第一步用静态分析确认，不能拍。**

### 8.2 裁决器返回什么

```cpp
enum class EVariantLegality : std::uint8_t {
    Legal,              // 可编译
    IllegalByDesign,    // 设计上不成立（如 LDR + VSM）
    IllegalOnPlatform,  // 平台能力不足（如无 VRS）
    IllegalContent,     // 内容侧缺数据（如无顶点法线却要 tn 布局）
};

struct FShaderDefine { std::string_view Name, Value; };

struct FVariantResolution {
    EVariantLegality           Legality;
    std::span<const FShaderDefine> Defines;  // 已排序；Legality != Legal 时为空
    const char*                Reason;       // 静态字符串，进 manifest
};
```

**五条契约**：

1. **纯函数**：输入只有 `(EShaderKind, FVariantAxes, EPlatform)`。禁止读 cvar、全局状态、时间、文件。→ 这是 UE `ModifyCompilationEnvironment` 的隐性要求（`_EMH_` 顺序敏感迫使它必须确定，`ShaderCore.cpp:1117-1128`），Maho 把它显式化。
2. **合法性分类而不是 bool**：UE 只有 `bool`（`Shader.cpp:460-463`），导致"为什么非法"完全丢失（§6.1）。四分类让 cook 能生成有意义的矩阵报告，也让"平台能力"与"设计选择"在日志里可区分。
3. **`Defines` 排序且指向静态存储**：不在热路径分配；排序是 key 稳定性的前提（UE 的插入序敏感是反面教材）。
4. **`Reason` 必填**（非空，即使是 Legal 也可以写空串）：这是把"静默"变成"可审计"的最小成本。UE 完全没有这个通道。
5. **非法时 `Defines` 为空**：禁止"非法但也给 define"——那会让调用方有机会误用（UE 里 `ShouldCompilePermutation=false` 与 `ModifyCompilationEnvironment` 无强制关联，理论上可以给非法组合生成 define，只是没人编它）。

**反例（不要这样写）**：
```cpp
// 错：一个函数又判合法性又改全局状态
bool Resolve(EShaderKind k, const FVariantAxes& a) {
    g_LastDefines.clear();                  // 全局可变状态 → 并发不安全
    if (ReadCVar("r.Foo")) { ... }          // 读 cvar → 不可复现
    return a.blend != EBlend::Premul;       // 无原因、无 define
}
```

### 8.3 构建期门禁 G1–G8

| # | 门禁 | 断言什么 | 实现手段 | 失败文案 | 对应 UE 缺口 |
|---|---|---|---|---|---|
| G1 | 轴↔位双射 | 14 个 `KDrawVariant*` 位每个恰好被一个轴覆盖；没有轴映射到两个位 | `constexpr` 函数 + `static_assert` | `axis/bit mapping is not a bijection` | 无（UE 无此概念） |
| G2 | 轴表完备 | `kAxes` 长度 == `EAxis::Count`；每个 `EAxis` 都出现在表里 | `static_assert(std::size(kAxes) == size_t(EAxis::Count))` + 索引查表 | `axis table missing entry` | M3 的同类手法（`Shader.h:1611`） |
| G3 | 每种 kind 有裁决器 | `kResolvers[EShaderKind::Count]` 全非空 | `static_assert(std::size(kResolvers) == size_t(EShaderKind::Count))` + 启动期 `check` | `shader kind has no variant resolver` | M1 的弱化版（UE 只保证 domain 存在） |
| G4 | **轴被读** | 每个 `EShaderKind` 声明 `kAxesConsumed` 掩码，必须 == 全轴掩码，或在例外表里显式列出并注明理由 | `static_assert(kAxesConsumed[k] == kAllAxesMask)`（`constexpr` 表） | `resolver <K> ignores axis <A>` | **G-a 的正面补齐（UE 没有）** |
| G5 | 覆盖矩阵 | 全组合枚举后：合法数 > 0；每个轴的每个取值至少出现在一个合法组合里；非法组合必须落入某个已声明原因 | cook 工具 `--verify-coverage`（运行期，非编译期） | `axis <A> value <V> is dead` / `combination has no verdict` | **G-c/G-d 的补齐** |
| G6 | 确定性 | 同一输入调用两次，`Defines` 字节相同且有序 | 单测（debug 下每次 cook 也跑一遍） | `resolver is not deterministic` | **B7 的补齐** |
| G7 | 黄金 key | 一张 checked-in 的 `(axes → ProgramKey)` 表，任何 hash/排序/define 改动导致不匹配即失败 | 单测 + 生成脚本 | `program key drifted for <axes>` | M5 的更强替代（可回归） |
| G8 | 组合上限 | 合法组合数 ≤ 配置上限（如 4096） | cook 工具 | `too many legal variants: N` | UE 想加又注释掉的 300 检查（`ShaderCompiler.cpp:4948-4954`） |

**G4 是最关键的一条**，因为它是 UE 结构性缺失、而 Maho 架构必然需要的那道门：

- UE 不需要它，因为 domain 每维**自动**产生 define（`ShaderPermutation.h:310-321`），"轴加了没人读"只会浪费，不会错。
- Maho 的裁决器**不自动产生 define**——define 由人写在 resolver 里。所以"加了轴但 resolver 没读"会得到**语义错误**（所有取值共用旧 define），而不是浪费。
- 因此 Maho 必须用 `kAxesConsumed` 把"读了"变成可断言的事实。写法：

```cpp
inline constexpr std::uint64_t AxisBit(EAxis a) { return 1ull << uint32_t(a); }

// 每个 kind 声明它消费的轴；漏一个就编译失败
inline constexpr std::uint64_t kAllAxesMask = /* 由 kAxes 折叠生成 */;
inline constexpr std::uint64_t kAxesConsumed[] = { /* 每 kind 一行 */ };
static_assert(kAxesConsumed[uint32_t(EShaderKind::Composite)] == kAllAxesMask,
              "Composite resolver must consume every axis");
```

【建议】例外表（允许某 kind 只消费部分轴，如纯 depth-only 变体不需要 `Blend`）必须**显式列出**并附一行注释说明为什么；不允许"默认全消费"这种空话。

### 8.4 key 与 cook 枚举如何共用同一实现

**问题**：UE 的两条路径（轴→id→key，轴→defines→代码）可以漂移，靠 `_EMH_` 兜。Maho 要**结构上不可能漂移**。

**方案：一个函数，两个消费者，key 从输出派生。**

```
┌ ResolveShaderVariant(kind, axes, platform) → {Legality, Defines(sorted), Reason}
│
├─ cook 枚举 EnumerateAll()
│    for kind × 全轴组合
│      r = Resolve(...)
│      if r.Legal: 编译 + 写 ShaderLibrary.bin + 写 manifest
│
├─ 运行期查询
│    axes = 当前视图推导
│    r = Resolve(...)
│    if !r.Legal: 计数 + ERROR（ship 下 FATAL）
│
└─ 两者都汇到同一个 key 函数
     ProgramKey = Hash(stage ‖ platform ‖ shaderModel ‖ toolchainVersion
                       ‖ sourceParts（.glsl 全文 / emitter 输出）
                       ‖ sorted Defines（Name,Value 逐条））
```

**为什么这样不会漂移**：key 的输入里**没有轴**，只有 defines 与源码。轴只通过 resolver 影响 defines。"轴变了但 key 没变"在数学上不可能，除非 resolver 对该轴是常量函数——而那正是 G4 要禁止的。

**与 UE 的对比**：

| | UE | Maho |
|---|---|---|
| 轴→key | 直接写 `PermutationId`（`ShaderCore.cpp:3529-3534`） | 不写轴，只写 defines |
| 轴→defines | 另一次推导（`Shader.cpp:478-544`） | 同一次推导 |
| 一致性 | 靠 `_EMH_` 后置兜底 | 结构性成立 |
| 代价 | key 短、可读 | key 长（defines 全文）、但可内容寻址 |
| 诊断 | `PermutationId` + `GetPermutationIdString`（`Shader.cpp:562-572`） | 轴元组 + defines + `ProgramKey`，信息更全 |

**两个消费者必须共用同一份枚举代码**（不是两份相似代码）：

```cpp
// 唯一枚举入口；cook 与运行期自检都调它
template <typename Fn>
void EnumerateVariants(EShaderKind Kind, EPlatform Platform, Fn&& OnCandidate);
// OnCandidate(const FVariantAxes&, const FVariantResolution&)
```

- cook：`EnumerateVariants` → 合法者编译 → 写 `ShaderLibrary.bin` + `ShaderVariant.manifest`（每行：`ProgramKey, kind, 轴元组, defines, sourceHash, platform`，按 `ProgramKey` 排序）。
- 运行期：**不枚举**，只对当前组合调一次 `Resolve` + 一次 `ProgramKey`。
- 调试：`--dump-variants` 走同一个 `EnumerateVariants`，输出与 manifest 同格式 → 可直接 diff。

【建议】"cook 与运行期共用"的判据不是"代码看起来一样"，而是**一个可执行的等价性测试**：对同一组 `(kind, axes, platform)`，cook 侧记录的 `ProgramKey` 与运行期算出的必须逐字节相同。把它做成 Sandbox 单测（枚举 100 个随机合法组合），比任何 code review 都可靠。

**manifest 的格式建议**（可复现 + 可对账）：

```
# 按 ProgramKey 升序，ASCII，无时间戳，无主机名
<32 hex> <kind> <axis0=v> <axis1=v> ... <define>=<value> ... <sourceHash16> <platform>
```
- 不含绝对路径（R11）。
- 不含时间/主机/用户名（否则每次 cook 都不同）。
- 与 golden key 测试共用同一份生成器。

### 8.5 落地顺序与验收判据（对齐 F3/F4/F7）

| 步 | 内容 | 前置 | 验收（可执行） |
|---|---|---|---|
| F4-a | 轴表 + 位映射 + G1/G2/G3 门禁 | 无 | 构建 0/0；`static_assert` 全绿；旧位与轴双射由单测证 |
| F4-b | `FVariantAxes` + `ResolveShaderVariant` 抽取（行为不变） | F4-a | 画面逐字节不变（PSNR ≥ 55 dB 对 release）；宏序列 diff 为空 |
| F4-c | 运行期切到 resolver（装配函数只读 `Defines`） | F4-b | Sandbox 全绿；`CompileGlslStageToSpirv` 调用点不增 |
| F4-d | G4/G6/G7 门禁 | F4-c | 故意删一个轴的读 → 编译失败；改一个 define 常量 → 黄金 key 失败 |
| F4-e | `EnumerateVariants` + 覆盖矩阵 + G5/G8 | F3（key 收口） | 打印合法/非法组合数；每轴取值均被覆盖；超上限即失败 |
| F4-f | cook 写 manifest + 运行期对账 | F7（cook 工具） | 两次 cook manifest 字节一致；故意删一条 → ship 启动失败 |

【建议】F4-e 的"合法/非法组合数"必须打进构建日志。UE 的教训是"组合爆炸只能靠人肉"（`ShaderCompiler.cpp:4948-4954`），Maho 要在第一天就把它变成可见数字。

### 8.6 需要 review 的决策点

| # | 决策 | 选项 | 我的建议 | 依据 |
|---|---|---|---|---|
| 1 | `ShadingPath` 是一个三值轴还是两个 bool | ① 两轴（现状位）② 三值轴 `{None,CSM,VSM}` | **②，但先验证"两位同时置"不可达** | `GPUDrivenModule.cpp:350-376` 显示两位被一起读；需要静态确认可达性 |
| 2 | key 是否包含 defines | ① 只含轴编号（UE 式）② 含 sorted defines（内容寻址） | **②** | C4；`MaterialModule.cpp:87-93` 的注释已经记录过 UE 式的代价 |
| 3 | 非法组合的原因是否进 manifest | ① 只记 legal ② 两侧都记 | **②** | §6.1 的五级暴露链证明 UE 的"静默"是缺陷来源 |
| 4 | 覆盖矩阵是编译期还是 cook 期 | ① 编译期（`constexpr` 全枚举）② cook 期运行时 | **②**（组合数 1~2k，编译期会拖慢构建；但 G1–G4 仍留在编译期） | 编译期只做"结构性"断言，运行期做"组合级"统计 |
| 5 | 是否保留 `KDrawVariant*` 位作为内部快路径 | ① 删 ② 保留为 `EncodeAxes()` 的输出 | **②**，但只在 RHI 边界用，不参与 key | `IRHI.h:2116-2126` 的 PSO key 已是 bit 语义，改动面太大 |
| 6 | `Reason` 用枚举还是字符串 | ① 枚举（可统计）② 静态字符串（可读） | **②**（字符串字面量无分配），统计靠前缀约定 | 简单优先 |

---

## 附录 A：符号速查（UE → 职责 → 出处）

| 符号 | 职责 | 出处 |
|---|---|---|
| `FShaderPermutationParameters` | 裁决输入（3 字段） | `ShaderPermutation.h:26-44` |
| `EShaderPermutationFlags` | 产物类别（2 位） | `ShaderPermutation.h:17-24` |
| `TShaderPermutationDomain` | 轴容器 + 编解码 + define 注入 | `ShaderPermutation.h:364-463` |
| `FShaderPermutationBool` / `TShaderPermutationInt` / `TShaderPermutationSparseInt` | 三种轴原语 | `ShaderPermutation.h:47-196` |
| `SHADER_PERMUTATION_*` 宏（5 个） | 作者声明入口 | `ShaderPermutation.h:471-522` |
| `FShaderType` | 注册 + vtable + 计数 | `Shader.h:1570-1581, 1766` |
| `SHADER_DECLARE_EDITOR_VTABLE` | 自动 domain define 注入 | `Shader.h:1669-1680` |
| `ShouldCompilePermutation` | 存在性裁决（唯一） | `Shader.cpp:460-463` |
| `ModifyCompilationEnvironment` | 生成 defines | `Shader.cpp:478-544` |
| `ValidateCompiledResult` | 产物合法性 | `Shader.cpp:546-549` |
| `FShaderCompilerEnvironment` | 编译环境（含哈希模式） | `ShaderCore.h:568`；`ShaderCore.cpp:1051, 1117-1128` |
| `FShaderCompilerDefinitions` | 插入序数组 + 哈希索引 | `ShaderCompilerDefinitions.h:465-470` |
| `AppendShaderDependencies` | key 字节表 | `ShaderCore.cpp:3501-3643` |
| `_EMH_` | 编译环境哈希 | `ShaderCompilerEditor.cpp:187-207`；`MaterialShader.cpp:283-319` |
| `FGlobalShaderMapId` | 全局 map 身份 | `GlobalShader.cpp:470-494` |
| `FMaterialShaderMapId` | 材质 map 身份 | `MaterialShared.h:1141-1168` |
| `FMaterialShaderMapLayout` | 合法集 + 指纹 | `MaterialShaderMapLayout.h:26-47` |
| `FShaderCompilingManager` | 编译调度 | `ShaderCompiler.h:875, 1211, 1225, 1271` |
| `FShaderCompileJobKey` | job 身份 | `ShaderCompilerJobTypes.h:305` |
| `FShaderMapResourceCode` | 字节码归集 + `ResourceHash` | `ShaderResource.cpp:232-303` |
| `FShaderMapBase::Serialize` | 唯一落盘入口 | `ShaderMap.cpp:338-366` |
| `FSerializedShaderArchive` | 库文件格式 | `ShaderCodeArchive.h:88-128` |
| `FShaderLibraryCooker` | 库构建（editor only） | `ShaderCodeLibrary.h:272`；`.cpp:4573-4910` |
| `FShaderCodeLibrary::LoadResource` | 运行期查询 | `ShaderCodeLibrary.cpp:4412-4418, 3638-3657` |
| `FPipelineCacheFileFormatPSO` | PSO 描述子 | `PipelineFileCache.h:105-233` |
| `FStableShaderKeyAndValue` | 构建无关 key | `ShaderCodeLibrary.h:120-174` |
| `FShaderPipelineCache` | PSO 回放 | `ShaderPipelineCache.h:58, 94-132` |
| `PSOPrecache` | 运行期 PSO 预建 | `PSOPrecache.h:29-53, 430` |
| `FVertexFactoryType` | 隐式轴（四重第二键） | `VertexFactory.h:331, 440, 445-475` |

## 附录 B：两份侦察的差异与勘误

| # | A 的说法 | B 的说法 | 处理 |
|---|---|---|---|
| 1 | `IsComplete` 在 `MaterialShader.cpp:3113-3165`，ODSC 剔除在 `:3122-3123` | 缺失告警在 `:3136-3149, 3144, 3160, 3182, 3186, 3208` | 不矛盾：同一函数的不同分支，本报告按"函数范围 + 具体行"分别引 |
| 2 | 材质 EMH 在 `MaterialShader.cpp:283-319`，VF 先于 shader 在 `:302-313` | 同 | 一致 |
| 3 | `ShaderMapAppendKeyString` 在 `Shader.cpp:1692-2871`（1180 行） | cook 期 `ShaderFormatVersion` 在 `ShaderCompilerEditor.cpp:181` | 不矛盾：一个是全局 cvar key，一个是平台段 |
| 4 | — | `SavePipelineCacheBytes` 在 `IRHI.h:2005` | plan 文档写的 `~L1058` 已过期（**文档漂移**，以侦察为准） |
| 5 | — | `.shk` 不排序（`PipelineCacheUtilities.cpp:420-461`） | 与 A 的"UE 只对不稳定集合排序"不矛盾：A 说的是 UB 列表，B 说的是 `.shk` 的 `TSet` |
| 6 | 确定性排序未提及 | 明确标为【本树补丁】（`ShaderCodeLibrary.cpp:2390-2520`） | **采用 B 的标注**：原版 UE 无此段 |
| 7 | `bVFShouldCache && bShaderShouldCache` 在 `MaterialShader.cpp:293-307` | 在 `:305-307` | 取范围 `293-307` |

## 附录 C：本报告未覆盖、需二次侦察的点

1. **分布式 cook**（XGE / UnrealBuildAccelerator / CookDirector）的 shader 任务切分与结果归集细节 —— 只读到 `CopyToCompactBinaryAndClear`（`ShaderCodeLibrary.cpp:3798-3878`）与并发闸门，未读调度器内部。
2. **`FShaderPipelineType` 的 domain 展开**：pipeline 级是否也走 `TShaderPermutationDomain`、`ShouldCompilePipeline` 的完整判定链（`GlobalShader.cpp:501-513`；`MeshMaterialShader.cpp:211-224`）只看到签名。
3. **shader debug info / editor-only data 的合并策略**：`ShaderResource.cpp:294-302` 只看到"只合并 editor-only 数据与 warning"，未看合并算法。
4. **`.ushaderbytecode` 的压缩**（Oodle / zlib）与解压时机 —— `ShaderCodeArchive.cpp:588` 之后未读。
5. **IoStore 变体**（`FIoStoreShaderCodeArchive`、`CreateIoStoreShaderCodeArchiveHeader`，`ShaderCodeArchive.h:649`）—— 与 Maho 无关，跳过。
6. **`ShouldPrecachePermutation` 的完整语义**（`Shader.h:824-829`）与 `EShaderPermutationPrecacheRequest` 的三态取值 —— 只看到它与 `ShouldCompilePermutation` 并列调用（`ShaderCompiler.cpp:4934-4946`）。
7. **Nanite / RayTracing 专用通道**：`GetRayTracingPayloadType`（`Shader.cpp:507-530`）只看到 key 序列化，未看 payload 类型体系。
8. **`FMaterialShaderMap::IsComplete` 的 pipeline 分支**（`MaterialShader.cpp:3160, 3208`）—— 只看到行号，未读逻辑。

---

**（完）**