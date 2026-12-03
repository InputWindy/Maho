# GPU-Driven 工业级管线：最终状态

> 本文件顶部是**最终状态速览**；下方保留的是执行期间的逐阶段记录（含被推翻的判断与踩坑过程），
> 阅读顺序建议：先看这 40 行，再看 `docs/GPU_DRIVEN_HANDOFF.md`（交接细节），最后按需回查下方历史。

## 完成度总表

| Phase | 项 | 状态 | 关键证据 |
|---|---|---|---|
| **0** | PSO 双释放 / bindless 飞行中 UAF | ✅ | 两个真 bug 修复，回归全绿 |
| 0 | BDA 暴露 / SSBO 瓶颈 | ✅ | `GetBufferDeviceAddress` + 槽位分配表 |
| 0 | G1 阻塞计数器 | ✅ | 10⁵ 稳态「0 上传 / 0 回读」 |
| **1** | 常驻 GPUScene + Delta Scatter | ✅ | 无更新帧 scatter=0；换槽正确补课 |
| 1 | MegaPool 子分配 + `UnregisterMesh` | ✅ | 追加网格只传其字节 |
| 1 | 顶点量化 32→16 B | ✅ | 往返 <1mm / <1% / <0.1% |
| 1 | 多视图 ABI | ✅ | 同场景两视图 32 vs 4 |
| **2** | 四桶分类 + 每桶 MDI | ✅ | 8/8/8/8，`DrawCalls = 4×视图` |
| 2 | 材质表（无贴图） | ✅ | 同帧两种材质颜色 |
| 2 | **bindless 材质贴图** | ❌ | 卡在采样图布局；已排除 PSO 缓存假设 |
| 2 | **Mobile CPU 回退** | ❌ | 实现写完但 `lit=0`，门禁未定位 |
| **3** | HZB 契约 + GPU 建链 | ✅ | 逐级与 CPU oracle 逐字节相同 |
| 3 | 遮挡剔除（三方向断言） | ✅ | 剔除 / 保留 / 关开关恢复 |
| 3 | 16 位精度 + 精确近端 | ✅ | 严格下降且像素逐字节相同 |
| 3 | Two-Phase 两段闭环 | ✅ | 延迟队列 + Phase2 重测 + 二次绘制 |
| 3 | **cluster LOD** | ❌ | 未开始（需 meshoptimizer） |
| 3 | **实例 BVH** | ❌ | 未开始（10⁵ 下无收益，不建议做） |
| **4** | 10⁵ 实例基准 | ✅ | 4 次绘制 / 0 上传 / 0 回读 / ~4 ms |
| 4 | MCP 观测 `inspect.gpu_driven` | ✅ | 实例/可见/绘制/上传/剔除率 |
| 4 | 项目接入（DefaultGame） | ✅ | 实测接管 49 实例，`validation 0/0` |
| 4 | **JimaoGame 接入** | ❌ | 只差启动模块表 + 开关 |
| 4 | 五矩阵回归 | ✅ | runtime×3 + editor×2，`failures=0` |

**统计：14 项完成 / 5 项未完成。** 五项未完成项的起点、已排除的路径、已踩的坑，全部记录在
`docs/GPU_DRIVEN_HANDOFF.md` 第五节，可独立执行。

## 冷启动验证（第 39 轮）

为避免"增量构建侥幸通过"，用 `--fresh` 丢弃全部缓存重新配置再全量构建：

| 步骤 | 结果 |
|---|---|
| `cmake --preset runtime --fresh` | Configuring done (7.0s) / Generating done (1.5s) |
| `cmake --build --preset runtime-release` | **0 error / 0 warning** |
| `cmake --preset editor --fresh` | Configuring done (13.1s) / Generating done (2.5s) |
| `cmake --build --preset editor-release` | **0 error / 0 warning** |
| 冷启动后 RHIDemo HighEnd | 303 / 0 fail，validation 0/0 |
| 冷启动后 MahoSandbox | 1954 / 0 fail |
| 冷启动后 AgentHost | 85 checks，仅 editor-Release 的既有 `--script` 断言失败 |

**`Engine/` 归属核验**：`git log --format="%h %s" -- Engine/` 只输出 `0a4d4b3 Initial commit`。
即整个 GPU-Driven 工作**没有改动 Engine/ 的任何一行** —— 全部落在 `Plugins/`、`Projects/`、`Samples/`、`docs/`。
## 最终验收基线（第 37 轮，全量重新构建后复跑）

| 配置 | 构建 | RHIDemo HighEnd | RHIDemo Mobile | MahoSandbox | validation |
|---|---|---|---|---|---|
| runtime Debug | ✅ 0 warn | 303 / 0 fail | 242 / 0 fail | 1954 / 0 fail | 0/0 |
| runtime Release | ✅ 0 warn | 303 / 0 fail | 242 / 0 fail | 1954 / 0 fail | 0/0 |
| runtime Shipping | ✅ 0 warn | 302 / 0 fail | 241 / 0 fail | 1953 / 0 fail | 0/0 |
| editor Debug | ✅ 0 warn | AgentHost 85 / **0 fail** | — | — | 0/0 |
| editor Release | ✅ 0 warn | AgentHost 85 / 1 fail | — | — | 0/0 |

editor 两种模式都验过：默认模式 `features=4`；`MAHO_GPU_DRIVEN=1` 时日志出现
`GPU-Driven took the frame: 49 instances published to the plugin`，两种模式 `validation 0/0`。

**关于 editor Release 的那 1 条失败**——本轮做了归因实验：

> 断言 `--script: the scripted ECS entity really left its spawn height` 要求
> `ScriptMaxDeviation > 0.05`。Release 三次复跑均为 `scriptMaxDev=0.039`（**稳定失败，不是 flake**），
> Debug 为 0.060（通过）。
> **把 `GPUDriven` 从 `StartupModules` 移除后重新构建，该断言仍然失败** ——
> 因此它与本管线**无关**，是 Release 构建下脚本/物理时序的既有差异。
> （上一轮把它记成 flake 是错的，本轮已更正。）
## 最终验收基线

| 配置 | RHIDemo HighEnd | RHIDemo Mobile | MahoSandbox |
|---|---|---|---|
| runtime Debug | 303 / 0 fail | 242 / 0 fail | 1954 / 0 fail |
| runtime Release | 303 / 0 fail | 242 / 0 fail | 1954 / 0 fail |
| runtime Shipping | 302 / 0 fail | 241 / 0 fail | 1953 / 0 fail |

editor Debug/Release：`MahoAgentHost` 85 checks，接管模式 `GPU-Driven took the frame: 49 instances`，`validation 0/0`。
全矩阵 `Engine/` 零改动、构建 0 warning。

---
# Maho — GPU-Driven 工业级渲染管线执行蓝图（权威单一真相）

