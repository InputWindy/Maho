# Maho — GPU-Driven 管线：设计说明与审阅请求（评审已完成，已归档）

> ⚠️ **本评审稿已完成审阅，所有结论与纠偏已合并入权威蓝图 [`GPU_DRIVEN_MASTER_PLAN.md`](GPU_DRIVEN_MASTER_PLAN.md)**。本文档仅作为评审历史留档，请勿作为实现依据。

---

> **本文档用途**：交给外部审阅者（Gemini）做架构评审。
> 读者**没有**参与本仓库之前的讨论，所以文档自带全部必要背景；凡是「已验证」都附了可复现的命令与数字，
> 凡是「计划」都标了未验证。请直接攻击第 8 节的问题清单和第 9 节的自评，不需要客套。

---

## 0. 一句话背景

**Maho 是一个 C++20 / Vulkan 的工业级 3D 引擎**（不是 demo），结构上是严格五层单向物理隔离：
`Engine/Core → Engine/Runtime → Plugins/（纯机制） → Projects/（具体游戏） → Samples/（宿主 EXE）`。
模块之间**零跨插件 `.lib` 链接**，只通过纯头文件 `*.Interfaces` + 运行期 `GetService<T>()` 通信；
一个 DLL 的 PE 导入表只允许出现 `MahoCore.dll + CRT + KERNEL32.dll`。

当前引擎已有：扁平 RDG（自动图像/缓冲屏障）、Vulkan 1.3 Desktop + Vulkan 1.1 Mobile 双档 RHI、
DOTS 风格 ECS、异步资产、程序化内容（几何/材质/纹理/音频）、以及一套 AI Agent 的 MCP 控制面。

**本评审对象**：给这个引擎补一条**工业级 GPU-Driven 渲染管线**。

---

## 1. 已落地的三步（事实，已提交、已真机验证）

| 提交 | 内容 |
|---|---|
| `84ef075` | **Step 1 · RHI/Render 原语**：`DrawIndexedIndirect` / `DrawIndexedIndirectCount` / `DispatchIndirect` / `FillBuffer`、Set 1 Bindless 纹理表（HighEnd, 4096 槽）、RDG 的 **buffer** 跟踪（transient / external，自动推导 barrier，含 `StorageReadWrite→StorageReadWrite` 的强制 UAV 屏障） |
| `5416975` | **Step 2a · 插件骨架**：`Plugins/GPUDriven`（`IGPUDrivenService` 纯值 ABI）、SoA MegaGeometryPool（3 条共享顶点流 + 1 条 32 位索引流）、每 ring-slot 实例 SSBO |
| `87c9d19` | **Step 2b · 剔除 + MDI**：compute 逐实例视锥剔除（`atomicAdd` 计数）→ **一次** `DrawIndexedIndirectCount` |

**已验证的实测数据（RTX 5070 / HighEnd / headless）**：

```
[GPUDriven] initialized: maxInstances=256 maxMeshRanges=32 slots=3 indirect=true
[RHIDemo]   checks=238 failures=0 validationErrors=0 validationWarnings=0
  · 64 个实例、32 个在相机背后 → GPU 计数回读 恰好 32
  · 128×128 颜色目标有 >100 个非黑像素（证明 MDI 真的光栅化）
[MahoSandbox] checks=1954 failures=0
git diff --stat Engine/  → 空
dumpbin /DEPENDENTS GPUDriven.dll → MahoCore.dll + CRT + KERNEL32.dll
```

复现命令：
```powershell
cmake --preset runtime && cmake --build --preset runtime-release --parallel
.\build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend
.\build\runtime\bin\Release\MahoSandbox.exe
```

---

## 2. 目标架构：GPU-Driven 是「内置管线 + 阶段 Hook」

**核心主张**：GPU-Driven 不应该是一堆散落的 RDG Pass，而应类比**硬件光追管线**（`VK_KHR_ray_tracing_pipeline`）：
**遍历与调度是固定的，阶段内的行为是可编程的**。

