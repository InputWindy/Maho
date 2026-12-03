# Maho — GPU-Driven 管线总纲（工业级路线，S0–S6）

> **定位**：Maho 是工业级引擎，不是 demo。GPU-Driven 不是"能画出来"，而是**稳态帧里 CPU 不做逐物体工作、
> 不做同步、不重传数据**，并且**可测量、可回放、可回滚**。
> **前置已完成**：Step 1（`84ef075` RHI indirect/bindless/RDG buffer 跟踪）、
> Step 2a/2b（`5416975` / `87c9d19` 池 + 实例剔除 + 一次 MDI）。
> **本文档取代** `GPU_DRIVEN_STEP2_PLAN.md` 的路线部分（那份保留为实现细节记录）。
>
> ⚠️ **架构已升级**：GPU-Driven 不再按"一组 Pass"组织，而是**一条内置管线**（固定执行阶段 + 每阶段
> 可编程 hook），形态对标硬件光追管线。详见 **[`GPU_DRIVEN_PIPELINE_STAGES.md`](GPU_DRIVEN_PIPELINE_STAGES.md)**。
> 因此第四节的 S0 拆成 **S0′（抽出阶段机）+ S1′（默认 hook 落地 + Mobile CPU 回退）**，两者都前置于
> 原来的 S1–S6；S1–S6 的内容与顺序不变，只是每项都挂在某个阶段的 hook 上。

---

## 一、现状盘点：哪些是工业级，哪些是 demo 捷径

| 维度 | 现状 | 判定 |
|---|---|---|
| 一次 MDI、GPU 侧计数 | 64 实例 → 回读恰好 32 可见 | ✅ 方向正确 |
| RDG 自动屏障 / 瞬时缓冲跨帧复用 | Step 1 已验证 | ✅ 可留 |
| **实例上传** | `GpuOnly` + `UploadBuffer`（staging + fence wait），每帧一次阻塞提交 | ❌ demo 级，必须换持久映射环 |
| **池增长** | 追加一个网格 = 整个池重传 | ❌ demo 级，必须换子分配 + 增量上传 |
| **实例表** | 每帧全量重传 | ⚠️ 1 万实例可忍，10 万不可忍；需脏区间 |
| **剔除** | 扁平 per-instance，无视锥层次、无遮挡 | ⚠️ 到 10^5 为止可用，不是终态 |
| **着色** | 插件自带一个 Lambert shader | ❌ **架构错误**：机制插件不该拥有着色 |
| **Mobile 1.1** | indirect 是 no-op → **什么都不画** | ❌ 出货级缺陷：必须有一条 CPU 驱动的回退路径 |
| **LOD** | 无 | ❌ 缺失（工业引擎的核心考点） |
| **材质 / bindless** | 未接入 | ❌ 缺失（Step 1 只把 bindless 原语做出来了） |
| **GPU skinning / morph** | 无 | ❌ 缺失 |
| **排序（透明 / PSO）** | 无 | ❌ 缺失 |
| **计时与预算守卫** | 只有 `computeGpuMs` 一个全局数 | ❌ 需要 per-pass timestamp + 预算断言 |
| **回退与降级** | `GetGpuVisibleCount` 阻塞回读，仅测试用 | ⚠️ 必须编译进 Shipping 就剔除 |

---

## 二、工业级判据（Gate，每条都要能验证）