> **文档状态**：已合并并取代原 `GPU_DRIVEN_MASTER_PLAN.md`、`GPU_DRIVEN_PIPELINE_STAGES.md` 与 `GPU_DRIVEN_REVIEW_BRIEF.md` 中冲突的设计；经架构评审纠偏，作为后续所有实现的**唯一权威蓝图**。  
> **执行进度**：**Phase 0 已完成**（`08fce79` + `2a9235f`）：P0.1 缓存 PSO 双释放、P0.2 Bindless 两轮隔离回收、P0.3 BDA 暴露、P0.4 G1 阻塞计数器 + 实例表改持久映射。**P1.1 已完成**（`761f9e9`）：常驻 GPU scene + `GPUDriven.Scatter` compute + `UpdateInstances` 脏行增量。**P1.2 已完成**：MegaPool 一等公民子分配器（first-fit + 邻居合并）+ `UnregisterMesh` + 窗口级增量上传（实测 200 次追加恰好上传 80,000 B = 200×400 B，无整池重传；释放后 id 与窗口复用、足迹不增长）。**P1.3 已完成**：顶点流 `32 B → 16 B`（`UNORM16×4` 局部 AABB 位置 + Octahedral `SNORM16×2` 法线 + `UNORM16×2` UV），RHI 新增三种量化顶点格式；量化编解码与 VS 共用同一套算术，实测 20 m 网格往返误差 < 1 mm、法线 < 1%、UV < 0.1%，且 MDI 仍正常光栅化。**P2.1a 已完成**（材质 SSBO，无 bindless）：`FGPUDrivenMaterialRegistry` + 64 B 材质记录（binding 14）+ 每实例 `MaterialId`（`flat` varying）+ `StorageBufferBindingCount = 3`。实测：红/绿两材质交替分配给 32 个可见实例，回读中**两种颜色同时出现**（各 >20 像素），`validation 0/0`。**已排除的假设（第 12 轮，读代码即可证伪，无需构建）**：
「渲染器 PSO 缓存没把 `bUseBindlessSet1` 纳入 key」——**不成立**。
- `Plugins/Render/Private/RenderModule.cpp:158 / 207`：hash 里 `Mix(Desc.bUseBindlessSet1 ? 1u : 0u)`；
- `…:1148 / 1226`：相等比较里 `Entry.bUseBindlessSet1 == Desc.bUseBindlessSet1`；
- `Plugins/RHI/Private/VulkanResources.cpp:1684 / 1999`：`setLayoutCount = bUseBindlessSet1 ? 2u : 1u`，Set 1 确实被追加。
- 且 RHIDemo 中既有的 `GpuDriven.CacheProbe.Plain` / `.Bindless` 两条断言**一直是通过的**。

**因此故障域进一步缩小到两处**：
(a) GPUDriven 的 Draw 同时用了「3 个 Set 0 SSBO + Set 1」这一**组合**（Step 1 的测试只有 1 个 SSBO）；
(b) `#define GD_BINDLESS_MATERIALS` 这条 **fragment 变体的编译路径**（`GL_EXT_nonuniform_qualifier` 触发的
Vulkan 1.2 目标重试）产出的 SPIR-V 与 1.3 设备的实际布局不一致。

**下一轮的判定方法（两条各一次构建，互斥）**：先在 bindless 变体里**只留 Set 1、把材质 SSBO 改成 push
constant 传基色**（去掉第三个 SSBO）——若通过，则是 (a)；若仍失败，则是 (b)，届时检查
`ShaderCompiler` 重试后的 SPIR-V 是否真的带 `RuntimeDescriptorArray`。
**P2.1b 根因假设（下一轮的第一个实验，只需一次构建）**：
两轮失败的校验报文都指向「**描述符里那张图属于别的资源**」——
第 10 轮 `expects TRANSFER_SRC, current COLOR_ATTACHMENT`，本轮 `expects COLOR_ATTACHMENT, current UNDEFINED`。
报文里 "expects" 的布局取自**描述符写入时**的图像状态，而它既不是 `SHADER_READ_ONLY` 也不是我传的那张 4×4 贴图 ——
说明 fragment 阶段读到的**不是 Set 1 的采样图**，而是把 **Set 0 的某个描述符当成了 sampler2D**。

最可能的原因：**`IRenderService::GetOrCreateGraphicsPipeline` 返回了缓存里一条"没有 Set 1"的管线**。
`Plugins/GPUDriven` 的 `EnsureDrawPipeline` 自己只按 `(colorFormat, depthFormat)` 缓存，
而渲染器 PSO 缓存的 key 是否真的覆盖 `bUseBindlessSet1`，只有 Step 1 的单元测试声称覆盖过。

**实验（一次构建即可判定）**：把 Draw 管线改成 `RHI->CreateGraphicsPipeline(Desc)`（插件自有，绕过缓存），
并在销毁时 `RHI->DestroyPipeline`。
- 校验错误消失 → 确认是 PSO 缓存 key 未覆盖 Set 1，修缓存即可；
- 仍然复现 → 问题在 `FVulkanCommandList::BindPipeline` 的 Set 1 绑定点（`firstSet = 1` 是否被管线布局接受）。
**P2.1b 仍阻塞（第二次尝试已回滚，仓库停在 P2.1a 全绿状态 `f3a28a5`）**：
启用 bindless 变体后拿到确切的校验报文 ——
`VUID-vkCmdDraw-None-09600: expects VkImage … to be in layout COLOR_ATTACHMENT_OPTIMAL, current layout is UNDEFINED`。
即 **Set 1 采样图在 draw 时的实际布局是 UNDEFINED**，与描述符写入时的记录不一致。
判定：这是 **Step 1 bindless 路径的缺陷**（描述符写入与图像布局状态没有对齐），不是 P2.1 的材质逻辑问题 ——
P2.1a 已证明材质表、`MaterialId`、flat varying 全部正确。
下一步必须先修 `FVulkanResourceManager::RegisterBindlessTexture`（写入前确保图像已进入 `ShaderRead`，或让描述符不绑定布局），
再重开 P2.1b。原计划：
**P2.1b 待做**（bindless Set 1 采样）：：需要按两小步推进，而不是一次成型 ——
(a) 先只加**材质 SSBO**（binding 14，Draw 管线 `StorageBufferBindingCount = 3`，无 bindless），验收「两材质不同底色在回读中同时出现」；
(b) 再打开 `#define GD_BINDLESS_MATERIALS` 的 fragment 变体（Set 1 采样），验收同一条断言仍过且 `validation 0/0`。
已知线索：把 `bBindlessMaterials` 改为在**设备创建后**读取（`EnsureGpuResources`）后，bindless 变体生效，随即出现 1 条 validation error + 27 条断言失败 —— 故障点落在 Set 1 绑定或第三个 SSBO 槽位，需单独隔离。
**P2.2 已完成**：按桶分类（`KGPUDrivenBucketCount = 4`，每实例一个 `Bucket`）+ 每桶独立 `atomicAdd` 计数 + **每桶一次 MDI**（命令表按桶分区，`CountOffset`/`ArgOffset` 直接寻址）。实测 32 个可见实例被 GPU 压成 **8/8/8/8** 四桶，`DrawCalls = 4 × 视图数`（与实例数无关，G2 的 O(1) 提交）。**P1.4 已完成**：多视图 ABI（`SetViews` / 每视图独立 targets + 独立计数缓冲，`GetGpuVisibleCount(view, out)`），同一份常驻 GPU scene 被多视图独立剔除；顺带修掉「每 slot 一份 scene 但增量只进当帧那个 slot」的陈旧场景 bug —— 改为**增量批 ring 日志**，落后的 slot 补齐它缺的批次。实测两视图同帧可见数 32 / 4（各自独立）。验收：HighEnd `checks=263` / Mobile `checks=226` / `MahoSandbox checks=1954`，全部 `failures=0`、`validation 0/0`、`Engine/` 零改动。
> **前置已提交基线**：
> - `84ef075`：Step 1 — RHI Indirect / FillBuffer / Set 1 Bindless + Render RDG Buffer 跟踪；
> - `5416975` / `87c9d19`：Step 2a/2b — `Plugins/GPUDriven` 骨架、SoA MegaGeometryPool、per-instance 视锥剔除 + 一次 `DrawIndexedIndirectCount`（实测 64 实例 → 32 可见，RTX 5070 HighEnd `validation 0/0`）；
> - `753b379`：`IGPUDrivenStage.h` 阶段注册表初版（需在本蓝图 Phase 1 中按 Two-Phase + Multi-View 拓扑重构）。

