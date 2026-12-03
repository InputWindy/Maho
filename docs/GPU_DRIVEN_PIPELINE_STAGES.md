# Maho — GPU-Driven 作为「内置管线 + 阶段 Hook」（历史草案，已归档）

> ⚠️ **本文档已合并并被 [`GPU_DRIVEN_MASTER_PLAN.md`](GPU_DRIVEN_MASTER_PLAN.md) 取代**。  
> 原因：经架构评审确认，线性 7 阶段机无法承载 Two-Phase HZB Occlusion Culling（`Phase1 Draw → Build HZB → Phase2 Cull → Phase2 Draw`），且给 Hook 暴露裸 `IRDGBuilder&` 与“禁止 Hook 自行声明读写”的纪律自相矛盾。最新权威架构（内置 Two-Phase + Multi-View 管线 + 3 个正交 Hook 切点）请统一参阅 [`GPU_DRIVEN_MASTER_PLAN.md`](GPU_DRIVEN_MASTER_PLAN.md)。

---

> **原结论**：GPU-Driven 不在 `IRenderFeature` 的 4 个帧阶段里各插一脚，而是**自己就是一条内置管线**，
> 由**一个** `IRenderFeature` 承载（挂在 `Scene3D`），内部有**固定的执行阶段序列**，每个阶段只对消费方开放
> 「可编程 / 可配置」的 hook——这正是 `VK_KHR_ray_tracing_pipeline` 在硬件里的形态：
> 遍历与调度是固定的，RayGen / Intersect / AnyHit / ClosestHit / Miss 是可编程的，SBT 决定谁在哪个阶段跑。

---

## 一、先把类比对齐（DXR ↔ GPU-Driven）

| 硬件光追管线 | 职责 | GPU-Driven 对应物 | 固定还是可编程 |
|---|---|---|---|
| BLAS / TLAS 构建 | 几何与实例的加速结构 | **Gather**：网格池 range 表 + 实例表 | 固定（数据结构），来源可配置 |
| 加速结构遍历（HW） | 决定"要不要继续往下走" | **Cull**：视锥 / HZB / 自定义谓词 | **固定**（阶段机拥有），谓词可编程 |
| RayGen | 生成射线、发起遍历 | **Gather hook**：谁提供实例（ECS / 流式 / 程序化） | 可编程 |
| Intersect（自定义几何） | 形状求交 | **Cull hook（额外测试）**：LOD、材质可见性、游戏规则 | 可编程 |
| AnyHit（接受/拒绝） | 提前剔除 | **Cull hook（拒绝）**：与 `AnyHit` 同语义 | 可编程 |
| ClosestHit | 命中后着色 | **Draw hook**：材质绑定 + 着色，或 visibility buffer 写入 | 可编程 |
| Miss | 未命中 | **Fallback hook**：天空 / 背景 / 无可见时的清屏策略 | 可编程 |
| **SBT** | 每阶段用哪个 shader | **`FGPUDrivenHookTable`**：每阶段一个注册项 | 配置 |
| **RayPayload** | 阶段间传递的数据 | **`FGPUDrivenFramePayload`**：可见列表 + 计数器 + 间接参数（都在 GPU 上） | 固定 ABI |
| 加速结构更新（refit） | 增量维护 | **Prepare**：脏区间上传、池增量、HZB 重建 | 固定（机制），策略可配置 |

**一句话**：把「遍历/调度是硬件、阶段内是可编程」换成「**剔除/参数/屏障是引擎，阶段内是 hook**」。

---

## 二、阶段机（固定六段，顺序不可改）

```
Gather ──► Prepare ──► Cull ──► Classify ──► Args ──► Draw ──► (Post: 仅 debug)
  │           │          │          │           │        │
  │           │          │          │           │        └─ hook: 着色 / visibility buffer
  │           │          │          │           └────────── 固定：把可见集合压成 indirect 参数
  │           │          │          └────────────────────── hook: 不透明/透明/PSO 分桶
  │           │          └───────────────────────────────── 固定：BVH/HZB 遍历；hook：额外谓词
  │           └──────────────────────────────────────────── 固定：脏上传、HZB 重建、常量
  └──────────────────────────────────────────────────────── hook: 实例来源
```

