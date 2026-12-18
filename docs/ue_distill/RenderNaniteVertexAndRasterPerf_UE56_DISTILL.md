# RenderNaniteVertexAndRasterPerf_UE56_DISTILL

> **用途**：面向 MahoEngine2 架构师的 UE 5.6 Nanite 顶点、分箱、软硬光栅、64-bit VisBuffer 与像素级延迟材质解码蒸馏报告。
>
> **范围**：只读 UE 5.6 源码；不修改 UE、Maho 业务源码，不运行编译；本报告只写入 `docs/ue_distill/` 这一份文档，不进入 VSM 实现。Maho 侧仅做源码走读与现有 A16 实测结果对照。
>
> **输入**：三份平行侦察结果（CPU 管线编排与资源流；Culling/Binning/Vertex Fetch；SW/HW Raster/VisBuffer/延迟属性插值），并回查了当前工作区中 A16 的深度/混合光栅实现与实测文档。
>
> **结论先行**：UE 5.6 的性能不是来自“更快的单条顶点指令”，而是来自**把成本从源三角形总量上移走**：屏幕误差 LOD 先减簇，双遍 HZB 再删遮挡，Cluster × Material Range 才进入 Binning，Binning 不碰顶点，SW 用组内共享缓存只处理唯一顶点，HW 每次顶点调用只处理一个角、Mesh/Primitive Shader 进一步只导出唯一顶点，最终只有 VisBuffer 的胜出像素才做属性解码与材质求值。

---

## 证据口径

正文使用四类标记，避免把设计建议写成源码事实：

| 标记 | 含义 |
|---|---|
| 【源码】 | 三份侦察实际读取的 UE 5.6 源码；行号均来自这些读取结果 |
| 【检索】 | 在指定目录中按符号/字符串检索得到的否定性或存在性结论 |
| 【Maho 实测】 | 当前 Maho A16 文档中的设备实测或源码事实，不是 UE 事实 |
| 【建议】 | 本文为 Maho 提出的改造方向，未经实现验证，不得冒充 UE 行为 |

**行号纪律**：下文所有 `Engine/...:行号` 均来自三份侦察已给证据；没有可靠行号的位置只写文件与符号，不补造行号。三份侦察之间冲突时，以“实际文件 + 更强证据 + 明确版本”为准，并在正文中注明校正。

---

## 1. 工业实践总览与模块入口索引

### 1.1 五条总览结论

1. **没有 `Vertex.Full` / `Vertex.Position` 预展开 Pass。** 主视图的 RDG 拓扑只有 `InitArgs → PrimitiveFilter → Instance/Hierarchy/Cluster Cull → Raster Binning → HW/SW Raster → ExtractResults`，加可选的两遍 HZB；`DrawGeometry` 的 Pass 列表中不存在顶点全量展开阶段（`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp:6407-6519`）。顶点只在 SW 组内缓存、HW 顶点/网格着色器和最终像素着色三处按需解码。
2. **分箱不是逐三角形，也不是逐 Cluster 一次 Draw。** 剔除按 Cluster 产生 SW/HW 两段可见列表；Binning 以 **Cluster × Material Range（必要时再切 Vertex-Reuse Batch）** 为条目；CPU 只对每个 Raster Bin 发一条间接绘制/计算，真正实例数由 GPU 写入的 indirect args 决定（`NaniteCullRaster.cpp:3364-3461, 3573-3613`、`Engine/Shaders/Private/Nanite/NaniteRasterBinning.usf:443-453`）。
3. **SW 的共享是“组内共享顶点”，不是全局预展开。** 固定功能 SW 把一颗 Cluster 的解码、变换后的顶点放入 `GroupVerts[256]`，三角形阶段只从 LDS 取三个角；像素可编程 SW 用 64 项滚动缓存按 32 顶点窗口补充（`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:263-268, 546-783`）。
4. **HW 的关键不是“索引顶点缓存”。** 经典 VS 路径是非索引的 384 顶点/实例，每个 VS 调用只解一个角，共享顶点会重复变换；Mesh Shader 才以每颗 Cluster 为组、只导出唯一顶点，Primitive Shader 通过 wave 内 `DeduplicateVertIndexes` 做同样的事（`NaniteRasterizer.usf:2050-2153, 2219-2438, 2450-2569, 2575-2624`、`NaniteDataDecode.ush:1075-1105`）。
5. **半透明不进入 Nanite 深度/可见性光栅；材质求值延迟到 VisBuffer 之后。** Nanite 只接受 Opaque/Masked（`Engine/Source/Runtime/Engine/Private/Rendering/NaniteResources.cpp:3152-3158`）。64-bit VisBuffer 只记录 `(cluster, triangle, depth)`，Opaque 固定功能材质在该像素的屏幕空间着色阶段才解码法线、切线、UV、顶点色并执行材质图（`NaniteVertexFactory.ush:44-46, 1000-1018`）。

### 1.2 C++ 侧入口索引

| 环节 | 入口 / 符号 | 已核实证据 | 职责与结论 |
|---|---|---|---|
| 主视图 Nanite 编排 | `FDeferredShadingSceneRenderer::RenderNanite` | `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp:1181-1441` | 建立 VisBuffer/Depth 上下文、配置两遍遮挡、逐 View 执行 `Create → DrawGeometry → ExtractResults`，之后导出深度并构建着色命令 |
| 主视图上下文初始化 | `InitRasterContext` | `NaniteCullRaster.cpp:6022-6121` | 决定 `EOutputBufferMode::VisBuffer` 与资源格式；调用 RasterClear |
| VisBuffer/Depth 清零 | `RasterClear` | `NaniteCullRaster.cpp:5950-6019`；fast clear 开关 5966-5968 | 只清可见性缓冲，不让 CPU 读回 |
| 主视图 Pass 拓扑 | `FRenderer::DrawGeometry` | `NaniteCullRaster.cpp:6152-6541`，另一重载 6152-6192 | 先剔除、再分箱、再 HW/SW 光栅；可选第二轮 HZB + 补绘；最后导出 |
| 两遍遮挡开关 | `CullingConfig.bTwoPassOcclusion` | `DeferredShadingRenderer.cpp:1283`；CVar 定义 `NaniteCullRaster.cpp:319-325`，自动关闭 3821-3825 | 主视图默认尝试开启；无上一帧 HZB 或 CVar 关闭时退化为单遍 |
| 实例/层级/簇剔除 | `InstanceHierarchyDriver` / `InstanceCull` / `NodeCull` / `ClusterCull` | `NaniteCullRaster.cpp:4320-4339, 4246-4522`；队列与间接参数 4272-4276 | 全部在 GPU 队列中 ping-pong，CPU 不做逐簇工作 |
| 安全光栅参数 | `CalculateSafeRasterizerArgs` | `NaniteCullRaster.cpp:4478-4522` | 夹住 SW/HW 两段可见列表边界，生成 `ClusterCountSWHW` / `ClusterClassifyArgs` |
| Binning 细粒度 Pass | `RasterBinInit → Count → Reserve → DepthBlock → Scatter → Finalize` | `NaniteCullRaster.cpp:5634-5643`；实现 4542-4813；子 Pass 4581-4808 | 按材质 Range 写 Bin，生成 GPU 侧间接参数；`RasterBinDepthBlock` 默认参与 |
| 硬件光栅提交 | `FDispatchContext::DispatchHW` | `NaniteCullRaster.cpp:3225-3467`；选择路径 532-569 | 每个 Raster Bin 一条 `DrawPrimitiveIndirect` 或 `DispatchIndirectMeshShader` |
| 软件光栅提交 | `FDispatchContext::DispatchSW` | `NaniteCullRaster.cpp:3469-3618`，具体 dispatch 3573-3613 | 每个 Raster Bin 一条 `DispatchIndirectComputeShader` |
| 硬件/软件异步重叠 | `ERasterScheduling::HardwareAndSoftwareOverlap` | `NaniteCullRaster.cpp:5576, 5703-5723` | 支持的平台上 SW 用 AsyncCompute 与 HW 并行；UAV 使用 `SkipBarrier` 减少同步 |
| 遮挡光栅与第二轮 | `AddPass_Rasterize` + 第二轮调用 | `NaniteCullRaster.cpp:6444-6454, 6458-6519` | 主轮后构建遮挡 HZB，再剔除、补画 Main 中因遮挡未进入的簇 |
| 结果导出 | `ExtractResults` | `NaniteCullRaster.cpp:6544-6560` | 导出可见性结果，不把几何量回读给 CPU |
| 着色 CPU 准备 | `Nanite::BuildShadingCommands` | `DeferredShadingRenderer.cpp:2335`；实现 `NaniteShading.cpp:445-557` | 只建立 CPU 命令表，不创 GPU Pass |
| 着色执行挂接 | `Nanite::DispatchBasePass` | `Engine/Source/Runtime/Renderer/Private/BasePassRendering.cpp:1866-1905` | 在 BasePass 内以 Compute 写 GBuffer |
| Visit Buffer 到深度/模板/velocity | `Nanite::EmitDepthTargets` | `DeferredShadingRenderer.cpp:1425-1434`；实现 `NaniteComposition.cpp:289-408` | 解析 VisBuffer 并写深度/模板/velocity；同时产出 `ShadingMask` |
| 着色分类 | `ShadeBinning` | `NaniteShading.cpp:1367-1649`；子阶段 1474-1638 | 全屏只做 Count/Reserve/Scatter 三段，压成 full-tile / loose-quad 列表 |
| 单 PSO 写 GBuffer | `ShadeGBufferCS` | `NaniteShading.cpp:1107-1365`；`ShadeBinning` 调用 1251-1362 | 一个 RDG Pass 内按可见材质 Bin 发间接 compute |
| 材质能力审计 | `IsOpaqueOrMaskedBlendMode` / `bHasUnsupportedBlendMode` | `NaniteResources.cpp:3152-3158`；`Engine/Source/Runtime/Engine/Public/Rendering/NaniteResourcesHelper.h:229, 268-271` | 只有 Opaque/Masked 可进入 Nanite；其余材质不被审计接受 |
| Proxy 级回退 | `IsValid(bAllowMasked)` / `GetSafeMaterial` | `Engine/Source/Runtime/Engine/Public/NaniteSceneProxy.h:82-85, 97-106` | 不支持的混合模式在收集阶段即排除/回退，不会进入 VisBuffer64 |
| CVar 到 GPU 的 LOD 尺度 | `UpdateLODScales` / `FPackedView.LODScales` | `NaniteShared.cpp:81-89, 124-125, 184` | 每 View 把 `MaxPixelsPerEdge`、`MinPixelsPerEdgeHW` 烘成 `LODScale`、`LODScaleHW` |
| 动态像素预算 | `PrimaryRaster.PixelsPerEdgeScaling` / `TimeBudgetMs` | `NaniteCullRaster.cpp:343-366, 410-443`；使用点 `DeferredShadingRenderer.cpp:1373-1380` | 可在不修改 CVar 的情况下逐 View 缩放 `MaxPixelsPerEdge` |
| NaniteStreamOut | `StreamOutData` | `NaniteStreamOut.h:41-44`；唯一调用 `NaniteRayTracing.cpp:575-588`；几何初始化 771-799 | 把未压缩 Nanite 数据传输给光追几何，不参与主视图 raster/shading |
| 流式请求 | 可见性输出的 streaming request | `NaniteCullRaster.cpp:3840, 4239`；帧前异步更新 `DeferredShadingRenderer.cpp:1665-1666, 2001` | 可见簇产生按需流式请求，不为“预展开顶点”额外拉取 |
| 材质像素求值中的 VT | `CalcMaterialParametersEx` | `Engine/Shaders/Private/MaterialTemplate.ush:4661-4672` | VT 采样/反馈属于材质像素求值，不是顶点阶段 |