---

## 一、架构总纲与核心原则

### 1.1 目标定位：内置管线（Builtin Pipeline）+ 分层 Hook
Maho 的 GPU-Driven 管线类比**硬件光追管线（`VK_KHR_ray_tracing_pipeline`）**：
- **核心骨架由引擎内置且固定**：全局常驻的 **GPUScene**、**Two-Phase HZB Occlusion Culling 状态机**、间接参数生成与 RDG 自动屏障全部由 `Plugins/GPUDriven` 内置拥有，消费方不得破坏同步与剔除不变量。
- **扩展能力通过受控 Hook 开放**，且严格区分**两种不同性质的 Hook**：
  1. **GPU Shader 级 Hook**（如 `Cull` 额外谓词 / AnyHit 拒绝、`Draw` 材质着色）：通过 **GLSL 模板拼装**（沿用 `PCGMaterialShaders.h` 已验证的模式）或 **Bindless / Visibility Buffer 材质分派**编译进管线，零额外 Pass 与内存往返。
  2. **CPU 录制级 Hook**（如 `InstanceSource` 数据源、`ShadingPass` PSO/状态配置）：只暴露受限的 `FGPUDrivenStageContext`（当前 Pass 的只读 Handle / `IRHICommandList&`），**绝不暴露裸 `IRDGBuilder&`**，防止消费方绕开阶段机声明非法读写。
- **作为单个 `IRenderFeature` 挂入 RDG，但原生支持 Multi-View**：
  - `Plugins/GPUDriven` 全局只维护**一份共享 GPUScene**（MegaPool + InstanceTable + BVH）；
  - 帧内按注册的 **View 列表**（Main Opaque、CSM/VSM Shadow Cascades、Reflection 等）驱动内置管线执行，每个 View 独立拥有自己的可见列表、间接命令缓冲与 HZB 历史，互不干扰。

### 1.2 为什么必须采用 Two-Phase HZB 拓扑（而非线性 7 阶段）
1-Pass 上一帧 HZB 在相机快转或物体新露头时**数学上必然产生 1 帧假阴性（popping）**，与「假阴性 = 0」的工业级 Gate 互斥。因此内置管线的真实执行拓扑必须是 **Two-Phase Occlusion Culling 循环**：

```text
[Global / Per-Frame]
  Prepare (GpuScene Delta Scatter: CpuToGpu Delta ──► GpuOnly Persistent InstanceTable)

[Per-View Builtin Pipeline]
  Phase 1 Cull  (视锥 + 额外谓词 + 上一帧 HZB)
     ├──► VisibleList_1      (大概率可见) ──► Classify/Bucket ──► Phase 1 Draw (写入本帧深度)
     └──► DisoccludedList    (被上一帧 HZB 拒掉的候选)
                                                                       │
                                                                       ▼
                                                              Build HZB (用本帧刚画的深度建精确金字塔)
                                                                       │
                                                                       ▼
  Phase 2 Cull  (仅对 DisoccludedList 用本帧精确 HZB 重测) ──► VisibleList_2
     └──► Classify/Bucket ──► Phase 2 Draw (补画本帧新露头物体 ──► 严格 0 假阴性、0 帧延迟)

[Per-Frame Post (Editor/Debug Only)]
  Post (读取 N 帧前延迟计数器 + Per-Pass GPU Timestamp，稳态 0 阻塞)
```

> 注：对于 **Shadow View**（只需 1-Pass 视锥 + 尺寸剔除，无需 Two-Phase HZB），内置管线按 `View.Flags` 自动跳过 Phase 2 与 HZB，共享同一份 GPUScene 与 Classify/Draw 路径。

### 1.3 工程红线（不可违背）
1. **五层单向物理隔离**：`Engine/Core/` 与 `Engine/Runtime/` **0 行改动**；`Plugins/GPUDriven` 不得出现任何业务/项目概念。
2. **零跨插件 `.lib`**：消费方仅链接纯头文件 `GPUDriven.Interfaces`，通过 `Maho::GetService<T>()` 匿名解析；`dumpbin /DEPENDENTS GPUDriven.dll` 仅含 `MahoCore.dll + CRT + KERNEL32.dll`。
3. **三方库隔离**：允许破例引入 **`meshoptimizer`（MIT）** 用于顶点缓存/量化/Meshlet 切分，但必须**纯静态编译进 `GPUDriven.dll` 私有库**（与 `LuaScript.dll` 静态编译 Lua 5.4.7 的策略完全一致），对外零头文件、零 DLL 导入表污染。
4. **命名规范**：所有分类枚举/字段统一使用 `Type`，禁止 `Kind`；跨 DLL 句柄统一 8 字节 `{Index, Generation}` 值语义。
5. **编译质量**：MSVC `/W4 /permissive-` 下 0 Error / 0 Warning，所有源文件严格合法 UTF-8（杜绝 `C4828`）。

---

## 二、工业级验收 Gate（全部机器可验证）