| 硬件光追管线 | GPU-Driven 对应物 | 固定 / 可编程 |
|---|---|---|
| 加速结构遍历（HW） | `Cull`：视锥 / HZB 遍历 | **固定**（引擎拥有） |
| BLAS/TLAS 构建与 refit | `Prepare`：脏上传、池增量、HZB 建链 | 固定 |
| RayGen | `Gather`：谁提供实例 | 可编程 |
| Intersect / AnyHit | `Cull` 的**额外谓词 / 拒绝** | 可编程（**只能加测试，不能替换遍历**） |
| ClosestHit | `Draw`：材质 + 着色 / visibility buffer | 可编程 |
| SBT | `FGPUDrivenHookTable`（每阶段 4 槽） | 配置 |
| `RayPayload` | `FGPUDrivenFramePayload`（全 GPU 句柄） | 固定 ABI |

**固定七段**（序号即执行顺序，`Count` 为哨兵）：
`Gather → Prepare → Cull → Classify → Args → Draw → Post`

**形式**：`GPUDriven.dll` 只注册**一个** `IRenderFeature`（挂在引擎既有的 `Scene3D` 帧阶段），
其 `SetupPasses` 内部按上述序列 `AddPass`，Pass 名带阶段前缀，因此
`GetLastFrameGpuTimings` / Chrome trace 天然按阶段可读。

### 2.1 三条纪律（写进断言，不只是注释）

1. **阶段边界是唯一的资源声明点**——hook 内部不得自行向 RDG 声明读写，屏障永远由阶段机推导。
2. **hook 不得引入 CPU↔GPU 同步**——禁止 `ReadbackBuffer` / `WaitIdle` / 阻塞上传；需要 CPU 观测的数据只走
   `Post` 阶段的 N 帧延迟计数器。违反时在 `MAHO_DO_CHECK` 构建下断言失败。
3. **默认 hook 必须能独立跑通**——没有 `Draw` hook 时，阶段机用内置最小 draw，保证内置管线自身可测。

### 2.2 已实现的部分（T0′.1，提交 `753b379`）

`Plugins/GPUDriven/Public/GPUDriven/IGPUDrivenStage.h`：

```cpp
enum class EGPUDrivenStageType : std::uint8_t
{ Gather, Prepare, Cull, Classify, Args, Draw, Post, Count };

struct FGPUDrivenFramePayload   // 阶段间唯一契约；全 8 字节句柄 + 标量，无 CPU 指针
{ Instances, MeshRanges, VisibleList, VisibleCount, Commands, Buckets,
  Slot, Frame, InstanceCount, MeshRangeCount, BucketCount };

class IGPUDrivenStageHook {   // 一个阶段特化 = 一个 hook（"SBT entry"）
  EGPUDrivenStageType GetStageType() const noexcept;
  std::string_view    GetName() const noexcept;
  bool OnStageResources(IRenderService&, IRHI&);
  void OnStageRelease(IRHI&);
  void OnStageRecord(IRDGBuilder&, const FGPUDrivenFramePayload&);
};

class IGPUDrivenStageRegistry { /* Register / Unregister / Count / Name / Has */ };
```

**注册期校验（已实测会拦下）**：阶段号非法、名称重复、同阶段超 4 个、`OnStageResources` 失败即从表中摘除。
实测拒绝日志：

```
[ERROR] hook name 'Demo.Cull.First' is already registered
[ERROR] hook 'Demo.Count' claims stage 7 which is not a hook slot
[ERROR] stage Cull already holds 4 hooks
```

---

## 3. 数据布局（全部 std430，`static_assert` 钉死）