| 阶段 | 谁拥有 | 固定部分 | 可配置 / 可编程 | 产出 |
|---|---|---|---|---|
| `Gather` | 消费方 | 阶段顺序、payload 布局 | `IGPUDrivenInstanceSource`：发布实例 / 网格 | 实例表、range 表 |
| `Prepare` | 引擎 | 脏上传、池增量、HZB 建链、per-frame 常量 | 上传策略（映射环 / staging） | 就绪的 GPU 资源 |
| `Cull` | 引擎 | 视锥 + HZB 遍历、计数、拒绝语义 | `IGPUDrivenCullHook`：额外谓词（GPU 或 CPU 实现） | 可见列表 + 计数 |
| `Classify` | 引擎 | 产出多张列表的容器 | `IGPUDrivenClassifyHook`：分桶规则（不透明/透明/PSO） | 分桶后的列表 |
| `Args` | 引擎 | 命令布局（20 B/条）、`MaxDrawCount` 上限 | —— | indirect 命令缓冲 + count |
| `Draw` | 消费方 | 提交时机、RDG 声明 | `IGPUDrivenDrawHook`：管线、材质、shader、是否 visibility buffer | 像素 |
| `Post` | 引擎 | 统计、计时 | `IGPUDrivenStatsSink`（Editor only） | 计数器/毫秒 |

**关键设计（也是与"一堆 Pass"的本质区别）**：
- **阶段边界是唯一的资源声明点**。每个阶段开始时由引擎统一向 RDG 声明读/写，hook 内部**不许**自己声明，
  这样 barrier 永远由阶段机推导——这是"内置"的含义：同步不出错。
- **hook 不许引入 CPU↔GPU 同步**。hook 拿到的是 GPU 句柄与 GPU 侧计数，不允许 `ReadbackBuffer`。
  需要 CPU 知道的东西一律走 `Post` 的延迟计数器（N 帧前）。
- **默认 hook 必须能单独跑通**。没有注册 `Draw` hook 时，阶段机用内置的最小 draw（只为验证链路），
  保证"内置管线"自身可测；这正好是我 2b 里那个 Lambert shader 的位置——它从"插件实现"降级为
  "默认 hook 实现"，搬到 `RenderKit`。

---

## 三、ABI 草案（`Public/GPUDriven/IGPUDriven.h`）

```cpp
/// 固定阶段序列：序号即执行顺序，脚本/工具可读（冻结的 uint8 序号）。
enum class EGPUDrivenStageType : std::uint8_t
{
    Gather = 0, Prepare = 1, Cull = 2, Classify = 3, Args = 4, Draw = 5, Post = 6, Count
};

/// 阶段间唯一的数据契约（GPU 侧，绝不含 CPU 指针）。
struct FGPUDrivenFramePayload
{
    FRHIBufferHandle Instances{};      // Gather 产出
    FRHIBufferHandle MeshRanges{};     // Gather 产出
    FRHIBufferHandle VisibleList{};    // Cull 产出（实例索引）
    FRHIBufferHandle VisibleCount{};   // Cull 产出（uint32）
    FRHIBufferHandle Commands{};       // Args 产出（20 B/条）
    FRHIBufferHandle Buckets{};        // Classify 产出（每桶 [first,count]）
    std::size_t      Slot = 0;         // ring slot
    std::uint64_t    Frame = 0;
};

/// 一个 hook = 阶段 + 名称 + 三个回调（声明 / 录制 / 释放），和 IRenderFeature 同构。
class IGPUDrivenStageHook
{
public:
    virtual EGPUDrivenStageType GetStage() const noexcept = 0;
    virtual std::string_view    GetName() const noexcept = 0;
    virtual bool OnStageResources(IRenderService&, IRHI&) = 0;         // 一次性
    virtual void OnStageRelease(IRHI&) = 0;
    /// 录制：拿到 payload + RDG 的该阶段 builder；**只允许** 在 engine 已声明的范围外追加自己的读，
    /// 绝不允许写 engine 拥有的缓冲（会被断言拦下）。
    virtual void OnStageRecord(IRDGBuilder&, const FGPUDrivenFramePayload&) = 0;
};
```

**为什么 hook 是 C++ 回调 + 可选 GLSL 片段，而不是只有 GLSL**：
- 工业引擎里一个阶段要换的往往是**管线状态 + 资源绑定**（材质、PSO、descriptor），不只是算法；
  纯 GLSL 只能换算法（那是 compute 阶段的事）。
- Cull 的"额外谓词"确实是 GLSL（要跑在 GPU 上），所以那个 hook 额外提供一个可选的 GLSL 片段 +
  一个 CPU 实现接口（Mobile 回退正是用它）。**同一个 hook 接口，两种实现**。

---

## 四、这套架构怎么落进 Maho