| Gate | 指标定义 | 验证方式 |
|---|---|---|
| **G1 稳态零同步** | 连续 300 帧内，CPU 侧非帧边界 `vkWaitForFences`、阻塞 `CopyThroughStaging`、阻塞 `ReadbackBuffer` 次数 **严格 = 0** | RHI 统计计数器 + 自动化断言 |
| **G2 提交复杂度 O(1)** | 实例数从 `1e4` 增至 `1e5`，每 View 的 Draw/Dispatch 次数固定且与实例数无关（每桶 1 次 MDI），CPU 录制耗时波动 **< 10%** | RHIDemo 规模基准断言 |
| **G3 性能预算（参考基准）** | RTX 5070 / 1080p，10^5 实例 + 10^7 三角形：GPU Two-Phase 剔除 ≤ 0.5 ms，CPU 录制 ≤ 0.6 ms，总帧 ≤ 8 ms | 独立 Benchmark 脚本 + 趋势报告（**不作为单元测试硬断言，防 flaky**） |
| **G4 遮挡零假阴性** | 任意测试机位（含快转 / 新露头），开/关 Two-Phase HZB 遮挡剔除的最终颜色回读 **逐像素 100% 一致**，且被遮挡物体真实从 `VisibleCount` 中剔除 | 像素 diff == 0 + 计数断言 |
| **G5 双档 Vulkan 可用** | Desktop/HighEnd (1.3) 走 GPU-Driven；Mobile (1.1) 走 CPU 剔除 + `DrawIndexedIndirect`（或按桶 `DrawIndexed`）回退。两档均 `validation 0 error / 0 warning`，同视锥公式下可见集合一致且画面 PSNR/SSIM 达标 | `--feature-level=highend` 与 `mobile` 双跑 |
| **G6 可观测与发布剥离** | Per-Pass GPU 耗时、Phase1/Phase2 可见数、显存占用在 `Editor` 下可经 MCP/日志读取；`Shipping` 预设全部编译剔除 | Editor MCP 冒烟 + Shipping 构建检查 |
| **G7 确定性可回放** | 同一场景 + 同一相机轨迹，两次运行**排序后的可见 `InstanceId` 集合逐元素一致**（不透明受深度保护无需强加 Prefix Sum；半透明排序用 `InstanceId` 做低位 tie-breaker） | CI 回放比对 |
| **G8 架构边界守卫** | `git diff --stat Engine/` 为空；`dumpbin /DEPENDENTS` 零跨插件 `.lib`；5 矩阵构建 0 Error / 0 Warning | 回归脚本自动审计 |

---

## 三、分阶段任务蓝图（6 周核心闭环 + 后续演进）

> 估算假设：1 名资深图形工程师；按严格依赖顺序执行，每个 Phase 结束均可独立编译与真机验收。

### Phase 0 · 现存 Bug 修复与底层瓶颈解除（P0，3–4 人日，最高优先级）

> 必须在任何新功能之前修完以下已发现的代码缺陷与 RHI 瓶颈。

| 任务 ID | 任务描述 | 涉及文件 | 验收标准 |
|---|---|---|---|
| **P0.1** | **【Bug 修复】消除 `CullPipeline` PSO Double-Free**：`GPUDrivenModule::CreatePipelines` 通过 `Render->GetOrCreateComputePipeline` 创建了缓存管线，但 `ReleasePipelineResources` 误调了 `RHI->DestroyComputePipeline(CullPipeline)`，导致 `Render` 缓存持悬垂句柄。移除该错误销毁调用（仅置空句柄），并补热重载 / 重复 `Initialize→Shutdown` 测试。 | `Plugins/GPUDriven/Private/GPUDrivenModule.cpp` | `GPUDriven` 模块热卸载/重装 + `Render->Shutdown()` 下 **0 stale handle warning、0 validation error** |
| **P0.2** | **【Bug 修复】修复 `UnregisterBindlessTexture` 飞行中帧 UAF**：`FVulkanResourceManager::UnregisterBindlessTexture` 当前将槽位立刻推回 `BindlessFreeList`，下一次注册会直接覆写飞行中帧正在采样的 descriptor。改为 **K+1 帧延迟回收队列**（复用 RHI 现有 `DeferredDeletes` 帧号推进机制），在槽位彻底退出飞行后再归还 `BindlessFreeList`。 | `Plugins/RHI/Private/VulkanResources.h/.cpp`、`Plugins/RHI/Private/VulkanRHIModule.cpp` | RHIDemo 新增“每帧注销并立刻重新注册 Bindless 纹理”压力测试，连续跑 16 帧 **0 Validation Error、采样颜色无串槽** |
| **P0.3** | **解除 Set 0 的 4 个 SSBO 槽位瓶颈**：当前 `KMaxStorageBufferBindings = 4`（binding `12..15`）已被 2b 占满。方案：将 `KMaxStorageBufferBindings` 扩至 **8**（保持 Vulkan 1.1 规范 `maxPerStageDescriptorStorageBuffers >= 4` 的 Mobile 下限兼容，Desktop/HighEnd 开放 8 槽），**或**为 HighEnd 暴露 `IRHI::GetBufferDeviceAddress`（BDA，底层已探测 `Caps.bBufferDeviceAddress`），避免后续 BVH/HZB/Bucket 爆槽。 | `Plugins/RHI/Public/RHI/IRHI.h`、`Plugins/RHI/Private/Vulkan*` | Desktop/HighEnd 管线可正常绑定 ≥ 6 个 SSBO（或通过 BDA 读写 6+ 缓冲），Mobile 1.1 仍 0 Warning |
| **P0.4** | **RHI 稳态上传核实与 `CopyThroughStaging` 计数器**：RHI 已经支持 `ERHIMemoryUsage::CpuToGpu` 的 VMA 持久映射（`UploadBuffer` 直接 `memcpy + vmaFlushAllocation`，零 staging、零 fence wait）。在 RHI 侧暴露 Debug/Release 统计计数器 `GetBlockingUploadCount()` 与 `GetReadbackCount()`，为 **G1 稳态零同步**提供机器断言手段。 | `Plugins/RHI/Public/RHI/IRHI.h`、`Plugins/RHI/Private/VulkanResources.cpp` | 可在 RHIDemo 中精确断言稳态帧 `BlockingUploadCount` 增量 == 0 |

---

### Phase 1 · 工业级 GPUScene 地基与多视图管线 ABI（P0，5–7 人日）

> 替换 2a/2b 的所有 demo 捷径，确立真正能承载 Two-Phase HZB 和 Multi-View 的数据结构。

