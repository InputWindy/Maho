# GPU-Driven 管线交接文档

> 状态快照：2026-12-03，`main` 提交链末端为 P4.4 五矩阵回归。
> 这份文档的目的只有一个：**让下一个人能在不了解历史的情况下继续干活**。
> 所以它写的不是"我们做了什么"，而是「**什么东西现在可以依赖**」「**什么东西还是空的、从哪一行开始改**」。

---

## 一、一句话现状

GPU-Driven 管线已经在 **RHIDemo / MahoSandbox / DefaultGame(MeshFeature 经 AgentHost)** 三个宿主上跑通，
10 万实例下 **CPU 提交量恒为 4 次绘制**、稳态 **零上传 / 零回读 / 零 scatter**，
Two-Phase HZB 遮挡剔除有「严格下降 + 像素逐字节相同」双重断言，五矩阵（runtime ×3 + editor ×2）全部 `failures=0`、`validation 0/0`。

**未完成**的是四块功能（bindless 材质贴图、Mobile CPU 回退、cluster LOD、实例 BVH）与 JimaoGame 接入 —— 下面第五节逐条给了起点。

---

## 二、代码地图

| 文件 | 行数 | 职责 | 改动风险 |
|---|---|---|---|
| `Public/GPUDriven/IGPUDriven.h` | 383 | **纯值 ABI**（无 RHI 依赖）：实例/视图描述、量化编解码、材质无关的统计量 | 低（`static_assert` 会挡住尺寸漂移） |
| `Public/GPUDriven/IGPUDrivenStage.h` | 277 | **需要 RHI 的 ABI**：材质表、阶段钩子、HZB 调试探针 | 低 |
| `Public/GPUDriven/Hzb.h` | 196 | HZB 保守性契约（CPU 参考实现 + 单元可测的规则） | **低，但改动必须同步 GPU kernel** |
| `Private/GPUDrivenInternal.h` | 636 | GPU 布局（`static_assert` 锁定每一条记录尺寸）、池分配器、模块状态 | 中（布局改动 = 着色器改动） |
| `Private/GPUDrivenModule.cpp` | 2246 | 池、scatter、剔除、两段绘制、材质、HZB 链 | **高**：这是唯一的大文件 |
| `Private/GPUDrivenShaders.h` | 437 | 全部 GLSL 字符串（scatter / cull / phase2 / hzb / depth→color / VS / FS） | 中 |

**关键结构**（`GPUDrivenInternal.h`，尺寸由 `static_assert` 锁死）：

```
FGPUDrivenInstanceGpu   112 B   Model(64) + Tint(16) + Bounds(16) + uvec4{MeshRange,UserData,Bucket,MaterialId}
FGPUDrivenMeshRangeGpu   48 B   FirstIndex/IndexCount/VertexBase + Min(vec4) + Extent(vec4)
FGPUDrivenScatterEntry  128 B   uvec4{Index,...} + Model + Tint + Bounds + uvec4{MeshRange,UserData,Bucket,MaterialId}
FGPUDrivenMaterialGpu    64 B   BaseColor + Params(rough/metal/slot/flags) + Emissive + Reserved
FGPUDrivenCullView      176 B   Planes[6] + ViewProj + CameraPos      （UBO，不是 push constant）
```

**SSBO 槽位是硬约束**：Set 0 的 storage buffer 只有 4 个（binding 12–15）。当前分配：

| 用途 | cull | draw |
|---|---|---|
| 0 (12) | instances | instances |
| 1 (13) | mesh ranges | mesh ranges |
| 2 (14) | commands | materials |
| 3 (15) | counts（8 个 uint：4 接受 + 4 延迟） | — |

**再加新的 SSBO 前先想清楚**：要么复用 `commands` 缓冲的尾部（延迟队列就是这么做的），要么走 BDA（`GetBufferDeviceAddress` 已在 P0.3 暴露）。

---

## 三、必须遵守的契约（改代码前先读这几条）

1. **场景是 per-slot 的，增量必须补课**。`scene` 缓冲按环形槽分片，而 delta 只由产生它的那一帧写入。
   `BatchLog`（`GPUDrivenInternal.h`）记录最近若干批，落后的 slot 靠 `SlotSequence` 补齐。
   **删掉这个日志 = 换 slot 时场景退回几帧前**（P1.4 踩过）。
2. **并行录制路径上任何可变 GPU 缓冲都必须按 (view, slot) 分片**。cull 的 view UBO 曾经是 per-slot，
   多视图同时录制时互相覆盖（P3.2 踩过，三条多视图断言变红）。