**G1 稳态无同步**：连续 300 帧内，CPU 侧 `vkWaitForFences`（非帧边界）与阻塞 `UploadBuffer` 次数 **= 0**。
**G2 CPU 提交与实例数无关**：每帧 draw/dispatch 调用数 ≤ 3（cull + draw + present），实例从 1e4 涨到 1e6 时 CPU 侧耗时变化 < 10%。
**G3 预算**：RTX 5070 / 1080p，10^5 实例 + 10^7 三角形：GPU 剔除 ≤ 0.4 ms，总帧 ≤ 8 ms；CPU 提交 ≤ 0.6 ms。
**G4 正确性**：遮挡剔除**假阴性 = 0**（有逐像素一致性断言：开/关遮挡剔除，回读图像逐像素相同）。
**G5 两档 Vulkan**：Desktop(1.3) 走 GPU-driven；Mobile(1.1) 走 CPU 回退，两条路径都 `validation 0/0`，且**画面一致**（允许剔除粒度差异，不允许几何缺失）。
**G6 可观测**：per-pass GPU 毫秒、可见/剔除计数、显存占用，全部可在 Editor 预设经 MCP 读到；Shipping 预设编译剔除。
**G7 可回放**：同一 `.mscene` + 同一相机轨迹，两次运行的可见实例集合**逐字节一致**（确定性），用于 CI 黄金图。
**G8 零越界**：`Engine/Core`、`Engine/Runtime` 0 行改动；跨插件零 `.lib`；`GPUDriven.dll` 导入表只有 `MahoCore + CRT + KERNEL32`。

---

## 三、架构修正（先做，否则后面全是返工）

**A1. 剔除与着色解耦。** `GPUDriven` 只负责：池、GPU Scene、剔除、间接参数、可见列表、统计。
它 **不拥有任何 shader**。消费方（`Projects/DefaultGame/Plugins/RenderKit`、`JimaoRender`）订阅可见列表并自己着色。
这是引擎既有的"机制 vs 项目"分工，2b 里那个 Lambert shader 必须搬走。

**A2. 可见列表是 ABI 的一部分。** 新增
`IGPUDrivenService::ReadVisibleInstances(std::span<FGPUDrivenVisibleItem>)`（GPU→CPU，仅 debug/CI）
或纯 GPU 消费（`GetVisibleBuffer()` 交出 `FRHIBufferHandle` + 计数），让着色方自己 bind。工业做法是后者：
**稳态永不回读**。

**A3. Mobile 回退路径。** `IGPUDrivenService` 在 Mobile 上走 CPU 剔除（同一套 range/instance 数据），
产出 `DrawIndexed` 列表由消费方画。**同一份 ABI，两条实现**，用能力位切换，不是两套代码。

---

## 四、任务分解

### S0 · 技术债清理（P0，5–7 人日，其它一切的前置）

| # | 任务 | 交付 | 验收 |
|---|---|---|---|
| T0.1 | 持久映射上传环：每 ring slot 一段 `CpuToGpu` staging 环（容量 4 MB），实例/矩阵写入不再 `UploadBuffer` | `FGPUDrivenUploadRing` | G1：300 帧内阻塞上传 = 0 |
| T0.2 | 池子分配器：slab/buddy 子分配 + 增量上传（只传新增段）+ 释放回收 | `FMegaPoolAllocator` | 追加 1000 个网格后**总上传字节 ≤ 池大小的 1.2 倍**（不是 1000 倍） |
| T0.3 | 实例表脏区间：CPU 侧记录 `[FirstDirty, Count)`，只上传该段；每 slot 双缓冲 + 版本号 | 脏区间结构 | 只动 10 个实例时上传 ≤ 10×112 B |
| T0.4 | 计数器异步回读：读 N 帧前的值，环形历史，Shipping 编译剔除 | `FGPUDrivenCounterHistory` | 稳态帧阻塞回读 = 0 |
| T0.5 | PSO 预创建 + 能力位降级表：Desktop/HighEnd 走 indirect，Mobile 走 CPU 列表 | `FGPUDrivenCapabilityTable` | 两档 0/0，Mobile 画面非空 |
| T0.6 | 把 2b 的 Lambert shader 迁到 `RenderKit`，`GPUDriven` 只交可见缓冲 | 迁移 PR | G8 + 两档画面一致 |

### S1 · 几何与材质工业级化（P0，8–12 人日）