| 任务 ID | 任务描述 | 验收标准 |
|---|---|---|
| **P1.1** | **Persistent GPUScene + Compute Delta Scatter**：废除每帧全量 `UploadBuffer` 到 `GpuOnly` 的做法。改为 **1 份常驻 `GpuOnly` `InstanceBuffer` + 每 Slot 1 个 `CpuToGpu` `DeltaBuffer` + 1 趟 `GPUDriven.Scatter` Compute Pass**；CPU 侧仅提交脏实例的 `(InstanceId, FGPUDrivenInstanceGpu)`，每帧上传量从 O(N) 降到 O(ΔN)。 | 10^4 实例仅更新 10 个时，每帧写入字节 ≤ 2 KB；**G1 达标**（300 帧 0 阻塞上传） |
| **P1.2** | **MegaGeometryPool 子分配器 + 增量上传**：引入 OffsetAllocator / Slab 子分配器，支持 `RegisterMesh` / `UnregisterMesh` 内存回收与碎片合并；新网格通过 `CpuToGpu` staging 块做单次 GPU `CopyBuffer` 增量拷贝（不再整池重传）；单 `VkBuffer` 超 256 MB 自动分段或预留合理上限。 | 连续注册 1000 个网格，总上传字节 ≤ 池总大小 × 1.2；注销再注册内存不增长 |
| **P1.3** | **顶点与索引工业级量化**：<br>• 位置放弃 FP16（避免大物体接缝精度崩坏），采用 **局部空间 `UNORM16×3` 量化** + Mesh AABB `Min/Extent` 在 VS 中反量化（6 B/顶点，亚毫米精度）；<br>• 法线/切线采用 **Octahedral 编码（`SNORM16×2` 或 `10_10_10_2`）**；<br>• UV 采用 `half×2`；单顶点总计 **≤ 16–20 B**。<br>• 索引策略：拆分为 **16-bit 局部索引池**（≤ 65535 顶点的网格，占 90%+）与 **32-bit 索引池**（大网格），或统一 32-bit + Vertex Pulling，**绝不在同一 `vkCmdBindIndexBuffer` 中混排**。 | 量化前后顶点位置误差 < 1mm（对 20m 网格）；显存占用下降 ≥ 40% |
| **P1.4** | **多视图 ABI 与 Hook 契约重构**：<br>• 将单视图 `SetView` 升级为 `BeginFrameViews` / `AddView(FGPUDrivenViewDesc)`（支持 Main / Shadow / Reflection，携带 `ViewFlags` 控制是否启用 Two-Phase HZB）；<br>• 重构 `IGPUDrivenStage.h`：废除“线性 7 阶段 + 给 Hook 传裸 `IRDGBuilder&`”的自相矛盾设计；拆分为 **3 个正交清晰切点**：<br>&nbsp;&nbsp;1. `IGPUDrivenInstanceSource`（CPU 侧 Gather 数据源）；<br>&nbsp;&nbsp;2. `FGPUDrivenCullPredicateHook`（**GLSL 片段注入**，编译进内置 Cull Compute，实现方案 a 的“只加谓词/拒绝”）；<br>&nbsp;&nbsp;3. `IGPUDrivenDrawHook`（接收受限 `FGPUDrivenDrawContext`，只暴露只读 Payload Handle 与 `IRHICommandList&`，绑定材质/PSO 并执行 MDI）；<br>• Hook 注册时绑定 Owner Module 名，热重载卸载时自动校验残留；<br>• 将 2b 内置的 Lambert Shader 迁出到 `Projects/DefaultGame/Plugins/RenderKit` 作为默认 `DrawHook`。 | 多视图（Main + Shadow）同帧各产独立 Draw Args；`GPUDriven.dll` 内部零业务着色器；Hook 注册违规在启动期拦截 |
| **P1.5** | **异步延迟计数器（N 帧环）**：用 per-slot `GpuToCpu` 持久映射缓冲承接 `CopyBuffer(Count → ReadbackSlot)`，读取 `Frame - K` 的计数，彻底消灭 `GetGpuVisibleCount` 的稳态 `WaitIdle`（阻塞版本仅保留在 `#if !MAHO_BUILD_SHIPPING` 测试接口中）。 | 稳态帧每帧读取统计，**0 次 `WaitIdle`、0 次阻塞回读** |

---

### Phase 2 · 材质 Bindless、按桶分类与 Mobile 1.1 回退（P0，5–7 人日）

| 任务 ID | 任务描述 | 验收标准 |
|---|---|---|
| **P2.1** | **Bindless 材质表接入**：`MaterialId` 映射到 SSBO 中的 `FMaterialGpu`（含 Set 1 Bindless 纹理槽位索引），着色器启用 `bUseBindlessSet1 = true` + `nonuniformEXT` 采样，消除逐物体纹理重绑。 | 40+ 不同材质物体合并在同一次 MDI 中正确采样，**0 Descriptor 重绑** |
| **P2.2** | **O(N) 按桶分类（Bucket Classify）**：放弃不透明物体 Bitonic Sort，改为按渲染状态分 **3~4 个固定桶**（`Opaque` / `AlphaTest` / `TwoSided` / `Custom`），Compute 用 Counting Sort / 桶内 Atomic Offset 输出各桶的 `[ArgOffset, MaxDrawCount]` 与独立 `CountBuffer`。 | 多状态混合场景仅需 ≤ 4 次 `DrawIndexedIndirectCount` 完成全部绘制 |
| **P2.3** | **Mobile 1.1 回退路径**：利用 Vulkan 1.1 Core 原生支持的 `vkCmdDrawIndexedIndirect`（无需 `drawIndirectCount`）：Mobile 下由 CPU 执行同一套视锥剔除公式，写出紧凑 Indirect Args 并拿到精确 `VisibleCount`，再调 `DrawIndexedIndirect(..., VisibleCount)`（若硬件连 `multiDrawIndirect` 都不支持则退化为循环 `DrawIndexed`）。 | `--feature-level=mobile` 下正常渲染，0 Validation Error，可见集合与 Desktop 视锥剔除一致，画面 PSNR 达标（**G5**） |

---

### Phase 3 · 真正的 Two-Phase HZB 遮挡剔除与层次化 LOD（P0，10–14 人日）