### 1.3 Shader 侧入口索引

| 领域 | 文件 / 入口 | 已核实证据 | 关键事实 |
|---|---|---|---|
| 持久化 BVH 遍历 | `NaniteHierarchyTraversal.ush` | `Engine/Shaders/Private/Nanite/NaniteHierarchyTraversal.ush:210-240, 244-357` | 同一 shader 内消费节点与簇 job，节点优先以保护 BVH 关键路径 |
| 剔除公共数学 | `NaniteCullingCommon.ush`、`NaniteHZBCull.ush` | `NaniteCullingCommon.ush:200-228, 314-369, 371-377, 448-473`；`NaniteHZBCull.ush:39-107, 135-201, 195-201` | 近/远/全局裁剪、HZB 矩形、遮挡判定；空洞与远面按保守语义处理 |
| 簇 LOD 与 SW/HW 分流 | `NaniteClusterCulling.usf` | `NaniteClusterCulling.usf:145-154, 240-286, 288-338, 392-514, 627-659, 661-882, 759-762, 773-775, 852-879` | 投影误差决定是否继续下钻；通过后按簇写 SW 低端 / HW 高端列表 |
| Binning | `NaniteRasterBinning.usf` | `NaniteRasterBinning.usf:390-455, 480-738, 582-678, 679-737` | 只读 Cluster 头与材质 Range；不调用顶点位置解码、不乘实例/视图矩阵 |
| Binning 原子分配 | 同上 | `NaniteRasterBinning.usf:296-336, 338-387` | wave 内先合并再原子加，降低每 lane 原子冲突 |
| Binning 任务单位 | 同上 | `NaniteRasterBinning.usf:265-293, 409, 443-453` | HW 可程序化材质按 Vertex-Reuse Batch 再切；仍非逐三角形 |
| SW 固定功能光栅 | `NaniteRasterizer.usf` | `NaniteRasterizer.usf:61-65, 263-268, 698-783, 1877-1899` | 组大小 64；一颗 Cluster 一个 workgroup；256 项 LDS；每唯一顶点一次 |
| SW 像素可编程光栅 | 同上 | `NaniteRasterizer.usf:61-65, 276-378, 546-696` | 32 线程组；64 项滚动顶点缓存；DXC 下改用 wave shuffle 窗口 |
| HW 经典 VS | 同上 | `NaniteRasterizer.usf:2050-2153, 2575-2624`；参数 `NaniteDataDecode.ush:1095-1105` | 非索引 384 顶点/实例；每次 VS 调用只解码并变换 1 个角 |
| HW Mesh Shader | 同上 | `NaniteRasterizer.usf:2450-2569` | 一组处理一颗 Cluster；默认 `NumUniqueVerts=Cluster.NumVerts`，三角形只写索引 |
| HW Primitive Shader | 同上 | `NaniteRasterizer.usf:2219-2438`；去重 `NaniteRasterizationCommon.ush:136-215` | wave 内 dedup，只对唯一顶点调用 `CommonRasterizerVS` |
| 三角形 setup/覆盖 | `NaniteRasterizer.ush` | `NaniteRasterizer.ush:28-130, 132-300` | 8 位子像素、16.8/4.8 固定点边方程、top-left 规则、64×64 上限、自适应 scanline/迭代 |
| SW 公共写入 | `NaniteRasterizationCommon.ush` | `NaniteRasterizationCommon.ush:54-60, 302-359, 311-315, 333-341` | 统一 coverage/depth/mask；早深度后材质才运行 |
| VisBuffer 写入 | `NaniteWritePixel.ush`、`D3DCommon.ush` | `NaniteWritePixel.ush:20-35, 48-65, 79-95`；`D3DCommon.ush:122-125` | 低 32 位 PixelValue、高 32 位 DepthInt；一条 64 位无符号原子 max |
| 顶点工厂/延迟插值 | `NaniteVertexFactory.ush` | `NaniteVertexFactory.ush:30-46, 478-493, 624-720, 851-998, 1000-1018` | 材质参数从 VisBuffer 的胜出像素反查三角形与三个顶点 |
| 视差/裁剪式数据解码 | `NaniteDataDecode.ush` | `NaniteDataDecode.ush:813-826, 726-741, 860-885, 1075-1106` | VisPixel 解包、索引位宽、位置反量化、GPU 写 indirect args |
| 属性解码 | `NaniteAttributeDecode.ush` | `NaniteAttributeDecode.ush:86-160, 182-192, 421-442, 632-636, 724-851` | 材质 Range、UV、法线/切线、颜色、原始属性位流 |
| 着色掩码导出 | `NaniteDepthExport.usf` | `NaniteDepthExport.usf:83-91, 111-121, 143, 184-192, 216` | 只让 VisBuffer 的胜出像素进入 `ShadingMask` |
| 着色分类 | `NaniteShadeBinning.usf` | `NaniteShadeBinning.usf:213-305, 307-439, 505-560, 698-745, 754-760, 762-831` | 2×2 quad 投票、full-tile/loose-quad、每 Bin 预留与压实、indirect args |
| 延迟参数 | `ComputeShaderOutputCommon.ush`、`Barycentrics.ush` | `ComputeShaderOutputCommon.ush:180-183`；`Barycentrics.ush:13-26, 29-70, 97-153` | 逐可见像素的 `ShadePixel`；解析重心与导数，不依赖 ddx/ddy |

### 1.4 必须先纠正的前提

1. **“UE 先把可见簇展开成 Vertex.Position/Vertex.Full”不成立。** 主视图没有该 Pass；顶点位置只在 SW LDS、HW 顶点/网格着色器、最终像素属性解码处出现。
2. **“Binning 是逐三角形”不成立。** 循环单位是可见簇，导出单位是簇内连续材质三角形 Range；HW 可程序化顶点再按 Vertex-Reuse Batch 切。一个 128 面簇的 fast path 最多 3 个 Range，不是 128 条 face key。
3. **“SW 是 128 线程、128 个顶点缓存”不成立。** 5.6 的 `THREADGROUP_SIZE` 默认 64，像素可编程/体素路径为 32；固定功能 `GroupVerts` 是 256 项 `float3`，像素可编程滚动缓存是 64 项完整顶点。`NANITE_MAX_CLUSTER_TRIANGLES=128`、`NANITE_MAX_CLUSTER_VERTICES=256` 是上限，不是缓存槽位数。
4. **“HW 用索引顶点缓存/MS 复用”需要拆开说。** 经典 VS 是非索引的，每次调用只处理一个角，不依赖 GPU post-transform 索引缓存去“复用共享顶点”；Mesh Shader 是整簇导出唯一顶点，Primitive Shader 是 wave 内去重。把这两类 HW 路径混为一谈会误判 Maho 的优化方向。
5. **UE 不存在“8u 误差带把每个面按比例踢回硬件”的机制。** 唯一的 8 位是 `NANITE_SUBPIXEL_BITS=8` 的固定点网格，`NANITE_SUBPIXEL_DILATE=0` 默认关闭；SW/HW 选择是 Cluster 级的 `MinPixelsPerEdgeHW=32px` 策略加裁剪/材质 flag，不是逐三角形不确定性带。
6. **5.6 中不存在 `NaniteHierarchyAssembly`、`NaniteMaterialCulling.usf`、`NaniteShadingCommon.ush`。** 对应实现分别散布在 `NaniteCullingCommon.ush`/`NaniteVertexFetch.ush`、`NaniteClusterCulling.usf`、`NaniteShadeCommon.ush`。

---

## 2. UE 5.6 Nanite 完整顶点与光栅管线数据流

### 2.1 端到端流程（ASCII）

```text
  CPU: FRenderer::DrawGeometry
    |
    +--> RasterClear (fast clear 64-bit VisBuffer/Depth)
    +--> InitArgs
    +--> PrimitiveFilter
    |
    v
  GPU: InstanceHierarchyDriver
    InstanceCull
       |
       v
    NodeCull (BVH hierarchy, node jobs first)
       |
       v
    ClusterCull
       |  frustum / two-pass HZB
       |  LOD: ProjectedEdgeScale <= LODScale * MeshMinDeformScale * ... * MaxParentLODError
       |  leaf draw: ProjectedEdgeScale > LODScale * MeshMinDeformScale * ... * LODError
       |  HW rule: ProjectedEdgeScale < HWEdgeScale * |EdgeLength| * LODScaleHW
       |  clip / derivative / wave-size / material flag exceptions
       |
       +--> SW visible clusters: grow from low end
       +--> HW visible clusters: grow from high end
       |
       v
  GPU: RasterBinBuild (one 64-thread group per visible cluster)
       |  read FVisibleCluster + FCluster header
       |  iterate material ranges (fast path: <= 3 inline ranges)
       |  map each range to RasterBin
       |  optional HW vertex-reuse batch split
       |  write (VisibleClusterIndex, TriRange) per bin
       |  wave-coalesced atomics -> per-bin counts
       |
       v
  RasterBinFinalize
       |  write per-bin indirect args on GPU
       |  SW: ThreadGroupCountX = NumClustersSW
       |  HW VS: VertexCountPerInstance = 128*3, InstanceCount = NumClustersHW
       |  HW MS: ThreadGroupCountX = NumClustersHW
       |
       +---------------------------+----------------------------+
       v                           v                            v
  HW Rasterize                SW Rasterize                Tessellation (optional)
  - VS/Primitive/Mesh         - one workgroup / cluster    - patch split / dice / patch bins
  - classic VS: 1 corner/VS   - fixed function:
  - MS: unique vertices           GroupVerts[256] in LDS
  - PS: depth / mask              read 3 transformed corners
    and 64-bit VisBuffer write   - pixel-programmable:
                                  64-slot rolling cache
  - no material attribute        - 8-bit subpixel edge raster
    interpolation for Opaque     - writes same 64-bit VisBuffer
       |                           |
       +-------------+-------------+
                     |
                     v
             64-bit VisBuffer64
       low 32: (VisibleClusterIndex + 1) << 7 | TriIndex
       high 32: asuint(saturate(device depth))
       single unsigned 64-bit atomic max
                     |
                     v
  ExtractResults -> EmitDepthTargets / DepthExport
       |  reconstruct depth / stencil / velocity
       |  per winning pixel: ShadingBin = material bin
       v
  ShadingMask (only winning Nanite pixels)
       |
       v
  ShadeBinning: Count -> Reserve -> Scatter
       |  full-tile / loose-quad lists
       |  per-bin indirect args = ceil(elementCount / 32 or 64)
       v
  ShadeGBufferCS (one RDG pass)
       |  per visible material bin: indirect compute
       |  read VisBuffer64 at PixelPos
       |  decode triangle, fetch 3 vertices, barycentrics + analytic derivatives
       |  TDual Lerp attributes, material graph, VT sample/feedback
       v
  GBuffer / material outputs
```

两遍遮挡的闭环：

```text
  Prev-frame HZB
       |
       v
  Main ClusterCull  --->  visible clusters  --->  Main Rasterize
       |                                               |
       |  occluded clusters -> candidate lists         v
       |                                          current HZB build
       |                                               |
       +------------------> Post ClusterCull  <--------+
                            (same candidates)
                                   |
                                   v
                            Post Rasterize
                            (only newly visible clusters)
```

### 2.2 剔除与 LOD