| # | 任务 | 说明 |
|---|---|---|
| T1.1 | 顶点压缩：位置 `half×4`、法线 `10_10_10_2`、UV `half×2`、切线推导 | 目标 **≤ 20 B/顶点**（当前 32 B） |
| T1.2 | 索引压缩：≤65535 顶点的网格用 16 bit 局部索引 + `VertexOffset`；大网格独立 32 bit 段 | 池内 90% 网格应命中 16 bit |
| T1.3 | 材质表 + bindless：`MaterialId → Set 1 slot`，纹理/采样器注册进 4096 表；材质参数走 SSBO | Step 1 的原语在这里兑现 |
| T1.4 | 池分段：单 `VkBuffer` 上限 256 MB，超出分段；大网格独占段 | 支持 10^8 三角形不 OOM |
| T1.5 | 网格质量工具：加载期做顶点合并/去重、meshopt 风格压缩（**自研或引入三方 = 待决策 D3**） | |

### S2 · 层次化剔除与 LOD（P0，10–15 人日）

| # | 任务 | 说明 |
|---|---|---|
| T2.1 | 实例聚簇：加载期构建实例 BVH（中位数/SAH 切分，叶子 ≤32），节点 SSBO 48 B | 这是"树"，此时才需要 |
| T2.2 | 工作队列式 DFS 剔除：SSBO 栈 + `atomicAdd`，三态（全内/全外/部分），节点带 mip 提示 | 替代扁平剔除，保留扁平版做 debug oracle |
| T2.3 | HZB 两趟遮挡：上一帧深度 → min/max 金字塔（compute 降采样）；保守放大避免漏检 | **G4：假阴性 = 0** |
| T2.4 | 多视图批量：主视图 / 阴影 / 反射，一份 instance 表多套 planes，一次 cull 出多份 args | 阴影不再单独 CPU 提交 |
| T2.5 | 间接 dispatch 链：cull 输出 → `DispatchIndirect` 决定 meshlet 剔除的 group 数 | "GPU 决定 GPU 的工作量" |
| T2.6 | LOD 选择：**D1 决策**——(a) cluster LOD（4 级离散，1–2 周）或 (b) virtual geometry（meshlet DAG + 软件光栅，4–6 周） | |

### S3 · 排序与状态批处理（P1，5–8 人日）

| # | 任务 | 说明 |
|---|---|---|
| T3.1 | 不透明按管线/材质分桶（GPU 端 bitonic sort 或 CPU 端桶排） | 减少 PSO 切换 |
| T3.2 | 半透明按深度排序（GPU 端 64-bit key sort） | 与 T2 的可见列表共用缓冲 |
| T3.3 | early-Z / 深度预pass 的取舍实验（数据驱动，不拍脑袋） | 进 T5 的基准对比 |

### S4 · 打通引擎（P1，10–15 人日）

| # | 任务 | 说明 |
|---|---|---|
| T4.1 | `DefaultGame` 接入：`GameWorld` → GPUDriven（实例发布、脏更新） | 第一个真实消费方 |
| T4.2 | `JimaoGame` 接入：70 个 PCG 网格走池 + 材质 bindless | 第二个消费方，证明 ABI 够用 |
| T4.3 | PCG 直出：`PCGGeom` 产出 meshlet/cluster 而非只有 SoA 网格 | 程序化内容与 GPU-driven 的原生对接 |
| T4.4 | GPU skinning：骨骼矩阵 SSBO + compute 蒙皮写回池 | 敌人/角色不再是 CPU 逐骨上传 |
| T4.5 | 阴影：CSM/VSM 走同一套 cull（T2.4） | 阴影剔除不再是独立系统 |
| T4.6 | Editor 观测面：MCP 资源 + 工具暴露 GPU 计数/per-pass 毫秒/线框可视化 | 兑现 G6，与引擎的 AI-Native 定位一致 |

### S5 · 性能工程与预算守卫（P0，持续，5 人日打底）