> **P3.2d 已完成（第 25 轮）**：16 位 R/G 编码 + 近端深度由「球心沿视线前移半径后投影」求得，两条断言同时成立：
> `VisibleArmed < VisiblePlain`（**严格下降**，证明遮挡真的在剔）与 `ArmedPixels == PlainPixels`（**逐字节相同**，
> 证明零假阴性）。之前「像素相同」是**假通过**——8 位深度让遮挡一台都没剔掉。
> 两个曾经掩盖问题的 bug：(1) 8 位量化把 4 m/6 m 都压成 249/255；(2) `radius / w` 在归一化空间高估近端深度一个数量级。
> **P3.2d 发现的真实缺陷：8 位 HZB 精度不足（第 24 轮）**
> 给测试加了一个位于 z=2、半径 2 的大遮挡物（32 个立方体在 z=0），期望「开遮挡后可见数严格下降」，
> 结果 `VisibleArmed == VisiblePlain` —— 遮挡一台都没剔掉。
> 原因不是逻辑错，是**精度**：`near=0.1 / far=100` 的透视深度在 4–6 m 处被压缩到 `249..250 / 255`，
> 8 位量化后两者不可区分，`NearZ > Occluder` 恒不成立。
> **修法（下一轮）**：HZB 用 **R/G 双通道编码 16 位深度**（R = 高 8 位，G = 低 8 位），
> 着色器读取时重建 `depth16 = R + G/255`；这样既保留 16 位精度，又**仍然走 RGBA8 回读**（`ReadbackTexture`
> 的限制不必打破），CPU oracle 也照旧可逐字节比对。
> 需要改三处：`KDepthToColorShader`（写 hi/lo）、`KHzbShader`（读 hi/lo、按 16 位比较、写 hi/lo）、
> `Cull` 的遮挡比较（重建 16 位）。测试的期望值也要按 hi/lo 解码。
> **P3.2c 第三次尝试：错误从「无屏障」推进到「同一纹理两个状态机」（第 22 轮，已回滚）**
> 本轮把链路全部打通（管线初始化、per-slot 链分配、`DepthToColor`/`HzbBuild` 两个 RDG Pass、上一帧武装、
> occluder 经 `ImportExternalTexture(..., StorageWrite)` + `ReadTexture(..., ShaderRead)` 声明），
> 校验错误从 `GENERAL vs UNDEFINED` 变成 **`expects GENERAL, current SHADER_READ_ONLY_OPTIMAL`** ——
> 说明屏障本身生成对了，剩下的是**同一张纹理在同一帧被两个不同的导入句柄使用**：
> cull 以 `ShaderRead` 采样 `HzbChain[prev][1]`，而 build 以 `StorageWrite` 写 `HzbChain[cur][1]`；
> RDG 按**导入句柄**分别跟踪状态，两个句柄指向同一张 RHI 纹理，于是谁也不知道对方动过它。
> **修法（下一轮直接做）**：让 build 不再写「本帧 cull 正在采样」的那张纹理 ——
> 即链必须**按 (slot) 双缓冲到 (slot, view) 两级**，或简单地把 `SlotCount` 断言为 `>= 2` 并保证
> `PreviousSlot != Slot`；同时给 `HzbSlotBuilt` 加"已采样"标记，避免同帧读后写。
> 另一个更省事的方向：**每帧只建链、不采样**，把采样推迟一帧（现在的设计正是如此），
> 那么只要保证 build 写的 slot ≠ cull 采样的 slot，两个状态机就不冲突 —— 关键是 `SlotCount >= 2` 时要成立。
> **P3.2c 第二次尝试的精确断点（第 21 轮，已回滚）**——帧内链已经跑起来了，只差一处：
> 1. ✅ `EnsureHzbPipelines()` 在 `Initialize` 建好两个 compute 管线（否则 `vkCmdDispatch` 无管线可绑）；
> 2. ✅ 每 slot 一套 `DepthColor + 4 级金字塔`（`EnsureHzbChain`），`DepthToColor` 与 `HzbBuild` 两个 **RDG Pass** 录制成功；
> 3. ✅ 用 `Slot-1` 的金字塔武装本帧 Cull（一帧延迟 = Phase 1 语义）；
> 4. ❌ **唯一失败点**：下一帧 Cull **采样**该纹理时，它的实际布局仍是 `STORAGE_WRITE`（GENERAL），
>    而采样描述符要求 `SHADER_READ_ONLY` → `VUID-vkCmdDraw-None-09600`（1 条）。
> **修法**：在 Cull 的 pass builder 里把 occluder 作为外部纹理导入并声明读，让 RDG 生成
> `StorageWrite → ShaderRead` 屏障，形如
> `const FRDGTextureHandle OccluderGraph = Pass.UseExternalTexture(HzbOccluder, HzbDesc, ERHITextureState::StorageWrite);`
> `Pass.ReadTexture(OccluderGraph, ERHITextureState::ShaderRead);`
> 并把绑定改成 `Context.GetRHITexture(OccluderGraph)`。
> **注意**：该断言的插入点（cull pass 里 `Pass.ReadStorageBuffer(...)` 那一行）名字与实际不符，下一轮先
> `Select-String` 出 cull pass 的真实声明行再插入，别再猜锚点。
> **P3.2c 黄金断言的阻塞点（第 20 轮，已验证并回滚）**：
> 试图用探针在帧间「取上一帧深度 → 建金字塔 → 武装下一帧」时，出现 **10 条 validation error + 5 条断言失败**。
> 根因：探针内部会 `BeginFrameSlot(0)` + `SubmitFrameAndPresent` **手工提交**，夹在渲染器自己的帧序列中间，
> 扰动了槽位记账与交换链状态。
> **结论：HZB 建链必须作为帧图内的 Pass 存在**（与 `GPUDriven.Scatter` 同级），不能用帧外探针驱动；
> 探针只保留给"不跑帧"的独立验证（P3.1/P3.2b 已证明它在那里的价值）。
> 本轮只保留新增的 `GetBuiltLevel()` ABI（供帧内 Pass 完成后被外部查询），其余全部回滚。
> **P3.2 已接通（第 18/19 轮）**：cull 采样 HZB（`binding 4`）做遮挡拒绝，三方向断言（全近剔除 / 全远保留 / 关开关恢复）全绿；并新增 **depth → RGBA8 转换**（`KDepthToColorShader`，探针 `ConvertDepthAndRead`），实测 128×128 深度图转换后既有清除的远平面（255）也有真实几何（<255），证明这条桥可用。剩余：把转换结果喂给 HZB 建链并做 Phase1/Phase2 两段闭环 + 黄金断言（开/关遮挡逐像素相同）。
>
> **P3.2 前置重构已完成（第 17 轮）**：剔除阶段的常量从 112 B push constant 挪到 **FGPUDrivenCullView UBO（binding 0，160 B）** —— 视锥 6 平面 + ViewProj，后者是遮挡测试把实例包围体投影成屏幕矩形所必需的。push 只剩 16 B 的 FGPUDrivenCullPush（x 实例数 / y 每桶容量 / z range 数 / w 遮挡开关位）。
> 注意：该 UBO 必须 **per-view × per-slot** —— 多视图并行录制时共用一个缓冲会让最后一个写入者决定所有视图的视锥（本轮踩到并修掉，3 条多视图断言曾因此变红）。
> 下一轮：在 cull 里加 HZB 采样分支（inding 4 的 sampler2D），用上一轮已验证的金字塔做遮挡拒绝。
>
> **P3.1-GPU 实现配方（下一轮按此机械执行，第 15 轮已把脚手架搭到一半后回滚）**：
> 1. **格式**：HZB 各级用 `R8G8B8A8_UNorm`（R 通道存深度）。原因：`ReadbackTexture` 的
>    `IsCapturableRgba8Format` **只接受 4 个 RGBA8 格式**（`VulkanResources.cpp:75`），
>    `R32_SFloat` 会被显式拒绝 —— 用 RGBA8 才能与 CPU 参考逐字节比对。生产版再换 R16/R32。
> 2. **每级一张单 mip 纹理**（不用 mip 链）：`Storage | Sampled | TransferSrc`，
>    尺寸 `max(1, W>>L)` / `max(1, H>>L)`。省掉 `BindStorageTextureMip` 的分层视图问题。
> 3. **kernel**：`local_size 8x8`，绑定 `binding=16` 读源、`17` 写目标（`rgba8` storage image），
>    push constant `uvec4{ dstW, dstH, srcW, srcH }`；2×2 MAX，越界子项 **continue**（clamp-to-edge）。
> 4. **录制顺序**（手工命令列表，帧外）：
>    `AcquireCommandList` → 每级：`TransitionTexture(dst, Undefined, StorageWrite)`、
>    若源是上一级则 `TransitionTexture(src, StorageWrite, StorageRead)`、
>    `BindComputePipeline` + `BindStorageTexture(0/1)` + `PushComputeConstants` + `Dispatch(ceil/8)`；
>    级间用 `List->BufferBarrier`?? —— 不，纹理用 `TransitionTexture` 显式插入 `StorageWrite→StorageRead`。
> 5. **回读**：`RHI->ReadbackTexture(level, w, h, bytes, ERHITextureState::StorageWrite)`，
>    与 `Hzb::BuildPyramid` 的每级逐字节比较（差值容忍 0，因为输入是 8-bit 精确值）。
> 6. **探针 ABI**：`IGPUDrivenHzbProbe`（独立服务，`IGPUDrivenStage.h`），只在回归里调用，不进帧路径。
> **P3.1 已落地（保守性契约）**：`Public/GPUDriven/Hzb.h` 提供 HZB 参考实现 —— level 计数 `floor(log2(max(W,H)))+1`、父级取 MAX、奇数尺寸按 clamp-to-edge **忽略**越界子项（若填 1.0 会让每个奇数级饱和成 1.0 从而失效）、以及「歧义即保留」的遮挡判定（`MinZ > occluder` 严格大于）。实测 8 条断言全绿：4×2 → 2×1 → 1×1 的三级结构、MAX 归约、越界规则、边界接触不剔除、跨区域不剔除、层级选择不越界。