| 结构 | 字节 | 内容 |
|---|---|---|
| `FGPUDrivenInstanceGpu` | 112 | `mat4 Model` + `vec4 Tint` + `vec4 Bounds(world centre, radius)` + `uvec4(meshRange, userData, pad, pad)` |
| `FGPUDrivenMeshRangeGpu` | 32 | `uvec4(firstIndex, indexCount, vertexBase, userData)` + `vec4(bounds)` |
| `FGPUDrivenDrawCommand` | 20 | `VkDrawIndexedIndirectCommand` 逐字段兼容（命令表按 **5 个 u32** 手工索引写） |
| `FGPUDrivenCullPush` | 112 | `vec4 Planes[6]` + `vec4 Params(count, max, ranges, 0)` |
| `FGPUDrivenDrawPush` | 96 | `mat4 ViewProj` + `vec4 LightDir` + `vec4 CameraPos` |

Set 0 绑定固定：`12 = instances`、`13 = meshRanges`、`14 = commands`、`15 = count`。

---

## 4. 剩余任务（排期与依赖）

> 估算假设：一名资深图形工程师；日期从未开始计。

### S0′ · 阶段机本体（P0，前置一切）

| # | 任务 | 验收 |
|---|---|---|
| T0′.2 | `FGPUDrivenPipeline::RunStages()`：按序号走七段，每段一个 `AddPass("GPUDriven.<Stage>")`，hook 的 pass 嵌套为 `GPUDriven.<Stage>.<Hook>` | Chrome trace 能读出阶段序列 |
| T0′.3 | 把 2b 手写的三趟 Pass 重排成 `Prepare → Cull → Args → Draw` 四阶段 | **改造前后回读逐像素一致** + 32/64 断言不变 |
| T0′.4 | hook 卫生守卫：`bInHook` 标记 + RHI 侧断言（禁同步、禁写引擎缓冲），并写负向用例 | 故意违规能触发断言 |

### S1′ · 默认 hook 与移动端回退（P0）

| # | 任务 | 验收 |
|---|---|---|
| T1′.1 | 现 Lambert shader 迁为**默认 `Draw` hook**并搬到项目侧 `RenderKit`；`GPUDriven` 只交可见缓冲 | 无 Draw hook 时链路仍可测 |
| T1′.2 | **CPU `Cull` 实现（Vulkan 1.1 Mobile 回退）**，与 GPU 实现同一 hook 接口 | Mobile 画面非空、结构一致 |
| T1′.3 | 统计走 `Post` + N 帧延迟计数器 | 稳态帧阻塞回读 = 0 |

### S1 · 几何与材质工业级化（P0，8–12 人日）

顶点压缩（32 B → ≤20 B/顶点：`half×4` 位置、`10_10_10_2` 法线）、16 bit 局部索引、
材质表 + bindless 纹理（`MaterialId → Set 1 slot`）、池分段（单 buffer ≤256 MB）、加载期网格优化。

### S2 · 层次化剔除与 LOD（P0，10–15 人日）

实例 BVH（48 B/节点）→ 工作队列式三态 DFS → **HZB 两趟遮挡**（上一帧深度建 min/max 金字塔，保守放大避免漏检）
→ 多视图批量（主视图/阴影/反射）→ 间接 dispatch 链 → LOD 选择（**见 D1**）。

### S3 · 排序（P1，5–8 人日）

不透明按 PSO/材质分桶、半透明按深度排序（GPU 端 64-bit key sort）。

### S4 · 打通引擎（P1，10–15 人日）

`DefaultGame`（ECS/GameWorld）与 `JimaoGame`（第二个独立游戏）接入、PCG 直出 meshlet、
GPU skinning、阴影复用剔除、MCP 观测面（Editor only）。

### S5 · 性能工程与预算守卫（P0，5 人日打底）

每趟 `VkQueryPool` timestamp + 环形历史、10k/100k/1M 实例基准、**超预算即失败的断言**、显存预算表。

### S6 · 收敛（P0，3–5 人日）

5 矩阵回归（`runtime-{debug,release,shipping}` + `editor-{debug,release}`）、PE 审计、
交付文档、`r.GPUDriven.Enable 0` 回滚开关。