- **实例级**：`InstanceCull` 在 GPU 侧过滤实例，可启用 GroupWork（`NaniteCullRaster.cpp:4337-4473`）。CPU 只提供 View/场景资源，不按实例回读。
- **层级级**：`NodeCull` 每个 BVH 层级一个 Pass，间接参数 ping-pong（`NaniteCullRaster.cpp:4256-4276`）。`ShouldVisitChildInternal` 用投影误差决定是否继续下钻；当父节点误差仍高于当前屏幕预算时继续，否则停止（`NaniteClusterCulling.usf:288-311`）。
- **簇级**：`ProcessCluster` 先做距离、裁剪面、可编程光栅距离，再 `SmallEnoughToDraw`，最后 `FrustumHZB`（`NaniteClusterCulling.usf:661-882`）。通过后写可见列表；被遮挡的簇不写，转入 `MainAndPostCandidateClusters` 供 Post Pass 复测（`NaniteClusterCulling.usf:780-782, 852-879`）。
- **LOD 误差**：`ProjectedEdgeScale` 来自包围球的保守投影（`NaniteClusterCulling.usf:240-286`）。节点下降用 `MaxParentLODError`；叶子可见性用 `ProjectedEdgeScale > UniformScale * LODError * LODScale`（`NaniteClusterCulling.usf:288-338`）。`MinLODError` 判定在 5.6 仍被注释（`NaniteClusterCulling.usf:300-305`）。
- **流式联动**：`Configuration.bUpdateStreaming` 开启时，剔除 shader 输出流式请求（`NaniteCullRaster.cpp:3840, 4239`）。因此可见簇的页面按需驻留，不会为了预展开而拉全量页面。

### 2.3 SW/HW 分流

- **第一次分流在 Cluster 级**：`SmallEnoughToDraw` 中，若 `ProjectedEdgeScale < HWEdgeScale * |EdgeLength| * LODScaleHW` 则置 `bUseHWRaster`（`NaniteClusterCulling.usf:313-338`）。`HWEdgeScale = InstanceData.NonUniformScale.w * Bounds.NodeMaxDeformScale`。
- **第二次修正在 Bin 级**：`ExportRasterBin` 根据材质 flag 强制/改写路径（`NaniteRasterBinning.usf:390-423`）：
  - `MinSupportedWaveSize < 32 && bPixelProgrammable` → HW；
  - `!bNoDerivativeOps` → HW，因为随机三角形的 SW lane 不能提供可靠 `ddx/ddy`；
  - `bDisplacement` → SW，并强制 `bUseBatch=true`；
  - `Cluster.bVoxel` → SW，且关闭 batch；
  - `bUseBatch = !bSoftware && bUsePrimOrMeshShader && (bForceBatching || bVertexProgrammable)`。
- **裁剪强制 HW**：近/远面或全局裁剪面相交时置 `bNeedsClipping`，随后 `bUseHWRaster |= Cull.bNeedsClipping`（`NaniteCullingCommon.ush:200-228, 371-377`；`NaniteClusterCulling.usf:773-775`）。SW 没有硬件裁剪支持。
- **平台强制/关闭**：`r.Nanite.ComputeRasterization=0` 时调度为 HardwareOnly 并置 `bForceHWRaster`（`NaniteCullRaster.cpp:3827-3831`）。`NANITE_RENDER_FLAG_FORCE_HW_RASTER` 也在 shader 中生效（`NaniteClusterCulling.usf:327-330`）。

### 2.4 Raster Binning 的精确工作单元

- 可见簇在剔除阶段已经按 SW/HW 双端写入，SW 从低端向上、HW 从高端向下，计数分开累加（`NaniteClusterCulling.usf:627-659`）。`CalculateSafeRasterizerArgs` 再夹住两段，避免区间重叠（`NaniteClusterCulling.usf:905-952`）。
- `RasterBinBuild` 以 `RelativeClusterIndex` 遍历；SW 列表中 `RelativeClusterIndex < SWClusterCount`，HW 列表从顶端反向索引（`NaniteRasterBinning.usf:547-573`）。
- Fast path 内联最多 3 个材质 Range，相邻同 Bin 且可合并时合并（`NaniteRasterBinning.usf:582-678`）。慢速路径读 Cluster material table，每个表项由 `DecodeMaterialRange` 得到 `TriStart / TriLength / MaterialIndex`（`NaniteAttributeDecode.ush:182-192`），最多 64 项（`NaniteDefinitions.h:33`、`NaniteDataDecode.ush:515-563`）。
- 每个 Bin 条目只写 `VisibleClusterIndex` 与 `(RangeStart << 16) | RangeEnd`（`NaniteRasterBinning.usf:443-453`）。三角形数量只在 Range 内表达，不是全局逐三角形 key。
- HW 可程序化顶点材质会把 Range 再切成 Vertex-Reuse Batch；batch 语义是“局部重用窗口”，不是逐三角形顶点解码（`NaniteRasterBinning.usf:265-293, 409, 443-453`）。

### 2.5 光栅、VisBuffer 与延迟材质

- **SW 固定功能**：`ClusterRasterize` 先从 `SV_GroupID` 得到可见簇，再预载该簇顶点到 `GroupVerts[256]`；随后每个线程处理一个三角形，边方程和覆盖全部在屏幕空间完成（`NaniteRasterizer.usf:698-783, 1877-1899`）。
- **SW 像素可编程**：64 项完整顶点缓存，窗口按 32 顶点补充；裁剪/遮罩/材质 flag 在光栅阶段按需求值，但早深度测试在材质前（`NaniteRasterizer.usf:546-696`；`NaniteRasterizationCommon.ush:333-341, 583-608`）。
- **HW 经典 VS**：`HWRasterizeVS` 用 `SV_VertexID / 3` 还原三角形，只对当前角调用一次 `CommonRasterizerVS`；PS 对非像素可编程材质只写 VisBuffer（`NaniteRasterizer.usf:2575-2624, 2648-2853`）。
- **HW Mesh Shader**：一组一颗 Cluster，`SetMeshOutputCounts(NumUniqueVerts, TriRange.Num)`，三角形只写顶点索引（`NaniteRasterizer.usf:2450-2569`）。
- **HW Primitive Shader**：每 lane 一个三角形，wave 内去重唯一顶点，由唯一顶点 lane 执行变换，三角形引用 lane 索引（`NaniteRasterizer.usf:2219-2438`）。
- **VisBuffer 竞争**：PS/SW 都写 `OutVisBuffer64`，`PackUlongType(PixelValue, DepthInt)` 后 `ImageInterlockedMaxUInt64`；高 32 位是深度，低 32 位是 `(VisibleIndex+1)<<7 | TriIndex`（`NaniteWritePixel.ush:20-35, 79-95`；`NaniteDataDecode.ush:813-826`）。
- **像素阶段**：`NaniteDepthExport` 只把可见且胜出的像素写入 `ShadingMask`；`ShadeBinning` 对 `ShadingMask` 的像素做 2×2 quad 投票和压实；`ShadeGBufferCS` 在最终材质 Bin 内读 VisBuffer，反查三角形并解码属性（`NaniteDepthExport.usf:83-91, 111-121, 143, 184-192`；`NaniteShadeBinning.usf:307-439`；`NaniteVertexFactory.ush:1000-1018`）。

---

## 3. 核心性能机制拆解：为什么 UE 5.6 不卡

### 3.1 零前置 `Vertex.Full`，零顶点级 VT 预取

【源码】`DrawGeometry` 的 Pass 只有 `InitArgs → PrimitiveFilter → Cull → Binning → Raster`，没有名为 `Vertex`、`Vertex.Position` 或 `Vertex.Full` 的展开阶段（`NaniteCullRaster.cpp:6407-6519`）。【检索】`Engine/Source/Runtime/Renderer/Private` 下按 `Vertex.Position|Vertex.Full` 检索无命中；`NaniteStreamOut` 的唯一调用点是光追（`NaniteRayTracing.cpp:575-588`），不是主视图。

顶点只在三个地方出现：

1. SW 组内共享缓存（每个唯一顶点在缓存窗口内变换一次）；
2. HW VS/MS 中按当前角或唯一顶点变换；
3. 最终胜出像素的属性反查（每个可见像素的三个角）。

因此没有“每个可见顶点都先写一份全属性”的显存往返，也没有“为每个顶点做一次 VT 预取”的 Pass。VT 的采样/反馈发生在材质像素求值：`MaterialTemplate.ush:4661-4672` 在 `CalcMaterialParametersEx` 中初始化 VT feedback 再执行材质图。Opaque 固定功能材质要到 VisBuffer 后的 Shade pass 才会触发；Masked/PDO 才在光栅阶段提前求 mask。

### 3.2 Cluster 级分箱：Binning 零顶点解码

UE 的 Binning 成本模型是：

```text
VisibleClusters
  x material ranges per cluster
  x material table entries
```

而不是：

```text
SourceTriangles
  x 3 vertex decodes
  x 3 matrix transforms
  x perspective divisions
```

证据链：

- `NaniteRasterBinning.usf` 的循环入口在 547-738，只读 `FVisibleCluster`、`FCluster`、material range 表，写 bin 表；该文件不调用 `DecodePosition`、`DecodeTriangleIndices`、`FetchTransformedNaniteVertex`，也不做 `LocalToTranslatedWorld` / `TranslatedWorldToClip` 或透视除法；它只需引入 `NaniteAttributeDecode.ush` 来解 Range/flag（`NaniteRasterBinning.usf:14, 480-738`）。
- Fast path 最多内联 3 个 Range（`NaniteRasterBinning.usf:582-678`）；命中该路径的 128 面簇只需要 1~3 条 Bin 记录，而不是 128 条。慢速路径仍按 Material Table 逐 Range 导出，范围仍受 64 个表项上限约束（`NaniteRasterBinning.usf:679-737`）。
- 每条 Bin 记录只带 `(cluster, triRange)`；HW programable 顶点再切 batch（`NaniteRasterBinning.usf:443-453`）。因此 Binning 的规模随**可见簇数和材质分段数**增长，不与源网格三角形总数线性相关。

对比 Maho A16：`KDepthBinGlsl` 的循环虽然以任务（簇）为单位，但循环体对每张面调用 `drRoute`（`KDepthBinGlsl.glsl:32-45`），因此其 Binning 成本包含每面的三顶点投影与透视除法。这是与 UE 最本质的差别之一：UE 的 Binning 是“元数据分箱”，Maho 的 Binning 是“几何判定 + 元数据分箱”。

### 3.3 SW Raster：LDS 共享顶点，每唯一顶点只解包变换一次

**固定功能 SW**：

- 组大小 `THREADGROUP_SIZE = 64`；`NANITE_VERT_REUSE_BATCH` 或体素时为 32（`NaniteRasterizer.usf:61-65`）。
- 一颗 Cluster 一个 workgroup；`GroupVerts[256]` 是 `groupshared float3`（`NaniteRasterizer.usf:263-268`）。每个线程按 `i += THREADGROUP_SIZE` 循环，只处理一个唯一顶点：解包、可选 WPO、实例变换、视图投影、写入 LDS（`NaniteRasterizer.usf:698-728`）。
- `GroupMemoryBarrierWithGroupSync()` 后，三角形阶段从 LDS 取三个角，只做三角形 setup 与 2D 覆盖（`NaniteRasterizer.usf:730-783`）。三角形阶段的顶点数据不含原始位流或矩阵乘法。
- 一颗满簇最多 128 三角形、256 顶点。朴素“每三角形独立解 3 个角”是 384 次角点变换；UE 是 `NumVerts ≤ 256`。若簇只有 128 个唯一顶点，正好 3×；若使用满 256 个顶点，则只省 1.5×；真实拓扑通常落在两者之间，不能把 3× 当固定收益。

**像素可编程 SW**：