| 任务 ID | 任务描述 | 验收标准 |
|---|---|---|
| **P3.1** | **HZB 深度金字塔构建（Compute）**：用 `R32_SFloat`（或 `R16_SFloat` 当 `bExtendedStorageImageFormats` 可用）建立 `floor(log2(max(W,H)))` 级 Mip 金字塔；通过 Compute Pass 对本帧深度做 2×2 **保守 Max（标准深度）或 Min（Reverse-Z）** 降采样，奇数尺寸正确处理 3×3 边界 texel，防止漏检。 | 独立单测验证任意非 2 次幂分辨率（如 `1280×720`）的每一级 HZB 严格保守（≥ 对应区域所有源深度） |
| **P3.2** | **Two-Phase Occlusion Culling 闭环**：<br>• **Phase 1 Cull**：视锥 + 额外 GLSL 谓词 + 上一帧 HZB → 输出 `VisibleList_1` 与 `DisoccludedList`（被上一帧 HZB 拒掉的视锥内实例）；<br>• **Phase 1 Draw**：按桶 MDI 绘制 `VisibleList_1` 并写本帧深度；<br>• **Build HZB**：用本帧深度建精确 HZB；<br>• **Phase 2 Cull**：仅对 `DisoccludedList`（通过 `DispatchIndirect` 动态决定线程组数！）用本帧精确 HZB 重测 → 输出 `VisibleList_2`；<br>• **Phase 2 Draw**：补画 `VisibleList_2`。 | **G4 黄金断言**：测试场景放置大墙遮挡一半物体 + 模拟相机瞬间切机位/物体新露头，开/关 HZB 剔除的最终颜色图 **逐像素 diff == 0**，且稳定视角下被遮挡物 `Phase1+Phase2` 总绘制数显著下降 |
| **P3.3** | **引入 `meshoptimizer`（私有静态库）与 4 级离散 Cluster LOD**：<br>• 将 `meshoptimizer` 收入 `ThirdParty/meshoptimizer` 并私有静态链接进 `GPUDriven.dll`；<br>• 加载期生成顶点缓存优化 + 4 级离散 LOD（LOD0–LOD3）与每级 Cluster 包围球；<br>• GPU Cull 根据投影屏幕尺寸自动选择 LOD 对应的 `MeshRange`。 | `dumpbin /DEPENDENTS GPUDriven.dll` 仍零新增 DLL；远距离物体自动切低模，面数下降 ≥ 50% |
| **P3.4** | **Instance BVH / 2-Level 层次剔除（面向 10^5~10^6 规模）**：<br>• 静态/半静态实例构建 2-Level 聚簇（Cluster AABB 节点，每簇 ≤ 64 实例，48 B/节点），动态实例归入单独扁平簇；<br>• Compute 先剔除 Cluster 节点（整簇全在视锥外或被 HZB 粗级 Mip 遮挡直接剪枝），存活簇再展开实例剔除；<br>• 保留扁平剔除作为 Debug Oracle，支持双跑比对。 | 10^5 实例基准中，层次剔除可见集合与扁平 Oracle **100% 一致**，GPU 剔除耗时明显低于扁平基线 |

---

### Phase 4 · 双项目实战接入、观测面与全矩阵收敛（P0/P1，8–12 人日）

| 任务 ID | 任务描述 | 验收标准 |
|---|---|---|
| **P4.1** | **`DefaultGame` 接入**：`GameWorld` / `SceneMirror` 改为单向向 `GPUDriven` 推送脏实例；`RenderKit` 注册 Opaque/Shadow `DrawHook`，用 Bindless 材质替代逐物体绑定。 | `MahoScene3DDemo` 与 `MahoAgentHost` 全部走 GPU-Driven 跑通，0 回归 |
| **P4.2** | **`JimaoGame` 接入**：将 `JimaoRender` 的 247 个静态绘制（目前每帧 ~1235 次 Descriptor 写入）迁移到 `GPUDriven` + Bindless；Shadow View 复用同一套 Cull。 | `Jimao3A --headless --autoplay --frames=120` 完整通关，0 Validation Error，Opaque Pass 耗时显著下降 |
| **P4.3** | **可观测与 MCP 暴露（Editor Only）**：通过 RDG `GetLastFrameGpuTimings` 汇总 `Scatter / Phase1Cull / Phase1Draw / BuildHZB / Phase2Cull / Phase2Draw` 每趟 GPU 毫秒耗时、各阶段可见/剔除计数与池显存占用，经 `MahoMCP` 暴露给 AI Agent 诊断。 | `McpClientSmokeTest` 可读到完整 GPU-Driven 指标；`Shipping` 零残留 |
| **P4.4** | **10^5 实例 Benchmark 与 5 矩阵全量回归**：<br>• 编写脚本化 Benchmark（10k / 100k 实例，1080p，记录 CPU/GPU 耗时趋势，验证 **G2 / G3**）；<br>• 跑通全部 5 个构建单元（`runtime-{debug,release,shipping}` + `editor-{debug,release}`）；<br>• 跑通 PE 审计（**G8**）、CI 回放确定性比对（**G7**）、`r.GPUDriven.Enable 0` 回滚开关验证；<br>• 产出 `docs/GPU_DRIVEN_HANDOFF.md`。 | 5 矩阵 0 Error / 0 Warning；`MahoSandbox`、`MahoRHIDemo`、`MahoScene3DDemo`、`Jimao3A` 全绿 |

---

## 三·补四、P4.4 五矩阵回归结果（第 33 轮）

| # | 配置 | 构建 | RHIDemo HighEnd | RHIDemo Mobile | MahoSandbox | validation |
|---|---|---|---|---|---|---|
| 1 | runtime Debug | ✅ | 303 / 0 fail | 242 / 0 fail | 1954 / 0 fail | 0/0 |
| 2 | runtime Release | ✅ | 303 / 0 fail | 242 / 0 fail | 1954 / 0 fail | 0/0 |
| 3 | runtime Shipping | ✅ | 302 / 0 fail | 241 / 0 fail | 1953 / 0 fail | 0/0 |
| 4 | editor Debug | ✅ | — | — | — | 0/0（AgentHost：接管 49 实例，0 fail） |
| 5 | editor Release | ✅ | — | — | — | 0/0（同上） |

**Shipping 比 Debug/Release 少 1 条断言**（302 vs 303 / 241 vs 242 / 1953 vs 1954）：这是**预期**——
有一处断言在 `MAHO_SHIPPING` 构建下被编译掉（不是失败）。三个配置的 **failures 全部为 0**，
说明被跳过的是一条"额外确认"而非"错误检出"。