**里程碑**：M1 ≈3 周（S0′+S1′+上传/分配工业化+计时）→ M2 ≈6 周（几何/材质/层次剔除/排序）→ M3 ≈9 周（接入+守卫+交付）。

---

## 5. 验收 Gate（工业级判据）

| # | 判据 | 可测方式 |
|---|---|---|
| **G1** | 稳态无同步：连续 300 帧内阻塞上传 / 非帧边界 fence wait = 0 | 计数器 + 断言 |
| **G2** | CPU 提交与实例数无关：1e4 → 1e6，CPU 侧耗时波动 <10%，draw/dispatch ≤3 次/帧 | 计时 |
| **G3** | 预算：10^5 实例 + 10^7 三角形 @1080p，GPU 剔除 ≤0.4 ms、总帧 ≤8 ms、CPU 提交 ≤0.6 ms | timestamp |
| **G4** | 遮挡剔除**假阴性 = 0**：开/关遮挡剔除，回读图像逐像素相同 | 像素对比 |
| **G5** | 两档 Vulkan：Desktop 走 GPU-driven、Mobile 走 CPU 回退，均 `validation 0/0` 且画面一致 | 双档跑 |
| **G6** | 可观测：per-pass 毫秒、可见/剔除计数、显存，Editor 经 MCP 可读；Shipping 编译剔除 | 工具 |
| **G7** | 可回放：同一场景 + 同一相机轨迹，两次运行**可见集合一致**（见 §9.1 的修正） | CI |
| **G8** | 零越界：`Engine/` 0 行改动、跨插件零 `.lib`、导入表只有 `MahoCore + CRT + KERNEL32` | `git diff` + `dumpbin` |

---

## 6. 开放决策

| ID | 决策 | 当前倾向 |
|---|---|---|
| **D1** | 几何路线：**cluster LOD**（离散 4 级，~2 周）还是 **virtual geometry**（meshlet DAG + 软件光栅，~5 周，Nanite 级） | 先 cluster LOD，virtual geometry 作为 M4 可选 |
| **D2** | Mobile 承诺：只要「能画且画面一致」的 CPU 回退？ | 是 |
| **D3** | 三方库红线：`meshoptimizer`（顶点/索引压缩事实标准）是否破例？自研约 6 人日且质量不如 | 倾向破例（仍是静态库，零 DLL 依赖） |
| **D4** | GPU 动画：蒙皮/morph 是否搬到 GPU？影响实例表是否带骨骼索引与历史双缓冲 | 待定 |

---

## 7. 请重点审阅的十个问题

1. **粒度**：把整条 GPU-Driven 塞进**一个** `IRenderFeature`（内部七阶段）是否正确？还是应该让渲染器原生认识
   「这是一条内置管线」，给它独立于 `Setup/Scene3D/PostProcess/UI` 的注册与调度入口？
2. **hook 形态**：C++ 回调 + 可选 GLSL 片段，够不够支撑真实消费方（材质、PSO、visibility buffer）？
   是否应该像 SBT 那样允许每个阶段绑定一个 **shader + 参数结构**（GPU 侧），而不只是 C++ 录制回调？
3. **payload 的稳定性**：目前是值类型、带 RHI 句柄。跨帧复用时句柄可能失效（ring slot 复用）。
   应该改成「每帧重建 + 版本号」还是「句柄表 + 索引」？你更认可哪种？
4. **`Cull` 只允许加谓词（方案 a）**：这会限制 HZB 分层剔除之外的哪些真实需求？
   如果某个项目需要自定义遍历（例如体素/DAG 专用结构），是否必须开一条"整段替换"的逃生通道？
5. **HZB 的两帧延迟**：用**上一帧**深度建 HZB（保守放大）vs **同帧 depth prepass**。
   在 10^5 实例下，哪个更划算？如果选同帧 prepass，是否会让 `Prepare` 阶段承担几何绘制（违反"阶段内不画"的分层）？