- 32 三角形一波，64 项完整顶点缓存（两个 32 顶点窗口），`StoreVertexToLDS`/`LoadVertexFromLDS` 按 `Index & 63` 存取（`NaniteRasterizer.usf:276-378, 546-696`）。
- 若本波引用的最大顶点号超过已缓存数量，整组 32 线程协作补一批 32 个唯一顶点；两次 `GroupMemoryBarrierWithGroupSync` 保证填充可见（`NaniteRasterizer.usf:599-653`）。
- DXC 下为避免未使用 groupshared 数组引起的编译回归，改为两次 32-lane `WaveReadLaneAt` 窗口缓存，LDS 只保留 `PointSubpixelClip[64]`（`NaniteRasterizer.usf:553-555, 584-596, 623-629`）。因此“所有属性都常驻 LDS”不是无条件事实。
- 该路径需要完整属性是因为 Masked/PDO 要在光栅阶段求透明度；固定功能 Opaque 只需位置。

**复用窗口**与索引布局配合：三角形索引是 `BaseIndex + uint3(0, Delta0, Delta1)`，两个 delta 各 5 bit（`NaniteDataDecode.ush:726-741`），三角形顶点落在 32 顶点窗口内；`DeduplicateVertIndexes` 用 ballot/bitmask 找唯一顶点（`NaniteRasterizationCommon.ush:136-215`）。这既压缩了索引，也保证缓存局部性。

### 3.4 HW Raster：每次调用一个角；MS/Primitive 才做唯一顶点导出

| 路径 | 每个三角形的顶点变换 | 共享顶点复用 | 结论 |
|---|---|---|---|
| 经典 VS | 3 次，每次 VS 调用只处理 1 个角 | 无显式复用，且非索引绘制，不走 GPU post-transform index cache | 这是无 Mesh Shader 平台的回退，不是最优 HW 路径 |
| Mesh Shader | 每颗 Cluster 的唯一顶点各 1 次（≤256） | 整组共享输出顶点，三角形只写索引 | 5.6 最接近“每顶点一次”的 HW 路径 |
| Primitive Shader | 每唯一顶点 1 次 | wave 内 `DeduplicateVertIndexes` + lane 索引 | 受平台能力约束；非 vertex-programmable 时整簇导出 |

关键细节：

- 经典 VS 的每实例顶点数是 `NANITE_MAX_CLUSTER_TRIANGLES * 3 = 384`，实例数是 `NumClustersHW`（`NaniteDataDecode.ush:1095-1105`；`NaniteDefinitions.h:23-28`）。因为绘制是非索引的，不能把“共享顶点只算一次”归因于索引缓存。
- `HWRasterizeVS` 用 `SV_VertexID/3` 还原本角所属三角形，只对 `VertIndexes[VertexID]` 调一次 `CommonRasterizerVS`（`NaniteRasterizer.usf:2575-2624`）。一个 VS 调用内部**不会循环三遍**去算整颗三角形。
- Mesh Shader 调用 `SetMeshOutputCounts(NumUniqueVerts, TriRange.Num)`；默认 `NumUniqueVerts = Cluster.NumVerts`（`NaniteRasterizer.usf:2531-2534`）。TG=128 时每线程写两批，TG=256 时每线程一个顶点；所有顶点只导出一次（`NaniteRasterizer.usf:2553-2566`）。
- 5.6 的 HW VisBuffer 路径没有“片元再重算软件深度平面”。`NANITE_HW_RASTER_INTERPOLATE_DEPTH` 的 `DEPTH_ONLY` 只用于阴影深度：VS 导出 `ClipZW`，PS 用 `ClipZW.x / ClipZW.y` 重新算深度（`NaniteRasterizer.usf:59, 1932-1936, 2132-2134, 2657-2671`）；普通可见性路径直接使用硬件 `SV_Position`。这与 Maho 逐片元 `drPlaneZ` / `drHardwareZ` 的取舍不同。

### 3.5 半透明提前分流

【源码】Nanite 材质审计的 `IsSupportedBlendMode` 等价于 `IsOpaqueOrMaskedBlendMode`（`NaniteResources.cpp:3152-3158`）。审计结果进入 `bHasUnsupportedBlendMode`，并汇入错误标志（`NaniteResourcesHelper.h:229, 268-271`）；Proxy 只对可用材质生成 Nanite 数据，否则回退（`NaniteSceneProxy.h:82-85, 97-106`）。

因此半透明三角形：

- 不进入 Nanite 的深度/可见性光栅；
- 不写 64-bit VisBuffer；
- 不进入 Nanite Shading Bin；
- 由普通前向/半透明路径处理。

**Masked 是例外而不是透明例外**：Masked 仍在 Nanite 内，但会进入 pixel-programmable 路径，在光栅阶段按需计算 mask；Opaque 的完整属性仍延迟到 VisBuffer 后。Masked 的 `bPixelDiscard` 会被打包进材质 flags（`NaniteShading.cpp:559-576`），并由 shading bin 的材质求值处理。

### 3.6 SW/HW 接缝、精度策略，以及“8u 误差带”问题

**UE 的实际策略**：

- 统一网格：`NANITE_SUBPIXEL_BITS=8`、`NANITE_SUBPIXEL_SAMPLES=256`（`NaniteDefinitions.h:5-8`）。
- SW 顶点屏幕坐标 `floor` 吸附到 1/256 像素；三角形 setup 用 16.8/4.8 固定点边方程（`NaniteRasterizationCommon.ush:54-59`；`NaniteRasterizer.ush:28-43`）。
- 共用 top-left 填充规则：`saturate(Edge.y + saturate(1 - Edge.x))`，边缘修正只影响覆盖谓词（`NaniteRasterizer.ush:96-106`）。
- 将软件三角形限制在 64×64 包围盒，控制最坏覆盖（`NaniteRasterizer.ush:72-73`）。
- 可选子像素外扩宏 `NANITE_SUBPIXEL_DILATE` 默认是 0，注释明确它是“correct for mismatch with HW rasterizer”的开关（`NaniteDefinitions.h:8`）；默认不启用。

UE 择路是 Cluster 级的 32 像素策略：`r.Nanite.MinPixelsPerEdgeHW` 默认 32.0，注释是“triangle edge length in pixels at which Nanite starts using the hardware rasterizer”（`NaniteCullRaster.cpp:165-170`）；`LODScaleHW = ViewToPixels / MinPixelsPerEdgeHW`（`NaniteShared.cpp:81-89`）。它没有在 Binning 中逐面比较“浮点误差带”，也没有把每个三角形按 8u 不确定性重新路由。UE 的保证是：SW 与 HW 都落在同一 8 位子像素网格，共用 top-left；HW 可见性深度取硬件 `SV_Position`，SW 用解析深度平面；它不要求两个完全不同执行端对同一输入产生逐位相同的深度路径。需要精确比较的地方是覆盖归属与最终胜出身份，不是“每个面的深度都由同一段软件算术产生”。

**该策略的边界**：UE 的深度独占变体确实存在长窄三角形的人工插值精度问题（`NaniteRasterizer.usf:2658-2664` 记录了 UE-177564），所以 5.6 在可见性路径直接使用硬件 `SV_Position`，没有把软件平面当通用修正器。

**与 Maho 的差别**：

- 【Maho 源码】`KDepthRouteGlsl.glsl:22-65` 的 `drRoute` 用 8u 误差带估计“透除/缩放/偏移舍入”，任何角距半格不超过该带就判 `DR_SNAP`，保守交给硬件；单轴达到 4096 时整轴带宽达到半格，全部面走硬件。`KDepthRouteGlsl.glsl:24-32, 53, 62-64`。
- 【Maho 实测】A16 文档记录：在 193 个检查视图、11,328,244 个输入面中，6,918,627 面因“舍入不确定”进入硬件，占约 61.1%；另有 292,062 面裁剪/透除越域、15,730 面超过 64 像素（`docs/RENDER_HYBRID_RASTER.md:52`）。这是当前可核对的数据，**不是 83%**。
- 题设提到的“83%”在本次三份侦察及 A16 全量记录中没有对应数据，可能是另一场景、分辨率或历史版本。现象量级成立：在高分辨率下，保守带会让相当大的面比例走硬件；但请勿把 83% 当作跨场景常数。无论按本次可核对的 61.1% 还是按 83% 计，结论相同：**这是 Maho 自己选择的更强数值保证，不是 UE 的机制**。
- 如果保留“任意浮点输入都满足固定网格一致性”的目标，保守回退是合理的；不能为了对齐 UE 的性能就删掉它。可优化的是回退后的工作量和判定位置，而不是把不确定性当作普通剔除。第 6 章给出与正确性兼容的路线。

### 3.7 屏幕误差 LOD 与双遍 HZB：先减几何，再谈顶点

**LOD 的量化关系**（`NaniteShared.cpp:81-89`、`NaniteClusterCulling.usf:288-338`）：

```text
ViewToPixels = 0.5 * ViewToClip.M[1][1] * ViewSizeAndInvSize.Y
LODScale     = ViewToPixels / MaxPixelsPerEdge
LODScaleHW   = ViewToPixels / MinPixelsPerEdgeHW

UniformScale = MeshMinDeformScale * min3(NonUniformScale.xyz)

Node descent if:
  ProjectedEdgeScale <= LODScale * UniformScale * MaxParentLODError

Leaf visible if:
  ProjectedEdgeScale > LODScale * UniformScale * LODError
```

- `r.Nanite.MaxPixelsPerEdge` 控制屏幕误差目标（默认 1.0），`r.Nanite.MinPixelsPerEdgeHW` 控制 SW/HW 切换（默认 32.0），两者不是同一个参数（`NaniteCullRaster.cpp:151-170`）。
- 动态预算 `PrimaryRaster.PixelsPerEdgeScaling`（默认 30%）与 `TimeBudgetMs`（默认禁用）把逐 View 倍数乘到误差目标（`NaniteCullRaster.cpp:343-366, 410-443`；`DeferredShadingRenderer.cpp:1373-1380`）。
- 层级遍历在父节点误差已经够小时停止，因此可见簇数量是“屏幕覆盖 + 误差预算”的函数，不与源网格三角形总数线性相关（`NaniteClusterCulling.usf:288-311, 392-514`）。
- 双遍 HZB 先剪节点再剪簇：Main 用上一帧 HZB，被遮挡节点/簇进入候选，不写可见簇列表；Post 用当前帧 HZB 复测，只补画新暴露的簇（`NaniteCullingCommon.ush:448-490`；`NaniteCullRaster.cpp:6439-6519`）。被遮挡簇在进入 RasterBinning 前就不存在，后续 Rasterizer 不会为它做顶点解码。

Maho A16 已经采用任务级两遍 HZB（`KDepthClassifyGlsl.glsl:148-180`），这一点不是主要差距；差距在“簇/面分箱后的几何判定与顶点复用”。

### 3.8 64-bit VisBuffer 与 Shading Bins：让属性解码跟着像素走