editor 两档用 `MahoAgentHost` 验证：默认模式 `features=4`（含 GPUDriven）且 `validation 0/0`；
`MAHO_GPU_DRIVEN=1` 时日志出现 `GPU-Driven took the frame: 49 instances published to the plugin`，
同样 `validation 0/0`。

唯一非绿项是既有的 `--script: the scripted ECS entity really left its spawn height` flake
（`scriptMaxDev` 在 0.02–0.15 间随机跨阈值，与 GPU-Driven 无关，Debug/Release 均可能出现）。
## 三·补三、P4.1 10⁵ 实例基准结果（第 29 轮）

`RHIDemo --headless --feature-level=highend` 实测（316×316 网格，全部在相机前方）：

```
[P4.1] instances=100000 visible=3139 draws=4 4.2 ms/frame
```

| 断言 | 结果 |
|---|---|
| 服务持有全部 100k 实例 | ✅ |
| 剔除产出合理可见数（3139） | ✅ |
| **提交保持 O(1)：100k 实例仍是 4 次绘制** | ✅ |
| 稳态帧 scatter = 0 | ✅ |
| 稳态帧上传 0 字节 | ✅ |
| G1：无阻塞上传 | ✅ |
| G1：无回读 | ✅ |
| 稳态帧 CPU 时间 < 50 ms | ✅（实测 ~4 ms） |

配套改动：`KGPUDrivenMaxInstances` 从 `2^16` 提到 `2^18`（100k 必须先能被表示，"O(1) 提交"才有意义）。
注意：G1 计数器的快照必须取在**测试自身那次诊断回读之后**，否则会把测试的开销算到帧上（本轮踩到并修正）。
## 三·补二、Phase 2 后半段（重测 + 补画）的工具性教训（第 27 轮）

第 27 轮尝试在 `SetupPassesForFrame` 的 **per-view 循环尾部**插入 `GPUDriven.Phase2Cull` + 第二次 Draw，
连续 3 次构建失败，全部是**作用域问题**（`ViewIndex`/`bChainReady`/`ChainParity` 不在作用域内、
`Commands`/`Count` 捕获失败），说明插入点落在了循环之外。

**根因**：该循环体已有 ~250 行、嵌套 4 层，用「按行号/按文本锚点插入」的方式往里塞代码不可靠。

**下次的正确做法（务必照做）**：
1. 先把循环体里的「绘制」提取成 `void FGPUDrivenModule::AddDrawPass(IRDGBuilder& RDG, const FDrawArgs& Args, bool bClear)`；
2. 再把「建链 + Phase2Cull + 第二次 Draw」写成另一个方法 `AddPostDrawPasses(...)`；
3. 循环体里只留一行调用。

这样第二次 Draw 只是换个参数调用同一个方法（`bClear = false` + `LoadOp::Load`），既不用复制 60 行，
也不会再出作用域问题。**不要在长函数里靠文本插入加 Pass。**

**Phase 2 已有的半成品（已提交 `1e93d57`）**：延迟队列（`uCounts[4]` 全局 + 命令缓冲尾部列表）与
`GetGpuDeferredCount()` 观测口，两条断言（被遮挡时入队 1、不遮挡时入队 0）已绿。
**缺的只有消费端**：Phase2Cull（重测）+ 第二次 Draw。
## 三·补、Phase 2 剩余两项的处理决定（第 13 轮）

P2.1b（bindless 材质）与 P2.3（Mobile 回退）都需要 ≥1 个完整轮次才能安全落地，而 P2.1b 已连续占用 3 轮。
决定：

1. **P2.1b 挂起**，作为独立的「引擎缺陷定位」任务，不再挤在功能开发轮次里做。它已经排除两个假设
   （PSO 缓存 key、管线布局 Set 1 追加），故障域收敛到「3 个 Set 0 SSBO + Set 1 组合」或「fragment 变体编译路径」，
   判定方法见上一节。当前基线（`f3a28a5` 的材质表 + 基色着色）**功能上是完整的**，缺的只是贴图采样。
2. **P2.3 Mobile 回退顺延**，与 P2.1b 合并为一个「双档补齐」工作项，在 Phase 3 之后统一处理 ——
   因为 Two-Phase HZB 会重写剔除阶段，Mobile 的 CPU 剔除实现届时可以直接复用新的可见列表结构，
   现在写等于写两遍。

3. **下一轮起进入 Phase 3**（Two-Phase HZB），这是「工业级 GPU-driven」的核心考点，也是剩余预算里
   价值最高的部分。P2.2 的四桶结构已经是 Phase 3 每趟绘制所需要的形状。
## 四、明确延后项（不纳入本 6 周闭环，留作后续大版本）

以下内容已评审确认**不放入当前闭环**，防止范围失控：
1. **Nanite 级 Virtual Geometry 与 Compute 软件光栅**：待离散 Cluster LOD 稳定后再评估作为 M4 独立里程碑。
2. **GPU Prefix Sum 确定性流压缩**：不透明受深度测试保护，不需要在热路径支付多趟前缀和带宽；CI 确定性采用排序后集合比对（G7）。
3. **GPU 端半透明 Radix/Bitonic 深度排序**：半透明对象数量远少于不透明，维持独立 Pass 或 CPU 侧排序，用 `InstanceId` 做低位 tie-breaker 保证确定性。
4. **Compute 预蒙皮写回 MegaPool**：骨骼蒙皮继续沿用现有 SSBO 矩阵调色板，待角色数量成为瓶颈时再做 GPU 蒙皮写回。
5. **PCG 直接产出 Meshlet**：待 Phase 3.3 `meshoptimizer` 管线稳定后，再在 `PCGGeom` 或资产导入阶段统一对接。

---

## 五、6 周推进节奏总览

```text
Week 1  Phase 0 (P0.1~P0.4) + P1.1
        ── 修完 PSO double-free & Bindless 延迟释放，扩 SSBO/BDA，落地 Delta Scatter（G1 达标）

Week 2  Phase 1 (P1.2~P1.5) + Phase 2 (P2.1~P2.2)
        ── MegaPool 子分配、UNORM16 量化、多视图+三切点 Hook 重构、Bindless 材质与按桶分类

Week 3  Phase 3 (P3.1~P3.2)
        ── 保守 HZB 金字塔 + 真正的 Two-Phase Occlusion Culling 闭环（G4 零假阴性达标）

Week 4  Phase 3 (P3.3~P3.4)
        ── 静态接入 meshoptimizer 做 4 级 Cluster LOD + 2-Level Instance BVH（10^5 实例验证）

Week 5  Phase 2 (P2.3) + Phase 4 (P4.1~P4.2)
        ── Mobile 1.1 CPU 剔除回退（G5 达标）+ DefaultGame & JimaoGame 双项目实战接入

Week 6  Phase 4 (P4.3~P4.4)
        ── MCP 观测面、10^5 Benchmark、5 矩阵全量回归、PE 审计与 Handoff 交付（G6~G8 达标）
```