3. **HZB 必须是 16 位精度（R/G 双通道）**，8 位在 `near=0.1/far=100` 下把 4 m 和 6 m 都压成 249/255，
   遮挡剔除会静默失效（表现为"黄金断言通过但一台都没剔"，P3.2d 踩过）。
4. **近端深度必须"把球心沿视线前移半径再投影"**，`radius / w` 在归一化空间高估一个数量级（同轮踩过）。
5. **HZB 链必须按帧奇偶双缓冲**，不能用环形槽：`FramesInFlight == 1` 时"上一帧的槽"就是"本帧的槽"，
   读和写落到同一张纹理，RDG 按导入句柄跟踪状态会打架（P3.2f 踩过）。
6. **遮挡判定用严格大于**（`Near16 > Occluder`），相等视为歧义 → 保留。假阴性只能来自"该保留的没保留"。
7. **GPU 上传的量化编解码必须与 GLSL 同源**：`QuantizePosition` / `EncodeOctahedralNormal` / `PackUV` 与
   `KVertexShader` 里的解码算术逐位对应，改一处必须改另一处。
8. **G1 计数器的快照要取在测试自身回读之后**，否则会把测试开销算到帧上（P4.1 踩过）。

---

## 四、可验证的能力清单（都有断言，不是"应该能跑"）

| 能力 | 断言位置 | 断言内容 |
|---|---|---|
| 常驻场景 + 增量 scatter | `RHIDemo` P1.1 | 更新被 scatter；所有 slot 追平后无更新帧 scatter 为 0 |
| MegaPool 子分配 | P1.2 | 追加网格只上传其字节；释放后窗口可复用 |
| 顶点量化 32→16 B | P1.3 | 往返误差 < 1 mm / < 1% / < 0.1% |
| 多视图 | P1.4 | 同一场景两视图独立剔除（32 vs 4） |
| 四桶分类 | P2.2 | 32 个可见实例被压成 8/8/8/8；`DrawCalls == 4 × 视图数` |
| 材质表 | P2.1a | 同帧出现两种材质颜色（回读按色相分类） |
| HZB 契约 | P3.1 | 级数/MAX 归约/奇数尺寸/边界不误杀 |
| HZB GPU 建链 | P3.1-GPU | 每级与 CPU oracle **逐字节相同** |
| 遮挡剔除 | P3.2 / P3.2d | 全近剔除、全远保留、关开关恢复；有真遮挡物时**严格下降** |
| 零假阴性 | P3.2c | 开/关遮挡，颜色目标**逐字节相同** |
| 延迟队列 | P3.2e | 被遮挡入队 1、不遮挡入队 0 |
| 两段闭环 | P3.2f | Phase2 重测 + 第二次绘制后仍全绿 |
| 10⁵ 基准 | P4.1 | 100000 实例 / 4 次绘制 / 0 scatter / 0 上传 / 0 回读 / ~4 ms |
| MCP 观测 | P4.2 | `inspect.gpu_driven` 返回实例/可见/绘制/上传/剔除率 |
| 项目接入 | P4.3 | DefaultGame 实测接管：49 实例、`validation 0/0` |

---

## 五、未完成的四件事（每件都给了起点）

### 5.1 Bindless 材质贴图（P2.1b）

**现状**：材质表（64 B SSBO）+ 每实例 `MaterialId` + `flat` varying **已工作**，只是没有贴图采样。
**当前代码状态（第 38 轮核实）**：`GPUDrivenModule.cpp:931` 是
`std::uint32_t FGPUDrivenModule::RegisterMaterial(const FGPUDrivenMaterialDesc&)`，**没有 Albedo 字段**；
`GPUDrivenShaders.h` 里**没有** `uBindlessTextures` / `nonuniformEXT`（bindless 变体已回滚）。
**起点**：`RegisterMaterial()` 加回 `Albedo`/`Sampler`，调 `RHI->RegisterBindlessTexture()` 把槽位写进
`Record.Params.Z`（`Params` 的 z 分量在布局里已预留，注释写着 "reserved for P2.1b"）。
**着色器**：`GPUDrivenShaders.h` 的 `KFragmentShader`，用 `#ifdef GD_BINDLESS_MATERIALS` 包住
`#extension GL_EXT_nonuniform_qualifier` + `sampler2D uBindlessTextures[]` + `texture(...nonuniformEXT(slot))` ——
**这个宏目前不存在，需要新建**。
管线侧 `Desc.bUseBindlessSet1 = caps.bBindless`（PSO 缓存的 key **已包含**这个 flag，验证过）。
**已知障碍**：启用后出现 `VUID-vkCmdDraw-None-09600`（采样图布局 `UNDEFINED`）。
最后定位到「**同一张纹理被两个导入句柄使用**」，与 P3.2f 的 HZB 双缓冲是同一类问题 —— 先按奇偶双缓冲思路排查。