- **原子写**：`PackUlongType(PixelValue, DepthInt)`，`ImageInterlockedMaxUInt64` 一次定胜负（`NaniteWritePixel.ush:20-35`）。深度高 32 位的数值比较优先于低 32 位的身份；无单独深度测试分支。
- **像素值**：`(VisibleIndex+1)<<7 | TriIndex`，低 7 位三角形、其余位 Cluster；解包见 `NaniteDataDecode.ush:813-826`。+1 让 0 表示空像素。
- **ShadingMask**：只有真正可见且胜出的 Nanite 像素才计算 `ShadingBin`（`NaniteDepthExport.usf:111-121, 143, 184-192`）。
- **Shading Binning**：三段 `Count/Reserve/Scatter`（`NaniteShading.cpp:1474-1638`）。`ShadingCount` 每 2×2 quad 读 mask，按 14-bit bin 投票，支持 full-tile / loose-quad 及全 tile 快速路径（`NaniteShadeBinning.usf:213-305, 307-439, 505-560`）。
- **间接 dispatch**：每个 Bin 的 `ThreadGroupCountX = ceil(BinElementCount / COMPUTE_MATERIAL_GROUP_SIZE)`，Y/Z=1（`NaniteShadeBinning.usf:825-830`；组大小 32 或 64，`NaniteShadeCommon.ush:12-16`）。空 Bin 的 indirect 长度为 0。
- **材质参数**：`GetMaterialPixelParameters` 从 VisBuffer 读该像素的胜出记录，再解码三角形与三个顶点（`NaniteVertexFactory.ush:1000-1018, 851-998`）；法线/切线/UV/顶点色通过 `GetAttributeData` 与 `Lerp(TDual)` 插值（`NaniteVertexFactory.ush:624-720`；`NaniteAttributeDecode.ush:724-851`）。位置/深度在光栅阶段已经确定，不需要再读整套顶点属性。

因此属性解码量是：

```text
VisibleWinningPixels
  x 3 vertices
  x required channels
```

而不是：

```text
SourceTriangles
  x 3 vertices
  x all channels
```

### 3.9 成本模型对照

| 阶段 | UE 5.6 成本驱动量 | 不随什么增长 | Maho A16 对应 |
|---|---|---|---|
| 层级/簇剔除 | 可见层级节点、可见簇、HZB 查询 | 源三角形总量 | 已有任务级两遍 HZB |
| Binning | 可见簇 × 材质 Range × 材质表项 | 源三角形总量、每三角顶点解码 | 每面 `drRoute`，包含投影/透除 |
| SW 顶点 | 每 Cluster 唯一顶点 × 编译期需要通道 | 每三角形角点数 | 每面 3 角，无簇内 LDS 共享 |
| HW 顶点 | 每 VS 调用一个角；MS/PS 每唯一顶点 | 整颗 Cluster 内重复角点（MS 路径） | 每面 3 次 VS，每次再算 3 角 |
| 像素属性 | 可见胜出像素 × 需要通道 | 覆盖像素、被遮挡像素、源面数 | 当前深度路径尚未进入延迟表面解码 |
| 材质 | 可见材质 Bin × 实际 Bin 元素数 | 屏幕 tile 数 × 材质数 | 未来 SurfaceResolve 需另建 |
| CPU 提交 | Raster Bin 数 / 可见材质 Bin 数 | 可见簇数、三角形数 | 每 Bin 一次间接命令，已有 |

---

## 4. 可复用数学工具与核心算法清单

### 4.1 屏幕误差与路径选择

**核心公式**（`NaniteShared.cpp:81-89`、`NaniteClusterCulling.usf:240-286, 288-338`）：

```text
ViewToPixels = 0.5 * ViewToClip.M[1][1] * ViewSizeAndInvSize.Y
LODScale     = ViewToPixels / MaxPixelsPerEdge
LODScaleHW   = ViewToPixels / MinPixelsPerEdgeHW

ProjectedEdgeScale = GetProjectedEdgeScales(
    NaniteView, InstanceData, DynamicData, Bounds.Sphere).x

UniformScale = Bounds.MeshMinDeformScale *
               min3(InstanceData.NonUniformScale.x, y, z)

bVisible = ProjectedEdgeScale > UniformScale * LODError * LODScale

bUseHWRaster |= ProjectedEdgeScale <
                HWEdgeScale * abs(EdgeLength) * LODScaleHW
```

`GetProjectedEdgeScales` 对包围球做保守透视投影；正交投影返回 `(1,1)`，近平面处用角度钳制（`NaniteClusterCulling.usf:242-285`）。Maho 的 `drRoute` 可以借鉴其“先求保守投影尺度，再做路径判断”的分层，但不应该把该尺度直接当作固定网格吸附的数值证明。

### 4.2 Binning 条目与 GPU 间接参数

**Cluster 内材质 Range**（`NaniteDataDecode.ush:515-563`、`NaniteAttributeDecode.ush:182-192`）：

```text
TriStart, TriLength, MaterialIndex
```

**Binning 输出条目**（`NaniteRasterBinning.usf:443-453`）：

```text
OutRasterBinData[i].x = VisibleClusterIndex
OutRasterBinData[i].y = (RangeStart << 16) | RangeEnd
```

**间接参数**（`NaniteDataDecode.ush:1075-1106`）：

```text
SW: ThreadGroupCountX = NumClustersSW
HW-VS: VertexCountPerInstance = NANITE_MAX_CLUSTER_TRIANGLES * 3 = 384
       InstanceCount = NumClustersHW
HW-MS: ThreadGroupCountX = NumClustersHW
```

`NANITE_RASTERIZER_ARG_COUNT=8`（`NaniteDefinitions.h:286`）；实际写入与 finalize 的 wrapped 限制见 `NaniteDataDecode.ush:1075-1106` 和 `NaniteRasterBinning.usf:158-219`。

### 4.3 顶点共享与索引布局

- 每 Cluster 上限：128 三角形、256 顶点（`NaniteDefinitions.h:23-28`）。
- 三角形索引：`BaseIndex + uint3(0, Delta0, Delta1)`，两个 delta 各 5 bit（`NaniteDataDecode.ush:726-741`）。这保证每个三角形的三个顶点落在 32 顶点重用窗口内（`NaniteRasterizationCommon.ush:218-224`）。
- HW/PS 的 wave 内去重：`DeduplicateVertIndexes` 用 ballot/bitmask 得到唯一顶点与每角 lane 映射（`NaniteRasterizationCommon.ush:136-215`）。
- SW 固定功能：`GroupVerts[256]` 只存 `float3`，每唯一顶点一次（`NaniteRasterizer.usf:263-268, 698-783`）。
- SW 像素可编程：64 项完整顶点缓存，32 顶点窗口延迟填充（`NaniteRasterizer.usf:276-378, 546-696`）。
- Cluster 头采用 SoA 访问：`ClusterBaseAddress + i * ClusterSOAStride`（`NaniteDataDecode.ush:612-640`）。这是多簇 wave 合并加载的关键布局，不是普通 AoS 结构体数组。

### 4.4 8 位子像素与覆盖

- `DR_GRID_BITS=8`、`DR_SUBPIXEL=256`、`DR_HALF=128`、`DR_MAX_SPAN=64*256`（Maho 当前 `KDepthGridGlsl.glsl:5-8`；UE 对应 `NaniteDefinitions.h:5-8`、`NaniteRasterizer.ush:72-73`）。
- 顶点 xy 吸附：`floor` 到 1/256 像素（`NaniteRasterizationCommon.ush:54-59`）。
- 边函数：`e0=(c-b)*winding` 等；覆盖判定 `min3(C) >= 0`（`NaniteRasterizer.ush:41-43, 87-106, 143/157/198/273`）。
- Top-left 规则只改变覆盖谓词，不改变面积/重心分母（`NaniteRasterizer.ush:96-106`；`NaniteRasterizer.ush:72-73` 的 64×64 包围盒）。
- 自适应遍历：宽三角形（>4px）或像素可编程走 scanline，否则 4.8 定点增量矩形（`NaniteRasterizer.ush:132-300`）。
- 深度：SW 用三角形深度平面 `DepthPlane.x + DepthPlane.y*C.y + DepthPlane.z*C.z`（`NaniteRasterizer.ush:124-127`；`NaniteRasterizationCommon.ush:311-315`）；HW 可见性路径使用 `SV_Position.z`，只在 shadow depth-only 用 `ClipZW` 重算（`NaniteRasterizer.usf:2657-2671`）。

### 4.5 64-bit VisBuffer 位布局

```text
PixelValue = ((VisibleClusterIndex + 1) << 7) | (TriIndex & 0x7F)
Packed     = ((uint64)DepthInt << 32) | PixelValue
Write      = ImageInterlockedMaxUInt64(OutVisBuffer64, pixel, Packed)
Unpack     = VisibleClusterIndex = (low32 >> 7) - 1
             TriIndex = low32 & 0x7F
             Depth = asfloat(high32)
```

证据：`NaniteWritePixel.ush:20-35, 79-95`；`D3DCommon.ush:122-125`；`NaniteDataDecode.ush:813-826`。反向 Z 下深度越大越近，所以一次无符号 max 同时完成深度与身份的胜负判定。

### 4.6 延迟重心、导数与双数插值

- 取到胜出像素后，从 VisBuffer 解 `VisibleClusterIndex / TriIndex / DepthInt`（`NaniteVertexFactory.ush:851-880`）；取三个顶点（`478-493`, `934-935`）。
- 透视正确重心及解析屏幕导数：`CalculateTriangleBarycentrics(PixelClip, Tri.Verts[0..2].PointClip, ViewSizeAndInvSize.zw)`（`NaniteVertexFactory.ush:966`；实现 `Barycentrics.ush:29-70`）。导数通过商法则解析计算，不依赖 `ddx/ddy`，因此随机三角形的 Shading Bin 仍能生成完整导数。
- 双数插值：`Lerp(TDual)` 同时产出值与两向导数（`Barycentrics.ush:13-26`；`NaniteVertexFactory.ush:624-720`；`NaniteAttributeDecode.ush:724-851`）。
- 法线/切线用八面体风格 `UnpackNormal` 及 tangent frame 重建（`NaniteAttributeDecode.ush:162-170, 779-838`）；UV 用 per-cluster `FUVHeader` 与 `DecodeUVFloat`（`NaniteAttributeDecode.ush:86-160`）。
- 材质位置/Derivative 在 `ComputeShaderOutputCommon.ush:180-183` 的 `ProcessPixel → ShadePixel` 中逐可见像素执行；这解释了为什么 VisBuffer 之后可以按材质 Bin 组织 compute wave。

### 4.7 可直接移植的清单

复用级别：**A = 可直接等价移植**（数学/位布局确定，只需 HLSL→GLSL/平台适配）；**B = 需适配接口**（需要 RHI、存储缓冲、图调度）；**C = 仅作参考**（与 UE 重度耦合、平台差异大或收益未证）。