1. `GPUDriven.dll` 里新增 `FGPUDrivenPipeline`：拥有阶段机、hook 表、payload 的 GPU 资源。
2. 它**只注册一个** `IRenderFeature`（`GetStage()` 返回 `Scene3D`），`SetupPasses` 里按阶段序列
   依次 `AddPass`，**Pass 名字带阶段前缀**（`GPUDriven.Prepare` / `.Cull` / `.Args` / `.Draw`），
   这样 Chrome trace / `GetLastFrameGpuTimings` 天然按阶段可读。
3. `IGPUDrivenService` 从"操作接口"退化为"阶段机控制器"：
   `Initialize` → `RegisterHook` → `SetView` / `SetInstances`（Gather 的默认实现）→ `GetStats`。
4. 项目侧：`RenderKit` 注册 `Draw` hook（材质 + bindless + PSO），`JimaoRender` 注册自己的
   `Draw` hook（它已有 4 个 stage adapter，正好换成一个 hook）。
5. Mobile：`Cull` 阶段由引擎选择"CPU 实现"，其余阶段不变；`Args` 产出 `DrawIndexed` 列表而非 indirect。

---

## 五、纪律（写进代码断言，不只是注释）

| 规则 | 违反时的表现 | 守卫 |
|---|---|---|
| hook 不得在阶段内 `ReadbackBuffer` / `WaitIdle` | 帧时间抖动、GPU 空转 | `MAHO_DO_CHECK` 下在 hook 前后打 `bInHook` 标记，RHI 侧断言 |
| hook 不得声明 engine 拥有的缓冲的写 | barrier 与真实访问不一致 → 偶发画面错乱 | 阶段机在 `OnStageRecord` 里用只读句柄表校验 |
| 阶段顺序不可改 | 间接参数读到未写的数据 | 序号即顺序，`RegisterHook` 时按阶段插入固定槽位 |
| 默认 hook 必须可独立跑通 | 没有 `Draw` hook 时整条链路不可测 | `Args` 阶段后断言 `VisibleCount` 可读（debug） |

---

## 六、对任务序列的修正

原 `GPU_DRIVEN_MASTER_PLAN.md` 的 S0 是"技术债清理"，现在**架构先行**：

- **S0′（替换原 S0 的前半）**：抽出阶段机 + hook 表 + payload（约 4–5 人日）。
  验收：2b 的三趟 Pass 被改写成 `Prepare → Cull → Args → Draw` 四个阶段，行为与现在**逐像素一致**
  （用 2b 已有的 32/64 断言 + 新增"改造前后回读一致"断言）。
- **S1′**：把 Lambert shader 变成默认 `Draw` hook 并迁到 `RenderKit`；Mobile 用 CPU `Cull` hook 落地
  （同一接口两种实现）。验收：两档 0/0，画面一致。
- 之后的 S1–S6（顶点压缩、bindless 材质、BVH/HZB、排序、项目接入、性能守卫、交付）**顺序不变**，
  只是每一项现在都挂在某个阶段的 hook 上，而不是散落成 Pass。

## 七、落地顺序（S0′ / S1′ 详细任务）

| # | 任务 | 交付 | 验收 |
|---|---|---|---|
| T0′.1 | `EGPUDrivenStageType` + `FGPUDrivenFramePayload` + `IGPUDrivenStageHook` + `FGPUDrivenHookTable`（注册/校验/按序号固定槽位） | 公开 ABI 增量 | 阶段号非法 / 重名 / 缺 `Draw` 在 `Initialize` 期失败并打印 |
| T0′.2 | `FGPUDrivenPipeline`：阶段机本体，每阶段一个 `AddPass("GPUDriven.<Stage>")`，统一声明资源 | 阶段机 | Chrome trace 能按阶段读出 4–6 个节点 |
| T0′.3 | 把 2b 的三趟 Pass 改写成 `Prepare → Cull → Args → Draw` | 重构 | **改造前后回读逐像素一致** + 32/64 断言不变 |
| T0′.4 | hook 卫生守卫：`bInHook` 标记 + RHI 侧断言「hook 内不得 Readback/WaitIdle/写 engine 缓冲」 | 断言 | 故意违规的负向用例能触发 |
| T1′.1 | 默认 `Draw` hook（现 Lambert）迁到 `RenderKit`，`GPUDriven` 只交可见缓冲 | 迁移 | 无 Draw hook 时链路仍可测（内置最小 draw） |
| T1′.2 | CPU `Cull` 实现（Mobile 回退），与 GPU 实现同一接口 | 第二实现 | Mobile 画面非空且与 Desktop 结构一致 |
| T1′.3 | 统计走 `Post` 阶段 + N 帧延迟计数器 | 延迟计数器 | 稳态帧阻塞回读 = 0 |

**这一组做完（≈5–7 人日）才动顶点压缩/材质/BVH**——否则每一项都会返工两次。