### 5.2 Mobile（Vulkan 1.1）CPU 回退（P2.3）

**现状**：Mobile 档 `DrawIndexedIndirectCount` 是 no-op，测试显式断言"什么都不画"。
**当前代码状态（第 38 轮核实）**：`AddDrawPass()` 约第 1195 行是
`if (bIndirectSupported) { … DrawIndexedIndirectCount … }`，**else 分支并不存在**（第 35 轮的实现已回滚）。
所以这里不是"填空位"，是从零加一条 CPU 路径。

**第 35 轮已尝试并回滚**（记录实测结果，避免下一个人重跑）：
- CPU 剔除实现写完了（`AddDrawPass` 的 `else` 分支：复用 `FGPUDrivenCullView` 平面 → 写 `CpuCommandScratch`
  → `UploadBuffer` → `DrawIndexedIndirect`），编译通过、0 warning；
- 加了测试（建 128×128 目标 + 完整 view + 1 个实例 → 回读断言 `Lit > 50`），结果 **`read=1 lit=0`**；
- 补齐 view（第一次用的是未配置的 `View`，`ViewCount == 0` 导致插件一条 pass 都不录）之后**仍然 `lit=0`**。
- **未定位的下一步**：在 `SetupPassesForFrame` 里打印 `bResourcesReady / bPipelinesReady / HasWork() / ViewCount`
  四个门禁的实际值；最可疑的是 `bPipelinesReady`（`CreatePipelines` 在 1.1 上是否提前返回）。
**注意**：CPU 剔除**必须**复用 `FGPUDrivenCullView` 的同一份平面，避免两套数学。

### 5.3 Cluster LOD（P3.3）

**完全未开始**。计划中的形态：`meshoptimizer` 的 `meshopt_simplify` 生成 3–4 级 cluster，
每级一个 mesh range，剔除阶段按实例屏幕覆盖率选级。
**起点**：`RegisterMesh()` 旁边加 `RegisterMeshLOD(span<const FGPUDrivenMeshDesc>, float4 各级阈值)`，
`FGPUDrivenMeshRangeGpu` 加一列 `NextLodRange`；cull 里按投影半径查表。
**依赖**：需要引入 `meshoptimizer`（`ThirdParty/` 目前没有），这是唯一的外部依赖增量。

### 5.4 实例 BVH（P3.4）

**完全未开始**。当前剔除是每实例 O(1) 的平面测试，10⁵ 量级够用（实测 4 ms）。
BVH 的收益要到 10⁶ 才明显。**如果没到那个量级，不建议做**。
若要做的起点：`GPUDrivenInternal.h` 加 `FBvhNode`（64 B：AABB + 左右子/偏移），
构建放在 CPU（`RegisterInstance` 时增量插入或每帧重建），剔除着色器改成节点栈遍历。

### 5.5 JimaoGame 接入

**未做，但只差配置**。DefaultGame 的 `MeshFeature` 已经具备全部能力（见 4.3 的验证）。
JimaoGame 需要两步：
1. 在它的启动模块表里加 `"GPUDriven"`（对照 `Samples/AgentHost/Private/Main.cpp` 的 `Config.StartupModules`）；
2. 打开 `r.GPUDriven.Instances`（或在 headless 里设 `MAHO_GPU_DRIVEN=1`，
   读取点见 `MeshFeatureModule.cpp:611`）。
它的渲染特性是否叫 `MeshFeature` 需要确认——如果不是，复制 `PublishToGPUDriven()`
（`MeshFeatureModule.cpp:222`，约 90 行，自包含）即可；同文件 `:210` 的
`IsGPUDrivenRequestedByEnvironment()` 是环境变量钩子，复制时一并带上。

---

## 六、如何在一个新项目里接入（照抄即可）