| # | 工具 / 算法 | UE 证据 | 关键内容 | 复用级别 |
|---|---|---|---|---|
| 1 | 保守投影误差 `ProjectedEdgeScale` | `NaniteClusterCulling.usf:240-286` | 包围球投影、近平面钳制、正交回退 | A |
| 2 | `LODScale / LODScaleHW` | `NaniteShared.cpp:81-89` | CPU 预算烘焙，GPU 只比较 | A |
| 3 | 节点下降/叶子绘制判定 | `NaniteClusterCulling.usf:288-338` | `MaxParentLODError`、`LODError`、`UniformScale` | A |
| 4 | Cluster 级 SW/HW 判定 | `NaniteClusterCulling.usf:313-338` | 32px 策略 + force/clip 修正 | A |
| 5 | 双遍 HZB 候选与复测 | `NaniteCullingCommon.ush:448-490`；`NaniteCullRaster.cpp:6439-6519` | 主轮候选，Post 当前 HZB 补绘 | B（Maho 已有） |
| 6 | 可见簇双端紧凑写入 | `NaniteClusterCulling.usf:627-659, 905-952` | SW 低端 / HW 高端，计数隔离 | A |
| 7 | Cluster × Material Range 分箱 | `NaniteRasterBinning.usf:547-738` | Fast path ≤3 Range，slow path ≤64 表项 | A |
| 8 | Bin 条目与间接参数编码 | `NaniteRasterBinning.usf:443-453`；`NaniteDataDecode.ush:1075-1106` | `(cluster, triRange)`；GPU 侧 finalize | A |
| 9 | wave 合并原子计数/分配 | `NaniteRasterBinning.usf:296-387` | 先找唯一 Bin，再原子加；depth bucket 前缀和 | B（GLSL 需 subgroup 等价实现） |
| 10 | 8 位子像素 + top-left | `NaniteDefinitions.h:5-8`；`NaniteRasterizer.ush:28-130` | 固定点 setup、64×64、并行规则 | A |
| 11 | SW 固定功能组内顶点缓存 | `NaniteRasterizer.usf:263-268, 698-783` | `GroupVerts[256]`，唯一顶点一次 | A |
| 12 | SW 像素可编程滚动缓存 | `NaniteRasterizer.usf:276-378, 546-696` | 64 项 / 32 顶点补充 / DXC wave 回退 | B（依赖编译器/组大小） |
| 13 | 32 顶点索引窗口 + wave 去重 | `NaniteDataDecode.ush:726-741`；`NaniteRasterizationCommon.ush:136-224` | 5-bit delta、ballot 唯一顶点 | A |
| 14 | 64-bit VisBuffer | `NaniteCullRaster.cpp:6072-6078`；`NaniteWritePixel.ush:79-95` | `PF_R64_UINT/PF_R32G32_UINT`、原子 max | A（需 64-bit 原子能力） |
| 15 | VisBuffer 解包与 ShadingMask | `NaniteDataDecode.ush:813-826`；`NaniteDepthExport.usf:83-192` | 低 7 位三角形，身份 + 深度 | A/B |
| 16 | 解析重心 + 解析导数 | `Barycentrics.ush:29-70`；`NaniteVertexFactory.ush:851-998` | 商法则，不依赖 ddx/ddy | A |
| 17 | `TDual` 插值 | `Barycentrics.ush:13-26`；`NaniteAttributeDecode.ush:724-851` | 值和两向导数一次插值 | A |
| 18 | 材质 flag 路径修正 | `NaniteRasterBinning.usf:390-423` | derivative/wave/displacement/voxel | A |
| 19 | Shield Binning 数据布局 | `NaniteShadeBinning.usf:307-439, 762-831` | 2×2 quad、full-tile/loose-quad、indirect args | B |
| 20 | Cluster Page 位压缩 | `NaniteDataDecode.ush:50-118, 612-640, 860-885`；`NaniteAttributeDecode.ush:632-694` | 位置量化、SoA 头、属性位流 | B/C |
| 21 | Shadow depth-only `ClipZW` | `NaniteRasterizer.usf:59, 1932-1936, 2657-2671` | 只用可见性路径的硬件深度 | C（与 VSM 无关，仅供精度取舍参考） |
| 22 | Fast clear / Shader Bundle | `NaniteCullRaster.cpp:5950-6019, 233-267`；`NaniteShading.cpp:1186-1218` | 降全屏带宽与 CPU 提交；Bundle 为实验性 | C |

**不能照搬的部分**：`UObject`/`FArchive`/`FRDGBuilder` 的资产与图资源生命周期、Material Graph 的 permutation 体系、Nanite Tessellation 和 Skin/Custom UV 的完整顶点变形、Mesh Shader 的平台专属包装。这些属于 UE 编辑器/运行时耦合或当前 Maho 不需要的产品功能，不是性能机制本体。

---

## 5. 工业避坑与边界条件

### 5.1 关键 CVar 与默认值

| CVar | 已核实的默认/语义 | 证据 | 对 Maho 的提示 |
|---|---|---|---|
| `r.Nanite.MaxPixelsPerEdge` | 默认 1.0；目标屏幕误差，不是 HW 切换阈值 | `NaniteCullRaster.cpp:151-156` | 不要与 32px 策略混为一个参数 |
| `r.Nanite.MinPixelsPerEdgeHW` | 默认 32.0；达到该投影边长才开始硬件光栅 | `NaniteCullRaster.cpp:165-170` | Maho 的逐面 32px 策略是更强/更细的版本；成本与收益要单独量 |
| `r.Nanite.DicingRate` | 默认 2.0 | `NaniteCullRaster.cpp:172-177` | Tessellation 裁剪路径使用；当前非目标可忽略 |
| `r.Nanite.MaxPatchesPerGroup` | 默认 5 | `NaniteCullRaster.cpp:179-184` | 仅 tessellation patch 分组 |
| `r.Nanite.DepthBucketing` | 默认 1；配合 `NANITE_DEPTH_BUCKETING` | `NaniteCullRaster.cpp:200-205, 4604` | Binning 可在深度分桶下提前拒绝；Maho 若做深度桶需保留不可靠深度语义 |
| `r.Nanite.Culling.TwoPass` | 主视图配置开启；无前一帧 HZB 或为 0 时关闭 | `DeferredShadingRenderer.cpp:1283`；`NaniteCullRaster.cpp:3821-3825` | 两遍不是无条件收益；无历史时退化为单遍 |
| `r.Nanite.PrimaryRaster.PixelsPerEdgeScaling` | 默认 30% | `NaniteCullRaster.cpp:343-366` | 动态预算可逐 View 缩放 LOD；Maho 可以借其“预算而非硬阈值”的思想 |
| `r.Nanite.PrimaryRaster.TimeBudgetMs` | 默认禁用 | `NaniteCullRaster.cpp:343-366, 410-443` | 时间预算默认不启用；不要假设开箱即用 |
| `r.Nanite.Bundle.*` | Shading Bundle 默认 0，实验性 | `NaniteShading.cpp:90-101`；`NaniteCullRaster.cpp:233-267` | 先保正确性，不把实验性 Bundle 纳入第一阶段 |
| `r.Nanite.BinningTechnique` | 采样 tile 8 或 32 | `NaniteCullRaster.cpp:116-122`；`NaniteShadeBinning.usf:33-39` | 与 Maho 的 64×64 面跨度不是同一层概念 |
| `r.Nanite.ShadeBinningMode` | 可强制 Pixel/Quad 模式 | `NaniteShading.cpp:124-137`；`NaniteShadeBinning.usf:726-731` | 材质有 `HasNoDerivativeOps` 时选择模式，不可随意全局强制 |

> 默认值未在侦察中出现的 CVar，本报告不填写数字；尤其不要把“平台支持”当成“默认开启”。

### 5.2 Edge Cases 清单

| 边界 | UE 行为 | 证据 | Maho 影响 |
|---|---|---|---|
| 簇规模上限 | 128 三角形 / 256 顶点；不可假设更大 | `NaniteDefinitions.h:23-28` | task 面数、LDS 槽位、间接参数都按此限界 |
| 三角形顶点局部性 | 5-bit delta，32 顶点重用窗口 | `NaniteDataDecode.ush:726-741`；`NaniteRasterizationCommon.ush:218-224` | 索引布局要和缓存窗口一起设计；只改缓存不改索引会失效 |
| 近/远/全局裁剪 | 相交即 `bNeedsClipping`，强制 HW | `NaniteCullingCommon.ush:200-228, 371-377`；`NaniteClusterCulling.usf:773-775` | SW 不能裁剪；Maho 的 `DR_CLIP` 也必须保持“越域留硬件” |
| 投影 w / 非有限值 | w 必须使倒数正规；非有限出错 | `NaniteClusterCulling.usf:240-286`；Maho `KDepthRouteGlsl.glsl:40-49` | 不能把非有限角强投影进网格；Maho 已有明确 fault |
| WPO / Displacement | 保守扩张裁剪包围盒 | `NaniteClusterCulling.usf:145-154` | 不要用未扩张的 bounds 做 HZB/LOD |
| 像素可编程 + wave<32 | 强制 HW | `NaniteRasterBinning.usf:392-396` | SW 的随机 lane 不能提供可靠导数；Maho 若走 compute 需检查 wave 能力 |
| 需要 ddx/ddy 的材质 | 强制 HW | `NaniteRasterBinning.usf:398-402` | 不要在 SW 里用近似导数或强制插值 |
| Displacement | 强制 SW 且启用 batch | `NaniteRasterBinning.usf:410-415` | 与裁剪/导数规则叠加时，以显式 flag 优先级为准 |
| Voxel | 强制 SW 且关闭 batch | `NaniteRasterBinning.usf:417-421` | 体素几何的重用语义不同，不要套用普通 batch |
| SW 无裁剪支持 | 近平面/全局裁剪必须 HW | `NaniteClusterCulling.usf:773-775` | Maho 的 software 合法域包含六面/安全 w；不可越过 |
| 早深度与 Masked | `EarlyDepthTest` 后才材质/mask；被遮挡像素直接跳过 | `NaniteRasterizationCommon.ush:333-341, 583-608`；`NaniteRasterizer.usf:2743-2749, 2753-2846` | 遮罩阶段不能在深度测试前做重材质 |
| HZB 保守判定 | `IsVisibleHZB` 在反 Z 下用矩形深度与最小深度做保守比较，不把不确定结果当作干净拒绝 | `NaniteHZBCull.ush:195-201`；`NaniteCullingCommon.ush:448-490` | 不要把零深度直接当“被遮挡” |
| 遮挡复测 | 被遮挡簇只进候选，Post 用当前 HZB 复测 | `NaniteClusterCulling.usf:780-782, 852-879`；`NaniteCullRaster.cpp:6487-6519` | 依赖“后补绘”的 API 必须保留当前帧 HZB |
| 64-bit 原子 | VisBuffer 用 64-bit `PF_R64_UINT` / `PF_R32G32_UINT`；shadow/VSM 另有 32-bit 深度路径 | `NaniteCullRaster.cpp:6072-6078`；`NaniteWritePixel.ush:20-35, 86-88` | 64-bit 能力必须运行时检查；不要把 VSM 的 32-bit 路径一起改造 |
| SW/HW 共享边 | 8 位网格 + top-left；`NANITE_SUBPIXEL_DILATE=0` | `NaniteDefinitions.h:8`；`NaniteRasterizer.ush:96-106` | 不要用像素级容差掩盖覆盖差异；先对齐网格/填充规则 |
| 长窄三角形 | 深度-only 的人工 ClipZW 插值可能精度不足；可见性路径用硬件 Z | `NaniteRasterizer.usf:2657-2671` | Maho 的 `drHardwareZ` 是在自己的 ABI 下解决共边，不能直接删 |
| DXC 编译 | 像素可编程 LDS 缓存退化为 wave shuffle | `NaniteRasterizer.usf:553-555, 584-596, 623-629` | 需要按着色器编译器分支验证 LDS/寄存器占用；不要只看一个后端 |
| Mesh Shader 组大小 | 32/128/256 由平台决定；32 时强制 batch | `NaniteCullRaster.cpp:2057-2070` | 不要假设 TG=128；按平台能力选择路径 |
| 快清/缓冲上限 | fast clear 与固定 buffer 复用减少分配/带宽 | `NaniteCullRaster.cpp:6337-6372`；`NaniteShading.cpp:1186-1218` | Maho 已有独立容量/预算；补齐时先核对 128 MiB 等级上限 |

### 5.3 LDS 占用与工作组