6. **Mobile 回退的真实可行性**：Vulkan 1.1 没有 `drawIndirectCount`，但**有** `drawIndexedIndirect`。
   回退是否应该也用「CPU 剔除 + `DrawIndexedIndirect`」而不是「CPU 剔除 + 逐个 `DrawIndexed`」？后者是否会让双档画面出现剔除粒度差异？
7. **性能 Gate 是否现实**：10^5 实例、每实例 112 B、6 平面测试，我估算带宽 ~11 MB/帧、剔除 ≤0.4 ms。
   这个数量级你是否认可（RTX 5070 量级）？
8. **可见列表的 ABI 归属**：`GPUDriven` 只交 `VisibleList + Commands`，由 `RenderKit` 负责材质与着色。
   这个切分是否会让"材质排序"（S3 `Classify`）落到错误的层？排序应该在 `GPUDriven` 内还是消费方？
9. **热重载**：引擎支持 Shadow-Copy 热重载 DLL。hook 的 vtable 在注册方模块里，
   模块卸载前必须反注册——当前设计只有"约定 + 文档"，是否应该做成**带属主标记的强校验**（注册时记录模块句柄）？
10. **是否过度设计**：七个阶段 + 每阶段 4 槽 + 启动期校验，对一个目标 10^5 实例的引擎是否偏重？
    如果砍，你会砍哪一段（`Classify`？`Post`？）？

---

## 8. 自评：已知风险与我最不确定的地方

### 8.1 G7「逐字节一致的可见集合」是**错的**（已发现，待修正）

`atomicAdd` 决定命令写入顺序，**并行剔除的命令顺序天然不确定**。因此：
- 要么把判据降级为「**可见集合一致**（排序后逐元素比较）」；
- 要么引入**确定性压缩**（前缀和/流压缩替代 `atomicAdd`），代价是额外一趟 compute 与带宽。

我目前倾向后者（确定性对 CI 与回放的价值 > 一趟 compute），但这会改动 `Cull` 阶段的实现细节，想听你的意见。

### 8.2 hook 内同步的守卫是"事后断言"，不是"编译期不可能"

`bInHook` 标记只能在运行时拦。真正的强约束需要 hook 拿到的句柄类型本身不具备同步方法
（例如给 hook 一个只读的 `IStageCommandList` 子集接口）。这是**接口拆分**的代价 vs **运行时断言**的可靠性之争。

### 8.3 Mobile 与 Desktop 的画面一致性

CPU 剔除与 GPU 剔除的粒度/精度不同（浮点顺序、包围体保守性），逐像素一致几乎不可能。
G5 目前写的是"画面一致"，实际可能只能要求"可见集合差异 ≤ N 个实例且不产生空洞"。这条需要你来定该写到多严。

### 8.4 池增长仍是"整池重传"，还没换成子分配

2b 的实现里，追加一个网格会重传整个池（`UploadBuffer` 阻塞）。这是**已知 demo 级捷径**，
S0′ 之后紧接着要换成 slab/buddy 子分配 + 增量上传（T0.2）。我没有把它藏进"已完成"里。

### 8.5 缺少真正的规模验证

所有数字都来自 64 个实例的测试。10^5 / 10^6 的性能 Gate（G3）**完全没有数据支撑**，
只有数量级估算。这是评审时最应该被质疑的一点。

---

## 9. 需要审阅者明确回答的三个问题

1. **架构层**：七阶段 + hook 表这个形态，与 UE5 的 `GPUScene`/`Nanite` 相比，缺的关键能力是什么？
   （我自认为缺：meshlet 级层次、软件光栅 LOD、以及 GPU 侧材质解析。）
2. **优先级**：S0′（阶段机）先做，还是先做 S1（顶点压缩 + bindless 材质）？
   我的判断是阶段机先做，因为迁移成本随 Pass 数量线性增长——你认同吗？
3. **砍什么**：如果只给 6 周，你会砍掉哪些任务以保住「一条可交付的工业级 GPU-driven 管线」？