```cpp
// 1) 链接（纯头文件，不引入 .lib）
target_link_libraries(YourFeature PRIVATE GPUDriven.Interfaces Render.Interfaces)

// 2) 启动模块里加 "GPUDriven"（必须在 Render 之后、你的渲染特性之前）

// 3) 每帧（在你原本画静态网格的地方）
Maho::IGPUDrivenService* Driven = Maho::GetGPUDriven();
if (Driven == nullptr) { return; }                       // 插件缺失 → 落回原路径
if (!Driven->IsInitialized() && !Driven->Initialize(131072u, 512u)) { return; }

Maho::FGPUDrivenMeshDesc Mesh{};
Mesh.Positions = ...; Mesh.Normals = ...; Mesh.UV0 = ...; Mesh.Indices = ...;
const std::uint32_t MeshId = Driven->RegisterMesh(Mesh);  // 每个网格一次

std::vector<Maho::FGPUDrivenInstanceDesc> Instances;
for (const auto& P : Primitives) {
    Instances.push_back({ .MeshId = MeshId, .Model = P.ObjectMatrix, .Tint = P.BaseColor,
                          .BoundsCenter = translationOf(P.ObjectMatrix), .BoundsRadius = 0.87f });
}
Driven->SetInstances(Instances);                          // 全量（首帧）或 UpdateInstances（增量）

Maho::FGPUDrivenViewDesc View{};
View.ViewProj = Perspective(FovY, Aspect, Near, Far) * Camera.ViewMatrix;
View.CameraPos = Camera.Position;
View.ColorTargetName = "Scene3DColor";                    // 必须已 CreateOrResizeRenderTarget
View.DepthTargetName = "Scene3DDepth";
Driven->SetView(View);
// 之后本帧不要重复绘制这批图元
```

`BoundsRadius` 必须是**包围球**半径（不是 AABB 半边长）：剔除和遮挡都用球。

---

## 七、跑回归的命令

```powershell
# 构建（五矩阵）
cmake --preset runtime && cmake --build --preset runtime-release  --parallel
cmake --build --preset runtime-debug    --parallel
cmake --build --preset runtime-shipping --parallel
cmake --preset editor  && cmake --build --preset editor-release --parallel
cmake --build --preset editor-debug     --parallel

# 三个宿主
build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend
build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile
build\runtime\bin\Release\MahoSandbox.exe
build\editor\bin\Release\MahoAgentHost.exe --headless --frames=6

# 项目接入的接管模式
$env:MAHO_GPU_DRIVEN="1"
build\editor\bin\Release\MahoAgentHost.exe --headless --frames=6   # 应出现 "GPU-Driven took the frame: N instances"
Remove-Item Env:\MAHO_GPU_DRIVEN
```

通过标准：三个宿主的 `failures=0`，且 `validationErrors=0`、`validationWarnings=0`。
`AgentHost` 的 `--script` 断言有已知 flake（`scriptMaxDev` 随机跨阈值），与该管线无关。

---

## 八、踩坑档案（按"症状 → 根因 → 修法"记录，全部真实发生过）

| 症状 | 根因 | 修法 |
|---|---|---|
| 换了环槽后可见数回到旧值 | 增量只进了当帧那个 slot | delta 批 ring 日志 + 每 slot 序号 |
| 多视图剔除结果互相污染 | cull 的 view UBO 是 per-slot 共享 | 改成 per-view × per-slot |
| 遮挡"通过"但一台没剔 | 8 位深度把 4 m/6 m 压成同一值 | R/G 双通道 16 位 |
| 去掉一个数量级的近端误差 | `radius / w` 不是深度梯度 | 球心沿视线前移半径后投影 |
| 采样图布局 `UNDEFINED` | 同一纹理两个导入句柄 | 按帧奇偶双缓冲 |
| `vkCmdDispatch` 无管线 | 管线只在探针里创建 | `EnsureHzbPipelines()` 在 Initialize 调用 |
| 100k 实例被截成 65536 | `KGPUDrivenMaxInstances = 2^16` | 提到 `2^18` |
| G1 断言误报 | 测试自身的回读被计入帧 | 快照取在回读之后 |
| 接管后黑屏 | `return` 无条件执行 | 只有 `PublishToGPUDriven` 成功才 `return` |
| 插件装了但 `GetGPUDriven()` 为 null | 宿主的启动模块表没列它 | 加进 `Config.StartupModules` |
| 项目没渲染 | 没人调 `Initialize()` | 首次发布时由项目初始化（容量由项目决定） |

---

## 九、性能与容量现状

| 指标 | 实测 |
|---|---|
| 100000 实例稳态帧 | **~4 ms** CPU、4 次绘制、0 上传、0 回读 |
| 实例记录 | 112 B/实例（含量化后的顶点已移出实例数据） |
| 顶点流 | 16 B/顶点（`UNORM16×4` 位置 + `SNORM16×2` 法线 + `UNORM16×2` UV） |
| 池扩展 | MegaPool 子分配，追加网格只上传新增字节 |
| 剔除 | 每实例 O(1) 平面测试 + 一次 HZB 采样；无 BVH |