- 固定功能 SW：`GroupVerts[256] * float3 = 3072` 字节；不含其他 shader 局部变量。（`NaniteRasterizer.usf:263-268`）。一个 64 线程组处理一颗上限 128 面簇，occupancy 与 LDS 需求要按实际寄存器/group 数计算。
- 像素可编程 SW：64 槽完整 `FCachedVertex`，结构体断言 `sizeof(FCachedVertex) == 220 + 8*NUM_TEX_COORD_INTERPOLATORS`（`NaniteRasterizer.usf:300`），另有 `PointSubpixelClip[64]`；槽位总量随插值器数线性增长。不要把固定功能的 3 KB 当成像素可编程路径的 LDS 预算。
- DXC 下缓存转为 wave 窗口，LDS 只剩 subpixel clip；但寄存器和 wave 占用方式改变，需要单独测 occupancy（`NaniteRasterizer.usf:551-555, 584-596`）。
- 32 线程组与 32 顶点窗口的设计是配套的；把 32 改成 64 或把窗口改大都会改变 `DeduplicateVertIndexes`/索引局部性假设，不能只改一个常亮。

### 5.4 64-bit 原子与缓冲格式

- 可见性缓冲不是普通深度纹理：`PF_R64_UINT` 或 `PF_R32G32_UINT`（`NaniteCullRaster.cpp:6072-6078`）。两个 32 位分量不是“两个独立深度”，必须按 64 位无符号整体比较。
- 高 32 位为深度前，写入前先 `saturate`；`PackUlongType` 确保高字不会被低字的身份位污染（`D3DCommon.ush:122-125`；`NaniteWritePixel.ush:79-95`）。
- 64 位原子要求设备/格式支持；不能只检查“支持 atomicMax”，还要检查 64 位整数原子与对应图像格式。失败时应回到明确的降级路径，不能静默把两字拆成两次 32 位原子。
- `0` 是空像素/背景，`PixelValue` 的 `+1` 保证有效簇不为 0；远面的深度 1 需要和空像素区分（`NaniteDataDecode.ush:813-826`；`NaniteCullRaster.cpp:5966-5968` 的 fast clear 语义）。
- **范围限制**：上述 64-bit 机制用于 Nanite 可见性；`OutDepthBuffer` 与 VSM 深度阵列仍是 32 位路径（`NaniteWritePixel.ush:27-28, 86-88`）。本报告不授权也不建议顺手改 VSM。

### 5.5 Masked / Pixel-Programmable 特殊路径

- Masked 不是 Opaque 的“光栅阶段完全不解码”特例：它需要逐像素 mask，必须在光栅阶段运行 pixel-programmable 求值；Opaque 的完整法线/切线/UV/颜色插值才延迟到 VisBuffer 之后。
- `bPixelDiscard` 被打进材质 flags（`NaniteShading.cpp:559-576`）；SW 走 64 项滚动缓存，HW 走 PS 的 `EarlyDepthTest` 后求值（`NaniteRasterizationCommon.ush:333-341, 583-608`；`NaniteRasterizer.usf:2751-2846`）。
- Masked/PDO 的 VT 采样/反馈发生在光栅像素求值，不是顶点阶段；这会影响反馈计数和残差验证。Maho 的遮罩路径也需要把“mask 采样”和“胜出像素表面采样”分开记账。
- 如果 Maho 当前只做深度：Masked 是“是否通过深度竞争”的前置条件；如果未来加延迟表面，仍必须保留光栅阶段的 mask，否则会把被遮罩的像素写进 VisBuffer64。

### 5.6 Subpixel Watertight 的工业做法

1. 统一 8 位子像素网格；
2. 所有三角形使用同一朝向归一化与 top-left 规则；
3. 通过 bounded 64×64 限制避免极端覆盖；
4. 深度来源明确：可见性用硬件 `SV_Position` 或 SW 解析平面，不要在同一像素上再叠加两套深度校正；
5. 不使用像素级容差、截断尾数或“看见差异就丢弃”，而是先恢复真实覆盖/朝向；
6. 若驱动舍入让本应可切换的面出现覆盖/朝向矛盾，报错并查明，而不是当普通剔除。

Maho 现有的 A16 方案比 UE 多做了“保守浮点误差带 + 逐片元深度校正”，其价值是更强的网格一致性保证，代价是硬件利用率和高分辨率下的回退。**不能把“UE 没有 8u”理解为“Maho 可以删掉 8u”**；应把“数值证明”和“光栅执行”解耦，逐步把证明结果变成共享的固定网格 ABI（见第 6 章）。

---

## 6. 对 MahoEngine2 当前固定顶点与光栅管线的逐项诊断与优化路线

### 6.1 当前基线（A16 工作区快照）

以下均为当前工作区源码/文档事实，不是 UE 事实：

- **分箱**：`KDepthBinGlsl.glsl:8-45` 每组最多 64 个 lane，每 lane 至多两张面；任务（簇）内按面循环，调用 `drRoute`，再按 `reason` 写入硬件/软件列表。Binning 已经包含每面的投影、透除、跨度/半格判定。
- **路径选择**：`KDepthRouteGlsl.glsl:22-65` 做镜像换序、六面/安全 w、`roundEven` 吸附、8u 半格误差带、64px 总跨度、32px 混合策略；0 表示软件，1 裁剪/透除，2 超 64px，3 半格风险，4 超 32px 策略。
- **固定顶点**：`KDepthVertexGlsl.glsl:11-48` 每个角一次 VS；每次先 `drOpen`，再对整张面调用 `drRoute`（第 43 行），最后输出该角的 `screen.clip[corner]`。因此一张面有 3 次 VS，每次重算 3 个角的投影。
- **软件光栅**：`KDepthSoftwareGlsl.glsl:6-47` 一个 lane 一张面，第 19 行再次 `drRoute`，之后整数边函数、逐像素步进、`drCover`。没有 Cluster 级 `groupshared` 顶点缓存；共享顶点在不同面/lane 之间重复投影。
- **片元**：`KDepthFragmentGlsl.glsl:11-38` 在 `drDomain` 有效时，逐像素重算 `drPlaneZ` 的 `drSetup/drWeights`，或按 3 条边重算 `drHardwareZ`；只有 `drDomain==0` 才直接使用硬件 `gl_FragCoord.z`。
- **已有强项**：`KDepthClassifyGlsl.glsl:148-180` 已经是任务级两遍 HZB 的候选/复测模型；`KDepthPrepareGlsl.glsl:27-29` 使用间接命令；A16 已有覆盖率、深度、HZB、光流、遮罩反馈的多组独立性验证（`docs/RENDER_HYBRID_RASTER.md:48-58`）。**不要把“重写两遍 HZB/遮挡”当作首要优化**；它们不是当前主要瓶颈。

### 6.2 逐项诊断

分级：**P0 = 先做、收益高且可局部验证；P1 = 需要数据结构/数值策略配合；P2 = 平台或带宽敏感；P3 = 表面渲染的未来能力，不是深度性能项**。

| ID | 当前机制 | 量化 / 性质 | 判定 | 建议 |
|---|---|---|---|---|
| D1 | Binning 每面 `drRoute`，软件/固定顶点再 `drRoute`；固定顶点每个角还重算整张面的 3 角 | 带分箱的硬件面：Binning 3 次 `drClip` + VS 3 角 × 3 角 = 9 次，共 12 次/面；软件面：Binning 3 + SW 3 = 6 次/面。与“每面只判定一次”相比，固定顶点存在 3× 重复，整链存在 4× 级冗余 | **架构级冗余，可先砍**；D1/D2 是同一根因 | 让 Binning 的判定成为唯一来源，后续只消费判定/最小派生数据；不要在每个 VS/软件 lane 重新做完整 `drRoute` |
| D2 | 固定顶点 VS 每次调用都计算整张面的三个角 | VS 单次调用 3 次 `drClip`，3 次调用/面 = 9 次；经典 HW 本可每调用只处理自己的角 | **3× 局部热点**，高风险低收益的路径是重写整个 VS；应先复用 D1 的判定结果 | 硬件面需要自己的 `clip` 时只取当前角；不要再算另外两角。若需要深度/共边修正，输出由 D1 提供的扁平数据 |
| D3 | SW 一 lane 一面，没有簇内共享顶点缓存 | 384 个角点变换/满簇 vs UE 的 `NumVerts ≤ 256`；若簇为 128 唯一顶点，理论 3×，若满 256 顶点，只 1.5×；此外每个面还会重复解码。当前 SW 没有 LDS 复用 | **架构级机会**，收益中高、风险中高；与 UE 的设计差距明确 | 把软件面按任务聚合；一组处理一颗任务，预载唯一顶点到 LDS，面循环只读缓存。保留逐面 32px 策略（不改成 Cluster 级策略） |
| D4 | 片元逐个重算 `drPlaneZ`（`drSetup`/`drWeights`）和 `drHardwareZ`（3 边） | 代价与覆盖像素/A16 的 `drDomain` 面数相关；它不是 3×–9× 的顶点级问题，但可能是高覆盖/高遮挡率场景的固定开销 | **局部热点，需先测**；不能和 D1/D2 混为一谈 | 先把面级边/深度参数由 VS 扁平输出或 per-face 记录提供；保留 `drInterpolate` 的求值次序和共享边分支。不要在未测前删除 `drHardwareZ` |
| D5 | 8u 保守带导致大量面回退硬件；A16 约 61.1%（6,918,627 / 11,328,244）；单轴 4096 时整轴全回退 | 这是“更强的数值保证”换来的 HW 利用率损失；回退后的面又落进 D1/D2 的高重复路径，形成复合放大 | **策略级热点**，不是可直接删除的冗余；优先级在 D1 之后 | 先保证回退面的固定顶点不再重复计算；再在架构层决定是否建立“单一吸附权威 + 共享整数网格 ABI”，把 8u 证明从逐面/逐角搬到初始化或共享前置阶段。任何放宽必须由设备验证和 A16 重建测试支撑 |
| D6 | 当前硬件走经典固定顶点路径（非索引） | 每面 3 次 VS；如果平台支持 Mesh/Primitive Shader，可把唯一顶点收成一次。经典路径无显式 vertex reuse | **平台相关局部优化**，不是算法错误 | 在设备能力允许时评估 Mesh Shader 的 Cluster 工作单元；保留 VS 回退。不要把它当成获得“索引缓存”的捷径 |
| D7 | 无 64-bit 身份 VisBuffer / Shading Bins；当前是深度与遮罩路径 | 当前任务若只求深度，这不是 bug；若后续做表面重建，缺少胜出身份会导致等深、逐像素属性和材质延迟解码无载体 | **未来架构项**，不应用它来声称当前深度性能不足 | 在表面渲染阶段引入 `(cluster+1, tri, depth)` 的 64-bit 原子写、DepthExport/ShadingMask、ShadeBins；单独评估 64-bit 能力。当前不要动 VSM |
| D8 | 逐面 32px 策略 + 64px 跨度，UE 是 Cluster 级 32px 策略 | Maho 比 UE 精细，换来更多 Binning/路由工作；但这是 A16 的功能契约，不是“多余代码” | **不要直接砍**；仅在 D1/D3 之后评估批量策略 | 保留逐面决策，但把“每面判定”结果复用；不要为了对齐 UE 把逐面策略悄悄改成整簇策略 |

### 6.3 收益与风险排序

**P0：D1 + D2，路线只算一次，所有下游只消费结果**

这是唯一一个同时满足“高收益、架构级正确、可独立回归”的起点。目标不是把 12 次 `drClip` 改成 6 次，而是让它变成**每面一次判定**：