| # | 任务 | 说明 |
|---|---|---|
| T5.1 | 每趟 `VkQueryPool` timestamp + 环形历史（已有 RHI 原语） | `JimaoRender` 已有一半，抽成通用 |
| T5.2 | Benchmark 场景：10k / 100k / 1M 实例，3 档分辨率，脚本化跑 | 数字进 CI |
| T5.3 | 预算断言：`MAHO_DO_CHECK` 下超预算即失败（GPU 剔除 > 0.4 ms 直接红） | 防性能回退 |
| T5.4 | 显存预算表：池 / 实例 / HZB / 参数 / 排序缓冲，各给上限并断言 | |

### S6 · 收敛与交付（P0，3–5 人日）

| # | 任务 |
|---|---|
| T6.1 | 5 矩阵全量回归（`runtime-{debug,release,shipping}` + `editor-{debug,release}`），0 error / 0 warning |
| T6.2 | PE 审计（`dumpbin /DEPENDENTS`）+ `Engine/` 零改动 + 跨插件零 `.lib` |
| T6.3 | 交付文档（对齐 `M5_FOUNDATION_HANDOFF.md` 风格）：ABI、Pass 拓扑、预算、已知取舍 |
| T6.4 | 回滚预案：`r.GPUDriven.Enable 0` 一步退回 CPU 路径 |

---

## 五、需要你拍板的四个决策

**D1（最大）· 几何路线**：cluster LOD（离散 4 级，~2 周）还是 virtual geometry（meshlet DAG + 软件光栅，~5 周，Nanite 级）？
影响 S2 的 60% 与 S1 的顶点格式设计（meshlet 需要 64 B 对齐的 cluster 结构）。

**D2 · 平台承诺**：Mobile 1.1 只需"能画、画面一致"（CPU 回退，~3 人日），还是也要 GPU-driven（不可能，Vulkan 1.1 无 indirect count）？

**D3 · 三方库红线**：`meshoptimizer`（顶点/索引压缩事实标准）是否破例？
自研一个简化版要约 6 人日且质量不如它；破例则 `GPUDriven.dll` 的导入表会多一个静态库（仍是零 DLL 依赖）。

**D4 · GPU 动画**：是否要把蒙皮/morph 也搬到 GPU（T4.4 升 P0）？这决定实例表是否要带骨骼索引与双缓冲历史。

---

## 六、建议的执行顺序与里程碑

```
M1（≈3 周）  S0′(阶段机) + S1′(默认 hook + Mobile 回退) + 原 S0 的 T0.1–T0.3 + T5.1
             ── 稳态无同步、池增量、阶段机可测，G1/G2 达标
M2（≈6 周）  S1(顶点压缩/bindless) + S2(层次剔除/HZB/LOD) + S3(排序)   ── G3/G4 达标
M3（≈9 周）  S4(项目接入/GPU 蒙皮) + S5(预算守卫) + S6(全矩阵交付)     ── G5–G8 达标
```

**依赖红线**：S0 不做完，S1–S3 全部白做（上传与分配是地基）；
S1 的顶点格式不做完，S2 的 meshlet 结构要返工（**D1 必须在 M1 结束前定**）；
S3 的排序依赖 S2 的可见列表格式（先定 ABI，再实现）。

---

## 七、风险登记

| 风险 | 影响 | 缓解 |
|---|---|---|
| HZB 保守性做错 → 物体闪烁 | 直接不可出货 | G4 逐像素一致性断言 + 扁平版 oracle 双跑对比 |
| Mobile 回退路径与 GPU 路径画面不一致 | 双平台验收失败 | 同一份 range/instance 数据源，两条实现只换"谁做剔除" |
| 池子碎片化 | 长时间运行后无法追加 | T0.2 的回收 + 池分段（T1.4）+ 预算断言 |
| Virtual geometry 工作量爆炸 | 里程碑失控 | D1 先选 cluster LOD，virtual geometry 作为 M4 可选 |
| 引擎其它系统（ECS/Asset）与 GPU 场景双写 | 数据不一致 | T4.1 明确"GPU Scene 是渲染侧唯一真相，ECS 是逻辑侧真相，单向发布" |