- Binning 已经拥有不可变快照、原面、任务和路由输入；`drRoute` 的判定不依赖命令箱号、阶段或 draw order（`KDepthRouteGlsl.glsl:19-21` 的注释也明确这一点）。
- 硬件面的顶点阶段只需要自己的 `clip`，不需要重新证明其他两个角的吸附；软件面只需要已经确定的整数屏幕点/深度。把“判定”和“输出”拆开后，固定顶点阶段不再做完整路由。
- 若只保留“判定 + 原因”，不保存屏幕数据，硬件 VS 仍可只取自己的角；软件路径仍要生成整数点，但可以在软件 lane 中从判定结果重建一次，避免再次证明。进一步若要彻底去掉软件重复，输出一个最小的 `DrScreen`（3 个整数点 + 3 个深度 + domain/reason）或让 SW 组内共享它。
- 先做资源预算：A16 已有多视图和 128 MiB 等级上限；不要为了缓存路由结果把每面记录做成 3×`vec4` 的大结构。优先考虑 `(points: 3×ivec2, depth: 3×float, flags)` 的最小子集；硬件面只存判定，不存 `clip`。具体格式由实现阶段按 A16 预算与访问模式决定，本报告不擅自定布局。
- 验收：A16 的覆盖率、深度、HZB、光流、遮罩反馈必须保持；新增“带分箱 vs 独立全量”的故障注入、裁剪、半格、128 面满簇、等深用例。**不建议**在 D1 中顺手改数值策略。

**P1：D5，先修回退面的复合放大，再决定是否建立更强数值 ABI**

- 第一步不是放宽 8u，而是 D1 已经去掉了回退面在 VS 中的 9 次重算；仅这一步就能让“回退到硬件”不再变成“硬件上重复做 4 倍证明”。
- 第二步才是数值架构。当前 `drRoute` 的保守带是合理的：在任意角距半格小于误差带时，它不假设设备会选哪个格点。要像 UE 那样获得高软件利用率，必须建立**单一吸附权威**：在进入两种光栅器之前，把面确定到同一个 8 位网格表示，之后 SW 和 HW 只消费这个表示；需要证明的只是“从浮点投影到该表示的吸附”这一步，而不是在 Binning、VS、SW、FS 各自复算四次。这个方向仍需要设备验证，且不得把 `drRoute` 的显式故障/越域语义删掉。
- 若短期无法建立共享 ABI，就保留回退，但必须让回退的面享受 D1 的“不再重复判定”。这是“正确性不动、冗余先砍”的组合。
- 不应以“UE 不用 8u”为由直接降低误差带或使用近似边界。UE 没有该机制，代表它的保证模型不同，不代表 Maho 的保证无效。

**P1：D3，软件按任务聚合 + LDS 共享顶点**

- 目标结构可对齐 UE 固定功能 SW 的 `GroupVerts[256]`：一颗任务一个组，先算唯一顶点，再让面消费；这需要把当前“软件面列表”变成“任务 + 软件面集合/list”，因为同一个任务内可能一部分面走硬件、一部分走软件。
- 保留 D8 的逐面 32px 判定：任务的软件 mask 来自 Binning，不是把整簇强制成软件。不要把 UE 的 Cluster 级策略照搬成“整簇都走同一路径”，否则会破坏 Maho 的 32px/64px 契约。
- 复杂度/风险：高（列表格式、任务身份、间接参数、空组、容量、跨相机/快照校验）；收益：减少重复顶点投影和重复解码。理论参照是 384 次角点 vs `≤256` 唯一顶点，不能许诺固定 3×。应按 A16 的真实簇拓扑统计 unique/重复比后再承诺。
- 验收：共享边、镜像、2/256 像素薄面、近面裁剪、等深、空任务、半满 128 面、任务容量溢出。共享 LDS 的同步必须保持 `drInterpolate` 的求值顺序，不得为了吞吐改变深度位模式。

**P2：D4，片元面级数据复用；先测后改**

- `drPlaneZ` 的 `drSetup`/`drWeights` 是整数运算，未必是主瓶颈；而 `drHardwareZ` 的三边循环只出现在 `drDomain` 非平面/有可信角子的面，范围比“所有片元”小。先把它们统计成性能事件，确认覆盖率和寄存器/带宽影响后再动。
- 可行方向：VS 已经拥有整张面的点/深度（D1 后无需重新路由），可将 `DrEdges` 或深度平面系数作为扁平数据输出，FS 只做逐像素权重/插值；注意这会增加 flat 属性或每面存储，可能抵消收益。可先做每面数据查找，不复制到每个像素的 VGPR。
- 严禁把 `drHardwareZ` 直接删成 `gl_FragCoord.z`：它是 A16 在“只有部分角可信”时保持共边深度一致性的机制；UE 的硬件 VisBuffer 不用软件平面，是因为 UE 的 SW/HW 深度契约与 Maho 不同，不能当作删除理由。

**P2：D6，Mesh Shader 作为平台优化**

- 当前非索引 VS 的“每个角一次”已经是正确基线；Mesh Shader 的额外收益是共享顶点只导出一次，与 D3 的软件 LDS 复用是同构思路。先验证 Maho 的 RHI 是否有 Mesh Shader 能力、Vulkan 驱动是否支持以及小簇开销；无能力时保留 VS。
- 不要把 Mesh Shader 的 `NumUniqueVerts` 与 Maho 的 `task.faces` 混用，也不要在 Mesh Shader 内重新做逐面 32px 判定；判定仍由 D1 的 Binning 负责。

**P3：D7，64-bit VisBuffer 与 Shading Bins**

- 这是“从深度光栅走向延迟表面”的架构工作，不是当前深度光栅的性能补丁。若 Maho 后续要接现有 `SurfaceResolve`，可以按 UE 的顺序建立：64-bit VisBuffer → DepthExport/ShadingMask → 三段 ShadingBinning → 每可见材质 Bin 的间接 compute。
- 设计要点直接复用第 4 章：高 32 位深度、低 32 位 `(cluster+1)<<7|tri`、一次 64-bit atomic max、`ShadingBin` 14-bit、indirect args 按压实的元素数。先查设备 64-bit 原子/格式能力；不可用时的降级路径必须显式，不得把两字拆成两次 32 位竞争。

### 6.4 建议路线图

| 阶段 | 内容 | 目标 | 退出条件 |
|---|---|---|---|
| 0. 基线仪器化 | 在 Depth.Bin/VS/SW/FS 打入“每面 clip 次数、唯一顶点变换次数、`drRoute` 原因分布、软件/硬件面数、覆盖像素、LDS/寄存器占用、各阶段 GPU 时间”计数；使用 A16 的 193 视图与 48 立方体回归 | 先证明 D1/D2 的实际占比，不靠静态猜测量级 | 能在同一场景复现 12 次/面 clip、61.1% 回退比例与 A16 像素/HZB 哈希 |
| 1. P0 路由复用 | 实现 D1/D2：Binning 判定只做一次；硬件 VS 不再重新证明其他角；软件只重建最小所需屏幕数据 | 从 12 次降到接近 3 次/面（硬件面）；保持 A16 正确性 | A16 覆盖率/深度/HZB/光流/遮罩反馈通过；新增故障注入与 128 面满簇通过；性能计数显示重算消失 |
| 2. P1 精度与利用率 | 先让回退面不再复合放大；再评估“共享整数网格 ABI/单一吸附权威”，或保持 8u 但限定在单一阶段 | 降低 32px 策略下的有效硬件占比，或至少消除回退的额外成本 | 回退原因分布可解释；所有越域/半格/4096 边界仍报错或回退；跨分配结果与 A16 记录一致 |
| 3. P1 SW 任务聚合 | 按任务聚合软件面，`GroupVerts[256]`/等价 LDS 缓存，保留逐面软件 mask | 降低唯一顶点重复投影与解码 | 共享边、镜像、薄面、裁剪、等深、空任务、容量溢出全部通过；unique/repeat 统计符合预期 |
| 4. P2 片元/平台优化 | 测后移动面级边/平面数据；按平台启用 Mesh Shader | 降低片元 setup 或重复顶点导出 | 性能收益大于 flat/存储带宽代价；无能力平台保持 VS 回退 |
| 5. P3 表面能力 | 64-bit VisBuffer + ShadingMask + ShadingBins + 延迟材质 | 与 UE 等价的可见像素属性解码 | 64-bit 能力检查、等深身份、胜出像素解码、Masked/PDO 与 VT 反馈分开验收 |

**顺序理由**：

- D1 是唯一能同时降低 Binning、VS、SW、FS 四个阶段重复工作的点；它不依赖新平台能力，也不改 8u 策略，风险可控。
- D5 在 D1 之后做，回退的复合放大消失，数值策略讨论才不会被“先被重算拖慢”混淆。
- D3 需要任务级数据结构，放在 D1 之后可直接消费路由结果，避免二次改造。
- D4/D6 是局部/平台优化，先测再动；D7 是表面能力，不应倒过来当作深度性能瓶颈的借口。

### 6.5 验收矩阵与不要做的事

**必须保留的 A16 验收**（来源：`docs/RENDER_HYBRID_RASTER.md:48-58`、`docs/RENDER_DEPTH_RASTER.md:60-66`）：

1. 三张深度平面、HZB 各层与独立全量逐字一致或按现有有界差异记录；
2. 覆盖集合、深度、HZB、光流、遮罩反馈在同分配下一致；不同分配保留 A16 记录的最大反向 Z 差异（如混合 vs 硬件约 1.79×10⁻⁷ 以内，而非无条件宣称逐位一致）；
3. 128 面满簇、32,768 单轴、4096×129、裁剪、穿过视点、镜像非均匀变换、2/256 像素薄面、吸附退化、相邻深度、等深、空任务、任务容量溢出；
4. Masked/PDO 的材质求值与 VT 反馈分开计数；软件/硬件面数与 LDS/寄存器占用可追溯；
5. 三套运行预设和既有 CTest/验证流程通过（实现阶段由执行器执行，架构阶段只定验收条件）。

**不要做**：

- 不要照搬 UE 的 `UObject`/`FArchive`/`FRDGBuilder` 与 Material Graph permutation 体系；只移植本报告第 4 章的纯数学、位布局与判定逻辑。
- 不要把“每顶点一次”改成“全场景预展开 Vertex.Full”；UE 5.6 没有该 Pass，主视图也不需要。
- 不要用逐三角形 draw / 每次三角形一条间接命令替代任务聚合；UE 的提交数是 Bin 数，不是三角形数。
- 不要把 8u 保守带直接删掉、放宽或改成经验误差；若建立共享网格 ABI，必须有设备侧验证与 A16 重建。
- 不要把 `drHardwareZ` / `drPlaneZ` 当成普通冗余删掉；它们是 Maho 当前 ABI 的共边/深度一致性机制。只有在新 ABI 下证明不再需要时才能删除。
- 不要触碰或顺手改造 VSM 模块；本报告的 64-bit VisBuffer、Shading Bins、SW 共享缓存均属于可见性/深度管线，VSM 的深度阵列是独立路径。
- 不要把“UE 无 8u、无软件平面”理解为“Maho 的保证多余”；UE 与 Maho 的数值契约不同，前者的性能优势来自整条管线的成本分层，而不是一条更宽松的误差判定。

---

**最终判断**：UE 5.6 的“千万面不卡”是**几何减法 + 计算复用 + 延迟求值**的组合，不是单点优化：LOD/HZB 先让大多数源三角形根本不进入后续阶段；Binning 只分 Cluster 的材质 Range；SW 用 LDS 复用唯一顶点；HW 用“每调用一个角/每簇唯一顶点导出”避免每面重算；最终只有胜出的像素才解码属性并进入材质 Bin。Maho 当前的强项是任务级两遍 HZB、精确覆盖与 A16 的独立验证；当前真正值得先动的不是遮挡，而是**同一条固定顶点/路由在 Binning、VS、SW 中被重复执行**，以及由此叠加的 8u 回退成本。先做 D1/D2，再谈数值 ABI 与软件任务聚合，收益和风险顺序最稳。
