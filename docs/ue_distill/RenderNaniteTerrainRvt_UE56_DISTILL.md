# UE 5.6 Nanite Terrain + Runtime Virtual Texture + Heightfield Collision + RvtBlend 蒸馏

只读核对 UE 5.6 源码与着色器，未修改任何源文件，也未执行构建。文中路径一律相对 `Engine/`（`Engine/Source/...`、`Engine/Shaders/...`），行号为本次 `read` 实测行号。结论只引用实际读过的行；语料库中若存在局部修改的 RVT 材质类型/工程补丁，本文不予采纳，全部以标准 UE 符号与布局为准。`RvtBlend` 在 UE 中不存在同名符号，见 §0。

本文与下列既有蒸馏合读：
[VSM 静态页缓存](RenderVsmStaticCache_UE56_DISTILL.md)、[Nanite DAG 构建](RenderNaniteDagBuild_UE56_DISTILL.md)、[Nanite 保留面积](NanitePreserveArea_UE56_DISTILL.md)、[纹理驻留](RenderResidency.md)。

---

## 0. 符号核对（先消歧，再给结论）

| 任务中的记法 | 本树实际符号与位置 |
| --- | --- |
| `LandscapeNaniteComponent` 构网 | `ULandscapeNaniteComponent::InitializeForLandscapeAsync`（`Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp:227`）与 `ALandscapeProxy::ExportToRawMeshDataCopy`（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4318`）。没有单独的 "NaniteBuilder 地形专用构网器"，产出流程是 Heightmap → `FMeshDescription` → `UStaticMesh`（Nanite）。 |
| `bLockEdges` | 不存在。Nanite 的"锁边"是**按位置锁定边界顶点**：`FCluster::ExternalEdges` + `FMeshSimplifier::LockPosition`（`Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:541-558`、`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:59-66`）。 |
| `FEdgeHash` | 存在，用于构造簇内邻接（`Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:674`），不是锁边开关。 |
| `ExternalEdges` | 存在，`TArray<int8>`，记录每条有向边跨出当前簇的邻接三角形数（`Engine/Source/Developer/NaniteBuilder/Private/Cluster.h:168-169`、赋值见 `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:138-150`）。 |
| `PreserveArea` / `MaxEdgeLengthFactor` / `bLerpUVs` | 实际字段是 `FClusterDAG::FSettings::bPreserveArea`、`MaxEdgeLengthFactor`、`bLerpUVs`（`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.h:70-81`）。 |
| `RvtBlend` | UE 无此符号。UE 提供的是 `URuntimeVirtualTexture` 的 `WorldHeight` 材质类型（`Engine/Source/Runtime/Engine/Classes/VT/RuntimeVirtualTexture.h:47`、格式 `PF_G16` 见 `Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:562-563`）和一个"高度混合 + 归一化"的材质表达式内核 `UMaterialExpressionLandscapeLayerBlend`（`Engine/Source/Runtime/Landscape/Private/Materials/MaterialExpressionLandscapeLayerBlend.cpp:152-250`）。Prop-Terrain 的 `DeltaHeight` 混合是材质图拼装，不是引擎内置 Block。 |
| `RuntimeVirtualTextureRender` 渲染 `WorldHeight` | 输出通道在 `PackWorldHeight`（`Engine/Shaders/Private/VirtualTextureMaterial.usf:58-63`），打包比例在 `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureRender.cpp:2429-2431`。 |
| Adaptive 页表 | `FAdaptiveVirtualTexture` + shader 侧 `PageTableIndirection`（`Engine/Shaders/Private/VirtualTextureCommon.ush:294-325`）；是否启用由 `URuntimeVirtualTexture::bAdaptive` 与最小尺寸门槛决定（`Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:272-276`、`:294`）。 |
| Heightfield 对角线 | UE 渲染地形与 Chaos HeightField 都固定使用同一条对角线 `(0,0)-(1,1)`，没有运行时翻转；`QF_EdgeTurned` 只是遗留标志位（`Engine/Source/Runtime/Landscape/Classes/LandscapeHeightfieldCollisionComponent.h:180-185` 只有声明，`Private/LandscapeCollision.cpp` 中无使用）。 |

---

## 1. 工业实践总览与模块入口索引

| 主题 | 入口文件 | 关键行 |
| --- | --- | --- |
| Nanite 地形构建调度 | `Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp` | 227-248（异步构建）、269-274（MeshDescription 来源）、299-314（禁止重算法线 + Nanite 设置）、318-340（导出参数/UV）、368-405（DDC 缓存）、449-595（BatchBuild） |
| 地形源数据 → MeshDescription | `Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp` | 4224-4281（`MakeAsyncNaniteBuildData`）、4318-4848（`ExportToRawMeshDataCopy`） |
| Nanite 组件划分 | `Engine/Source/Runtime/Landscape/Classes/LandscapeProxy.h`、`Engine/Source/Runtime/Landscape/Private/Landscape.cpp` | `NaniteComponentMaxSide=8`、`NaniteMaxComponents=64`（`Engine/Source/Runtime/Landscape/Classes/LandscapeProxy.h:1101-1105`）；按空间排序切分（`Engine/Source/Runtime/Landscape/Private/Landscape.cpp:7001-7024`） |
| 高度/法线编码 | `Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h` | 13-16、26-36、38-44、52-59、211-253 |
| 法线生成（逐三角累计） | `Engine/Source/Runtime/Landscape/Private/LandscapeEditInterface.cpp` | 304-321、574-592、627-628 |
| Marching Squares 挖洞 | `Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp` | 4117-4123（QuadPattern）、4125-4219（16 case） |
| Nanite 簇简化/锁边 | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp`、`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp` | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:432-620`、`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:306-490`、`:760-939` |
| 二次误差简化内核 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.h`、`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp` | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.h:45-73`；`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:59-66,284-290,401-418,540-570,943-1058` |
| RVT 资产与变换 | `Engine/Source/Runtime/Engine/Classes/VT/RuntimeVirtualTexture.h`、`Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp` | `Engine/Source/Runtime/Engine/Classes/VT/RuntimeVirtualTexture.h:34-43,81-95,121-139`；`Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:381-420,546-611,733-743` |
| RVT 世界体积与纹理网格吸附 | `Engine/Source/Runtime/Engine/Private/Components/RuntimeVirtualTextureComponent.cpp` | 322-325、334-343 |
| RVT 页渲染与通道 | `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureRender.cpp`、`Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp`、`Engine/Shaders/Private/VirtualTextureMaterial.usf`、`Engine/Shaders/Private/VirtualTextureCompress.usf` | RVR `:1015-1051`、`:2429-2431`；RVTP `:187-205`；VM usf `:120-140`；VC usf `:226-278`、`:284-331`、`:356-414` |
| VT 页表/反馈/物理池 | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp`、`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp`、`Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.cpp`、`Engine/Source/Runtime/Renderer/Private/VT/AllocatedVirtualTexture.cpp` | VTS `:1507-1540`、`:1687-1804`、`:1892-1962`、`:2783-2915`；TPP `:244-347`；VPS `:259-295`；AVT `:486-549` |
| Shader 侧页表/物理采样 | `Engine/Shaders/Private/VirtualTextureCommon.ush`、`Engine/Shaders/Private/PageTableUpdate.usf`、`Engine/Shaders/Private/GPUFeedbackCompaction.usf` | VTC `:159-247`、`:253-374`、`:759-812`、`:815-880`；PTU `:31-84`；GFC `:57-80`、`:144-208`、`:359-395` |
| 材质层 RVT 采样 | `Engine/Source/Runtime/Engine/Private/Materials/MaterialExpressions.cpp` | 3313-3454、3476-3489、3491-3542、3544-3643 |
| Heightfield 碰撞 | `Engine/Source/Runtime/Landscape/Classes/LandscapeHeightfieldCollisionComponent.h`、`Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/HeightField.h`、`Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/HeightField.cpp`、`Engine/Source/Runtime/Landscape/Private/LandscapeCollision.cpp` | 头 `:60-66`、`:180-185`；Chaos `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/HeightField.h:496-510`、`Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/HeightField.cpp:763-787`、`:920-973`；碰撞 `:379-382`、`:1205-1206`、`:1299-1311` |
| VSM 静态页与 Nanite | `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageOverlap.ush`、`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp` | NCC `:672-682`、`:741-745`、`:802`；PCC `:79-101`；PO `:313-325`、`:385-405`；NCR `:129-135`、`:3862-3866` |

---

## 2. 核心架构、管线阶段与数据流图

### 2.1 Landscape Nanite 地形构建管线

```
ALandscapeProxy
  └─ NaniteComponents[i] = ULandscapeNaniteComponent（每 64 个 LandscapeComponent 一个，8x8 网格切分）
       │  LandscapeProxy.h:1101-1105 / Landscape.cpp:7001-7024
       ▼
  InitializeForLandscapeAsync
       ├─ LandscapeSubSystem 登记异步构建（LandscapeNaniteComponent.cpp:237-241）
       ├─ 在 GameThread 预建 UStaticMesh（LandscapeEdit.cpp:4276-4278）
       ├─ 导出任务：MakeAsyncNaniteBuildData
       │     · 单次全局 LOD = clamp(NaniteLODIndex, 0, ceil(log2(SubsectionSizeQuads+1))-1)   LandscapeEdit.cpp:4228-4231
       │     · 逐组件拷 HeightAndNormalData（FColor: R/G=16bit height，B/A=2ch normal）+ Visibility  LandscapeEdit.cpp:4258-4273
       │     · 一组组件一个材质槽 "LandscapeMat_N"；>NANITE_MAX_CLUSTER_MATERIALS 仅告警          LandscapeEdit.cpp:4242、4253-4256
       │     · 高度图尺寸 = ((SubsectionSizeQuads+1)*NumSubsections) >> LOD                LandscapeEdit.cpp:4269
       ▼
  ExportToRawMeshDataCopy
       ├─ 3x3 邻居查询，逐条边决定是否生成裙边（邻组件缺失或不在本次导出集合）  LandscapeEdit.cpp:4409-4418
       ├─ 每组件顶点网格 + 裙边 padding，顶点 = CDI.GetLocalVertex(clamp)         LandscapeEdit.cpp:4494-4547
       │     skirt: Diff = 外侧邻高 - 边高; Z -= max(Diff,0) + SkirtDepth        LandscapeEdit.cpp:4533-4545
       ├─ 逐 quad：QuadPattern 取 4 角，固定对角线 (0,0)-(1,1)                    LandscapeEdit.cpp:4117-4123, 4617-4631
       │     有 Visibility 时走 16-case Marching Squares 挖洞                     LandscapeEdit.cpp:4632-4645, 4125-4219
       ├─ 顶点按位置去重（每组件/每 subsection split 独立哈希，防跨 split UV 缝被误合）  LandscapeEdit.cpp:4592-4607, 4676-4699
       ├─ 逐顶点写 TangentX/TangentY/Z（法线位置双线性后归一化）                   LandscapeEdit.cpp:4559-4590, 4726-4737
       ├─ UV0=TerrainXY、UV1=TerrainXZ、UV2=LightmapUV、UV3=WeightmapUV           LandscapeEdit.cpp:328-332, 4739-4800
       └─ 每 3 个索引一个三角面，跳过退化三角面，边硬度=false                       LandscapeEdit.cpp:4816-4841
       ▼
  FMeshDescription → CommitMeshDescription → UStaticMesh::BatchBuild（Nanite 数据构建）
       LandscapeNaniteComponent.cpp:425-437、475、577-595
       │  BuildSettings：不重算法线/切线、不删退化、不生成 lightmap UV         :299-305
       │  NaniteSettings：bEnabled、FallbackPercentTriangles=0.01、FallbackRelativeError=1、
       │       PositionPrecision=log2(scale)+NanitePositionPrecision、
       │       MaxEdgeLengthFactor=NaniteMaxEdgeLengthFactor                    :307-314
       ▼
  ULandscapeNaniteComponent::CreateSceneProxy → Nanite 场景代理               LandscapeRender.cpp:5176、5249
```

关键结论：
- **同一 Nanite 地形的 LOD 是全局的**（`NaniteLODIndex`，默认 0），不是每块单独挑 LOD；切分只发生在"每 64 个组件拆成一个 StaticMesh"这一层（`Engine/Source/Runtime/Landscape/Classes/LandscapeProxy.h:1101-1105`），因此不同 Nanite 网格之间只能靠**裙边**补缝。
- 组内没有共享顶点表：每个 `ULandscapeComponent` 各自拥有顶点索引，跨组件边界顶点只是**位置相同**，靠位置去重/位置锁边在 Nanite 内重建拓扑（见 §2.2）。
- 顶点法线**不是中心差分/Sobel**，而是与三角剖分一致的"逐面法线累计再归一化"（`Engine/Source/Runtime/Landscape/Private/LandscapeEditInterface.cpp:304-321`），并只存 X/Y 两通道，Z 由 `sqrt(1-x²-y²)` 还原（`Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h:52-59`）。

### 2.2 Nanite 簇 DAG 的锁边与无缝保证

```
叶子簇 FCluster（三角数 ≤ ClusterSize）
  BuildAdjacency：以顶点位置哈希找共享边 (FEdgeHash)                 Cluster.cpp:671-692
  逐有向边统计跨出本簇的邻接三角形数 → ExternalEdges[i] (int8)         Cluster.cpp:138-150
       ▼
父子归并（ClusterDAG::ReduceMesh）
  ├─ 同层簇间按"外部边位置反向哈希"找匹配，得 AdjacentClusters 权重   ClusterDAG.cpp:306-443
  ├─ 邻接边权重 NumSharedEdges*(siblings?1:16)+4，促使相邻簇同组       ClusterDAG.cpp:467-478
  ├─ 图划分簇组（MinGroupSize=8, MaxGroupSize=32）                    ClusterDAG.cpp:202-203, 445-490
  ▼
FCluster::Simplify（父簇）
  ├─ 逐 ExternalEdges!=0 的边，把两个端点位置 LockPosition            Cluster.cpp:541-558
  ├─ LockedEdges 记录 (pos0,pos1)→AdjCount，简化后重建 ExternalEdges  Cluster.cpp:586-604
  ├─ Simplify 中：两端都锁 → +LockPenalty(1e8)；单端锁 → 新位置取锁端点   MeshSimplify.cpp:401-418
  ├─ 折叠后若任一端曾锁，则新顶点继续打锁                              MeshSimplify.cpp:604-606
  └─ 属性：单端锁时属性不插值，直接取最近的原始顶点                    MeshSimplify.cpp:476-498
       ▼
MaxEdgeLengthFactor>0：对受影响三角，Error=max(Error, |NewPos-p|²/Factor²)   MeshSimplify.cpp:552-570
```

**为什么不会产生 T-junction / 裂缝**：
1. 每个簇的"跨簇边"两端顶点被锁定；简化不允许移动锁定顶点（`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:401-418`），且两端都锁的边折叠会附加 `LockPenalty=1e8`（`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.h:72`、`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:401-402`），实际上禁止沿边界折叠。
2. 父簇重建 `ExternalEdges` 时用**位置精确匹配**原有边界边（`Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:586-604`），因此边界顶点链在每一级父簇中都存在；同一位置在相邻簇/父簇间一一对应。
3. 相邻簇被高权重绑进同一组（`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:477`），降低两侧落在不同 LOD 层级的概率。
4. 地形 Nanite 网格层面，跨 Nanite 网格（每 64 组件一个）的边界没有共同顶点，只能靠裙边；裙边只在边的**邻居缺失或不在导出集合**时生成（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4414-4418`），且裙边顶点额外下压了"外侧抬升量"（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4537-4544`），保证不会露出地表。

### 2.3 RVT 管线（生产者 → 反馈 → 页表 → 物理页 → 采样）

```
URuntimeVirtualTexture（资产）
  ├─ GetProducerDescription：TileSize/TileBorder/MaxLevel/Block 数量/层格式/LayerSRGB   RuntimeVirtualTexture.cpp:381-440
  ├─ Initialize(VolumeToWorld, WorldBounds)：写 3 个 WorldToUV uniform + WorldHeight 解包参数
  │       WorldToUV0 = 原点；WorldToUV1/2 = 单位轴 / 轴缩放                              :733-743
  └─ 页表尺寸（adaptive 时分两级）                                                        :266-297、:374-379
       ▼
URuntimeVirtualTextureComponent（体积 Actor）
  ├─ Bounds = 单位盒经组件变换后的世界盒（即虚拟纹理体积的 Z 上下界）                       RuntimeVirtualTextureComponent.cpp:322-325
  ├─ 世界盒 → UV 矩形（Dirty/Preload）                                                  RuntimeVirtualTextureSceneProxy.cpp:177-203
  └─ 半纹素网格吸附：Offset = RelScale * -0.5 / VT->GetSize()（Z 不偏）                  RuntimeVirtualTextureComponent.cpp:334-343
       ▼
FRuntimeVirtualTextureProducer（按需烘焙）
  ├─ 虚拟地址 (Morton) → UV(X/Divisor, Y/Divisor)，页面渲染范围向外扩 1 个 border        RuntimeVirtualTextureProducer.cpp:187-198
  ├─ 物理目标矩形 = pPageLocation * (TileSize + 2*TileBorder)                            :200-205
  ├─ 材质按 MaterialType 输出 MRT（见 §3.4），WorldHeight 走 PackWorldHeight            VirtualTextureMaterial.usf:92-140
  └─ 压缩 Pass（BC1/BC3/BC5/YCoCg）写入物理图集页                                          VirtualTextureCompress.usf:226-414
       ▼
VRTS 页申请/反馈  ←→  物理页池（LRU）
  ├─ 像素着色器：页表 Load → PackedRequest 写入 Feedback Buffer 每 N 像素一次             VirtualTextureCommon.ush:61-78、:366-373
  ├─ GPU 压缩去重（哈希表 + 计数）                                                       GPUFeedbackCompaction.usf:144-208、:359-395
  ├─ CPU 回读环形缓冲（MaxTransfers=8，GPU fence，不阻塞）                               VirtualTextureFeedback.h:60-70
  ├─ CPU 合并相同请求，延迟 3 帧消费                                                     VirtualTextureSystem.cpp:1507-1540、:2909-2914
  ├─ 解码请求：ID=vAddr>>28、vLevel=vLevelPlusOne-1、vPage X/Y 左移 vLevel                :1692-1708
  ├─ 已驻留：AddPageUpdate 刷 LRU；未驻留：找最近已驻留粗级页并直接映射到请求级页表项      :1723-1761、:1892-1946
  └─ 仍然未驻留：请求更粗 1~2 级的预取页，避免突跳                                       :1948-2022
       ▼
FSample：VTComputePhysicalUVs
  pUV = pPage*pPageSize + (frac(UV)*vPageSize + vPageBorderSize)                          VirtualTextureCommon.ush:793-812
```

### 2.4 视觉网格与物理 HeightField 的三角剖分一致性

```
渲染 (LandscapeEdit.cpp:4117-4123, 4624-4630)
  QuadPattern = [(0,0),(0,1),(1,1),(1,0)]，三角形 {0,1,2} 与 {0,2,3}
  ⇒ 对角线固定为 (0,0)-(1,1)，与导入法线时使用的三角形完全一致 (LandscapeEditInterface.cpp:3401-3413)
物理 (Chaos HeightField.cpp:937-969, HeightField.h:496-510)
  Pts = [(x,y),(x+1,y),(x,y+1),(x+1,y+1)]
  FractionX < FractionY → 三角 (P0,P3,P2)；否则 (P0,P1,P3)
  ⇒ 两条分支共用对角线 (0,0)-(1,1)
```

结论：**视觉与物理的 quad 对角线方向一致，均由 (0,0)-(1,1) 固定**；不存在"某块地形 QF_EdgeTurned 翻转对角线"的实现，若 Maho 想自定义翻转，必须同时写入视觉网格与高度场，否则必然出现悬空/穿模。

---

## 3. 关键数据结构、内存/GPU Buffer 布局与并发同步

### 3.1 Landscape 高度图 FColor 打包（8B/texel）

`Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h:26-59`

| 通道 | 含义 | 解码 |
| --- | --- | --- |
| R | `height >> 8` | `Height = (R<<8) \| G`（`:211-215`） |
| G | `height & 255` | 同上 |
| B | `Round(127.5 * (Nx + 1))` | `Nx = 2*B/255 - 1`（`:54-55`） |
| A | `Round(127.5 * (Ny + 1))` | `Ny = 2*A/255 - 1`（`:56`），`Nz = sqrt(max(1 - Nx² - Ny², 0))`（`:57`） |

- 高度到局部空间：`LocalHeight = (H - 32768) * (1/128)`（`:13`、`:28-31`）；反向 `H = round(clamp(height*128 + 32768, 0, 65535))`（`:14`、`:33-36`）。即 1 个 uint16 步长 = 1/128 局部 Z 单位。
- 局部顶点：`X = ScaleFactor * LocalX`，`Y = ScaleFactor * LocalY`，`ScaleFactor = ComponentSizeQuads/(ComponentSizeVerts-1)`（`:217-227`）。
- 由法线重建切线基：`Tx = (-Nz, 0, Nx)`，`Ty = (0, Nz, -Ny)`，`Tz = N`（`:246-253`）。**这只保证与法线垂直，不正交化**（随后在导出时做了归一化，`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4582-4588`）。

### 3.2 Nanite 地形导出（MeshDescription）

- 顶点按**位置**去重，`TPointHashGrid3<FVertexID,float>`，每组（组件×subsection split）独立（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4592-4607`、`:4676-4699`）。这决定了：相邻组件即使不共享顶点索引，也会在 Nanite 构建期因位置相同合并/匹配。
- 多边形组 = 组件（材质槽 `LandscapeMat_N`，`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4506-4510`）；Nanite 网格最多 4 个 UV 集（`Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp:338-340`）。
- 顶点属性布局：位置 3 float、TangentX/TangentY/TangentZ、BinormalSign、4 个 UV（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4803-4814`）；光照贴图分辨率按导出范围与 `StaticLightingResolution` 估算（`Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp:342-366`）。
- 裙边算额外一圈（`XPadding/YPadding ∈ {0,1}`），只有"邻居缺失或不在导出集合"的边才 +1（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4414-4427`）。

### 3.3 RVT 页表 / 反馈 / 物理图集

**页表项（每层一张、带 mip，`Texture2D<uint4>`；每项 32bit）**

`Engine/Shaders/Private/PageTableUpdate.usf:67-83` + 解码 `Engine/Shaders/Private/VirtualTextureCommon.ush:793-812`

| 位域 | 宽度 | 含义 |
| --- | --- | --- |
| 0..3 | 4 | `vLevel`（mip 级） |
| 4..(4+W-1) | W=6（16bit 页表）/8（32bit 页表） | `pPageX` |
| (4+W)..(4+2W-1) | W | `pPageY` |

- 0 值代表"未映射"：`IsValid = ((Packed>>4)!=0)`（`Engine/Shaders/Private/VirtualTextureCommon.ush:786-789`）；物理页 0 保留为哨兵（`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:10`）。
- 页表 mip 级：`PageTable0.Load(int3(vPageX, vPageY, vLevel))`，页坐标先按 `>>vLevel` 缩放（`Engine/Shaders/Private/VirtualTextureCommon.ush:336-340`）。

**反馈请求（PS 写 StructuredBuffer<uint>，每像素至多一个请求）**

`Engine/Shaders/Private/VirtualTextureCommon.ush:365-373`；CPU 解码 `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:1692-1708`

| 位域 | 含义 |
| --- | --- |
| 0..11 | `vPageX`（相对 vLevel） |
| 12..23 | `vPageY` |
| 24..27 | `vLevel+1`（0 表示请求了负级别，CPU 侧会 clamp 到 0；用于"分辨率不足"识别） |
| 28..31 | PageTableID（`SpaceID << 28`，见 `Engine/Source/Runtime/Renderer/Private/VT/AllocatedVirtualTexture.cpp:521`） |

- 采样时派生 mip：`MipLevel = MipLevelAniso2D(dUVdx,dUVdy,MaxAnisoLog2) + MipBias + GlobalVTBias + 随机噪声`（`Engine/Shaders/Private/VirtualTextureCommon.ush:263-291`），`MipLevelFrac` 留给软件三线性/物理纹理各向异性采样。
- 反馈落盘：像素按 `SV_Position & Mask` 选点（`VirtualTextureFeedbackMask/Shift/JitterOffset/BufferSize` 来自 View uniform），`InterlockedAdd` 追加，写满即止（`Engine/Shaders/Private/VirtualTextureCommon.ush:61-78`）。
- GPU 去重：哈希表（线性探测 32 步）+ `InterlockedAdd` 计数；压实后 `uint2` 第二分量存入 `count << CompactedFeedbackCountShiftBits`（`Engine/Shaders/Private/GPUFeedbackCompaction.usf:144-180`、`:185-207`、`:359-395`）。
- CPU 端：先合并相同 PageId 的连续段（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:1513-1539`），再按 (page, count) 建请求；反馈数据来自 3 帧前（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:2910-2913`）。
- 回读：`FVirtualTextureFeedback` 以最多 8 个 ring item + fence 做异步 GPU→CPU，不阻塞地 `Map()`（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedback.h:60-82`）。

**物理图集与页内排布**

| 量 | 值 | 出处 |
| --- | --- | --- |
| 物理页边长 | `TileSize + 2*TileBorderSize` | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureProducer.cpp:76` |
| 图集总尺寸 | `SizeInTiles * PhysicalTileSize` | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.h:111-117` |
| 页内物理 UV | `pPage*pPageSize + frac(UV)*vPageSize + vPageBorderSize` | `Engine/Shaders/Private/VirtualTextureCommon.ush:793-812` |
| uniform 打包 | `vPageSize=vPage/TexSize`，`vPageBorder=Border/TexSize`，`pPageSize=(vPage+2*Border)/TexSize` | `Engine/Source/Runtime/Renderer/Private/VT/AllocatedVirtualTexture.cpp:524-549` |
| 页内 border 内容来源 | 渲染页时 UV 范围外扩 `UVSize * Border/TileSize` | `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp:187-198` |
| TileSize/Border 默认 | 256 / 4（`TileSize=1<<clamp(n+6,6,10)`；`Border=2*clamp(n,0,4)`） | `Engine/Source/Runtime/Engine/Classes/VT/RuntimeVirtualTexture.h:39`、`:43`、`:129`、`:132` |

**LRU 与回退**

- 空闲/候选集是 `FBinaryHeap<uint32,uint16>`，键 `(Frame<<4) | (Local_vLevel & 0xf)`；同一帧内更粗的 level 更靠前 → 先淘汰（`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:281-306`、`:328-347`）。被锁页从堆中移除，永不淘汰（`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:334-338`、`.h:113-116`）。
- 分配即"抢占 LRU 页"，并先把旧映射全部 unmap（`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:288-306`）；池满时断言 `NumPagesAllocated == NumPages`（`:286`）。
- 请求页不在池中时：`FindNearestPageAddress` 向上找最近已驻留粗级页（`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:244-258`），然后把该粗页**直接写进请求级的页表项**（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:1929-1944`），同时预取中间级 1~2 级（`:1948-1960`）。这是"物理页不足时回退到更粗已驻留 mip"的具体实现。
- 池内页面无效时，采样回退到固定 `FallbackValue`（打包在 VT uniform 中，`Engine/Source/Runtime/Renderer/Private/VT/AllocatedVirtualTexture.cpp:534`、`Engine/Shaders/Private/VirtualTextureCommon.ush:771-782`、`:839-842`），不是黑/白闪烁。
- 驻留率自适应 Mip Bias：`r.VT.Residency.UpperBound=0.95 / LowerBound=0.95 / LockedUpperBound=0.65 / AdjustmentRate=0.2 / MaxMipMapBias=4`（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.cpp:21-55`），按可见页驻留率积分调整（`:259-295`）。

### 3.4 RVT 通道打包布局

采样 MRT 输出（`Engine/Shaders/Private/VirtualTextureMaterial.usf:120-140`）：

| MaterialType | MRT0 | MRT1 | MRT2 |
| --- | --- | --- | --- |
| BaseColor | `float4(BaseColor,1)` | — | — |
| BaseColor_Normal_Roughness | `float4(sRGB(BaseColor),1)` | `(Nx, Roughness, Ny, 1)` | — |
| BaseColor_Normal_Specular | `float4(BaseColor,1)` | `(Nx, Ny, Mask, 1)` | `(Specular, Roughness, Nz, 1)` |
| Mask4 | `(Mask4.xyz,1)` | `(Mask4.w,0,0,1)` | — |
| WorldHeight | `(PackedHeight,0,0,1)` | — | — |

压缩后物理层布局（`Engine/Shaders/Private/VirtualTextureCompress.usf:226-278`、`:284-331`、`:336-350`、`:356-414`）与采样解包（`Engine/Shaders/Private/VirtualTextureCommon.ush:932-986`、`Engine/Source/Runtime/Engine/Private/Materials/MaterialExpressions.cpp:3340-3400`）：

| MaterialType | 物理层 | 布局 | 解包 |
| --- | --- | --- | --- |
| BaseColor_Normal_Roughness | L0=BC1（非 sRGB 格式，内部做 sRGB 编码） | BaseColor | `BaseColorSRGB` |
|  | L1=BC3 | RGB=(Nx, Rough, Ny)，A=1（恒为 1） | 法线 `NormalBGR565` 取 (x,z)+Nz 正 |
| BaseColor_Normal_Specular | L0=BC3(sRGB) | RGB=BaseColor，A=Nx | `NormalBC3BC3` 取 (L0.a, L1.a, L1.b) |
|  | L1=BC3 | RGB=(Spec, Rough, Nz)，A=Ny |  |
| ..._YCoCg | L0=BC3 | YCoCg：`Scale=1/((255/8)*B+1)`，`Y=A` | `VirtualTextureUnpackBaseColorYCoCg` |
|  | L1=BC5 | Nx/Ny |  |
|  | L2=BC1 | (Spec, Rough, Mask) |  |
| WorldHeight | L0=G16（`PF_G16`） | 0..1 量化高度 | `height = r*HeightRange + MinZ` |

WorldHeight 编解码互为逆运算：
- 烘：`PackHeight = (1/HeightRange, -MinZ/HeightRange)`，`PackedHeight = saturate(WorldZ * PackHeight.x + PackHeight.y)`（`Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureRender.cpp:2429-2431`、`Engine/Shaders/Private/VirtualTextureMaterial.usf:58-63`）。
- 解：`WorldHeightUnpackParameter = (HeightRange, MinZ, 0, 0)`（`Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:739-740`），`UnpackHeight(r, bias) = r*scale + bias`（`Engine/Shaders/Private/VirtualTextureCommon.ush:975-979`）。
- `HeightRange = max(WorldBounds.Max.Z - WorldBounds.Min.Z, 1)`，世界盒来自 RVT 体积组件 Bounds（`Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureSceneProxy.cpp:35` 传入 `Initialize`）。**量化步长 = HeightRange/65535**，是 `DeltaHeight` 混合精度的硬上限。

### 3.5 并发与同步

- Nanite 地形构建在异步任务/线程池中跑，可取消、可 DDC 读写；停摆检测阈值 3 分钟（`Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp:51-104`）；导出 DDC key 包含 ProxyContentId + 版本 UUID + 组件 SectionBase 列表（`:276-297`）。
- Nanite DAG 构建：`AdjacentClusters` 的键按子簇 GUID 强制排序，父簇按 GUID 排序，保证多线程构建确定性（`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:414-419`、`:545-561`）；并发写入的哈希表需 `Add_Concurrent`（`:320-349`）。
- VT 系统：反馈分析/请求收集按页切分任务并行（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:1542-1620`、`:2783-2879`），结果合并；页池更新用 `FCriticalSection`，批量更新先 `TryLock` 避免卡顿，满批再强制加锁（`:1622-1671`）；LRU 更新在任务末尾统一加锁一次（`:2050-2070`）。
- 页表更新用 GPU vertex-shader 放大单条 16 字节记录到 4 个角并以 1/2/4 通道写回（`Engine/Shaders/Private/PageTableUpdate.usf:21-110`）。

---

## 4. 可复用复杂数学工具与算法清单

| # | 名称 | UE 路径:行号 | 公式/核心片段 | 复用级别 |
| --- | --- | --- | --- | --- |
| 1 | 16bit 高度编解码 | `Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h:13-14,26-36` | `h=(H-32768)/128`；`H=round(clamp(h*128+32768,0,65535))` | direct-port |
| 2 | 2 通道法线解包 | `Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h:52-59` | `n.xy=2*BGR/255-1; n.z=sqrt(max(1-n.x²-n.y²,0))` | direct-port |
| 3 | 由法线构造切线基 | `Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h:246-253` | `Tx=(-Nz,0,Nx); Ty=(0,Nz,-Ny)` | adapt-interface |
| 4 | 逐三角面法线累计（与 quad 对角线一致） | `Engine/Source/Runtime/Landscape/Private/LandscapeEditInterface.cpp:304-321` | `N[v] += FaceNormal(tri)`，`FaceNormal = normalize((V00-V10)×(V10-V11))` | direct-port |
| 5 | 裙边顶点外推 | `Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4533-4545` | `z -= max(outerEdgeHeight - edgeHeight, 0) + SkirtDepth` | direct-port |
| 6 | 法线位置双线性 | `Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4559-4590` | 四角切线 `BiLerp` 后各自 `Normalize` | adapt-interface |
| 7 | Marching Squares 挖洞 | `Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4125-4219` | 4 角阈值化 → 16 case → 边插值 `(thr-v0)/(v1-v0)`，`Threshold=2/3`（`Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h:19`） | adapt-interface |
| 8 | Nanite 外部边统计 | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:138-150` | `AdjCount = |{邻接三角形 ∈ 其他簇}|`，非 0 即边界边 | direct-port |
| 9 | 簇边界顶点锁定 | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:541-558` | 对每条外部边两端 `LockPosition`（按位置哈希，而非索引） | direct-port |
| 10 | 锁点简化代价 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:401-418` | 两端锁 → `+LockPenalty`；单端锁 → `NewPos = 锁端点` | direct-port |
| 11 | 锁定传播 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:604-606` | 折叠后若任一端曾锁，新顶点继续锁 | direct-port |
| 12 | 锁点属性拷贝 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:476-498` | `bLocked0 != bLocked1` 时按"先远后近"覆盖属性，避免跨 wedge 插值 | direct-port |
| 13 | 最大边长误差项 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:552-570` | `Error = max(Error, |NewPos-p|² / Factor²)` | direct-port |
| 14 | 保留面积/表面误差上限 | `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:540-550,1187` | `Error=min(Error, SurfaceArea)`；退化三角组直接取满面积 | reference-only |
| 15 | 簇间无缝分组权重 | `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:467-478` | `NumSharedEdges*(siblings?1:16)+4` | direct-port |
| 16 | RVT 世界→UV | `Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:735-737`；`Engine/Shaders/Private/VirtualTextureCommon.ush:879-900` | `UV = (dot(P,O_x)/scaleX, dot(P,O_y)/scaleY)`，`P = World - Origin`（带旋转） | direct-port |
| 17 | RVT 世界高度打包 | `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureRender.cpp:2429-2431`；`Engine/Shaders/Private/VirtualTextureMaterial.usf:58-63` | `p = saturate(z/HeightRange - MinZ/HeightRange)` | direct-port |
| 18 | RVT 世界高度解包 | `Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:739-740`；`Engine/Shaders/Private/VirtualTextureCommon.ush:975-979` | `z = p*HeightRange + MinZ` | direct-port |
| 19 | 页表位域打包/解码 | `Engine/Shaders/Private/PageTableUpdate.usf:79-83`；`Engine/Shaders/Private/VirtualTextureCommon.ush:793-812` | `vLevel | pPage.x<<4 | pPage.y<<(4+W)` | direct-port |
| 20 | 反馈请求位域 | `Engine/Shaders/Private/VirtualTextureCommon.ush:365-373` | `pPageX(12) | pPageY<<12 | (vLevel+1)<<24 | TableID<<28` | direct-port |
| 21 | 物理 UV + border | `Engine/Shaders/Private/VirtualTextureCommon.ush:793-812` | `pUV = pPage*pitch/tex + frac(UV)*(vPage/tex) + border/tex` | direct-port |
| 22 | VT mip 选择（Aniso2D + 噪声） | `Engine/Shaders/Private/VirtualTextureCommon.ush:131-155,263-291` | `Min/MaxLevel=0.5*log2(max(min/max(px,py),eps))`，`Level=Max-min(Max-Min,MaxAniso)` | direct-port |
| 23 | 地址模式（含防越界 clamp） | `Engine/Shaders/Private/VirtualTextureCommon.ush:103-129` | clamp 到 `1 - 1/65536`，避免页坐标 overflow | direct-port |
| 24 | LRU 键与淘汰顺序 | `Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:281-306`；`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.h:99-127` | key=`(Frame<<4)|(Local_vLevel&0xF)`，小根堆 | adapt-interface |
| 25 | 最近已驻留 mip 查找 | `Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:244-258` | 每升一级 `vAddress >>= 2`（2D Morton 每级 2bit） | direct-port |
| 26 | 页表 4 级写回（VS 展开） | `Engine/Shaders/Private/PageTableUpdate.usf:21-84` | Morton 反编码 `ReverseMortonCode2` + 4 角 quad 覆盖 | reference-only |
| 27 | GPU 反馈去重 | `Engine/Shaders/Private/GPUFeedbackCompaction.usf:144-180,359-395` | 32 步线性探测哈希 + 原子计数 + 压实 | adapt-interface |
| 28 | YCoCg 解包 | `Engine/Shaders/Private/VirtualTextureCommon.ush:932-940` | `Scale=1/((255/8)*B+1); C=(RGB-128/255)*Scale` | direct-port |
| 29 | BC 法线解包 | `Engine/Shaders/Private/VirtualTextureCommon.ush:942-973` | `n.xy=p*255/127-1; n.z=sqrt(saturate(1-|n.xy|²))*sign` | direct-port |
| 30 | 高度混合权重内核 | `Engine/Source/Runtime/Landscape/Private/Materials/MaterialExpressionLandscapeLayerBlend.cpp:188-201,239-243` | `w'=clamp(lerp(-1,1,w)+H, 1e-4, 1)`；`w_norm=w'/Σw'` | direct-port |
| 31 | 零和归一化保护 | `Engine/Source/Runtime/Landscape/Private/Materials/MaterialExpressionLandscapeLayerBlend.cpp:556-565` | `Σw' = max(1e-4, Σw')` | direct-port |
| 32 | HeightField 重心采样/法线 | `Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/HeightField.cpp:937-969` | 按 `fracX<fracY` 选三角，`GetBaryCentric2D`；法线 `cross(AB,AC).GetUnsafeNormal()` | direct-port |
| 33 | 高度场→物理缩放 | `Engine/Source/Runtime/Landscape/Private/LandscapeCollision.cpp:379-382` | `scale=(LandscapeScale.XY*CollisionScale, LandscapeScale.Z/128)` | direct-port |

> 注：#18 的常量来源与 #17 必须配对；语料库中 `WorldHeightUnpack` 是 `Float2(HeightRange, MinZ)`（`Engine/Source/Runtime/Engine/Private/Materials/MaterialExpressions.cpp:3636-3637`、`Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:691`）。
> 注：#22 在 `px/min` 为 0 时 `log2(0)` 会得到 `-inf`，本语料库在 `max(min(px,py), 1e-20)` 处做了下限（`Engine/Shaders/Private/VirtualTextureCommon.ush:147-149`），移植时不可省。

---

## 5. 工业避坑与边界条件

### 5.1 地形构网 / 边界

1. **导出 LOD 必须全局统一**：`MakeAsyncNaniteBuildData` 对 `NaniteLODIndex` 做一次 clamp，所有组件用同一 `ExportLOD`（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4228-4231`）；任何"每块不同地形 LOD"都会在组件边界造出不可匹配的顶点密度。
2. **剔除会改变邻接判断**：裙边只在"邻居为空或不在本次导出集合"时生成（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4414-4418`）；如果按组件数组索引切片（每 64 个切一个 Nanite 网格，`Engine/Source/Runtime/Landscape/Classes/LandscapeProxy.h:1101-1103`），边界一定落在切分处，因此 `NaniteMaxComponents` 的选取直接决定裙边数量与视觉缝合风险。
3. **split 顶点不跨 subsection 去重**：`NumSplits` 仅当请求 HeightmapUV/WeightmapUV 时为 `NumSubsections`（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4458-4475`），去重哈希表按 split 分开（`:4598-4607`），从而保留 subsection 之间的 UV 缝。
4. **导出默认不重算法线**：`bRecomputeNormals=false, bRecomputeTangents=false, bRemoveDegenerates=false`（`Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp:299-305`），因此法线必须与三角剖分同源（§2.4）。
5. **`NaniteMaxEdgeLengthFactor` 默认 16**（`Engine/Source/Runtime/Landscape/Classes/LandscapeProxy.h:479`），它把边折叠误差项并入简化目标，控制三角面最大边长相对尺寸；`NanitePositionPrecision` 默认 0，最终精度为 `log2(absMaxScale) + 该值`（`Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp:312-314`），不是世界单位常量。
6. **Nanite 网格材质上限**：超过 `NANITE_MAX_CLUSTER_MATERIALS` 只打 Warning 不中断（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4253-4256`），但构建结果不符合预期，必须在切分前约束材质槽数。
7. **裙边深度不能只写小数**：裙边额外下压"外侧邻高 − 边高"的正部（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4537-4544`），否则陡坡上 0.1 的深度不足以压到邻居下方。

### 5.2 Nanite 簇简化 / T-junction

8. **边界锁定是位置锁定，索引无用**：`LockPosition` 用 `HashPosition` 找所有同位置 corner（`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:59-66`，哈希见 `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.h:15-30`）；若地形导出产生浮点误差导致同位置顶点不完全相等，锁边会静默失效。导出时 `RelativeToProxy` 变换 + 固定 `ComponentToExportCoordinatesTransform`（`Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp:4442-4453`）是保证同位置 bitwise 相等的前提。
9. **锁点属性不插值**：单端锁时属性直接取最近顶点（`Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp:476-498`），UV 法线不跨边界混合，这也是抗 T-junction 的必要行为。
10. **失败重试必须从原始子簇重来**：`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:923-925` 注释明确——在已简化簇上继续简化会破坏 `ExternalEdges` 与 `LODError`。
11. **`bPreserveArea` 提高内存/体素开销**（`Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp:795`、`Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:576-579`），仅在需要保留表面积时开启（树叶/布料）。

### 5.3 RVT

12. **零和权重除零**：`UMaterialExpressionLandscapeLayerBlend::Compile` 在需要重归一化（存在 HeightBlend 层）时直接用 `1/WeightSum`（`Engine/Source/Runtime/Landscape/Private/Materials/MaterialExpressionLandscapeLayerBlend.cpp:207`），没有 epsilon；同文件另一个高度锐化混合变体（`:503-585`）已写成 `1/Max(0.0001, Sum)`。移植时一律采用后者。
13. **高度混合 vs 线性混合**：`LB_WeightBlend` 直接累加权重不归一化（`:181-187`、`:246-248`）；只有存在 `LB_HeightBlend` 时才把 `bNeedsRenormalize` 置真并归一化（`:188-195`、`:239-243`）。因此"只做线性权重混合"时 UE 假设权重和已为 1，不做修正；若地图权重和不为 1 就会偏亮/偏暗，需在采样端显式归一化。
14. **RVT 高度饱和**：`PackWorldHeight` 用 `saturate`（`Engine/Shaders/Private/VirtualTextureMaterial.usf:60-63`），解码范围完全取决于 RVT 体积世界 Z 区间（`Engine/Source/Runtime/Engine/Private/Components/RuntimeVirtualTextureComponent.cpp:322-325`）。体积 Z 范围没覆盖地形高度时，`DeltaHeight` 会被夹到 ±HeightRange；地形编辑后必须同步更新体积。
15. **高度量化**：`PF_G16` + 线性范围（`Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp:562-563`）→ 步长 `HeightRange/65535`。做毫米级贴合（如路面/脚印）时，`HeightRange` 越小越好，或改用 `Displacement` 层单独存更小范围。
16. **反馈延迟与陈旧请求**：CPU 消费的是 3 帧前的反馈（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:2909-2913`），且会丢弃"请求早于 VT 分配帧"的条目（`:1781-1785`）、跳过 `bIsWaitingToMap` 的 VT（`:1787-1791`）；不能假设请求当帧生效。
17. **反馈只采样部分像素且每像素一个请求**：`FinalizeVirtualTextureFeedback` 用 mask/shift 选点并写满即止（`Engine/Shaders/Private/VirtualTextureCommon.ush:63-77`）；一个 pixel 有多个 VT 采样时通过 `RequestId` 轮转（`:37-56`），高采样密度的材质要靠多帧覆盖。
18. **页池耗尽**：LRU 抢占（`Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:281-311`）+ 最近已驻留粗级页直接映射（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:1929-1944`）+ 中间级预取（`:1948-1960`）+ 驻留率自适应 mip bias（`Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.cpp:259-295`）；若以上都失效，shader 回退 `FallbackColor`（`Engine/Shaders/Private/VirtualTextureCommon.ush:839-842`），不会全黑/全白。
19. **border 与半纹素**：物理采样用 `+ vPageBorderSize` 偏移（`Engine/Shaders/Private/VirtualTextureCommon.ush:806`），border 的值来自渲染页时外扩 UV（`Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp:194-195`）；因此 border 宽度必须 ≥ 双线性/各向异性过滤的采样足迹（默认 4 纹素，`Engine/Source/Runtime/Engine/Classes/VT/RuntimeVirtualTexture.h:132`）。另在体积层面用 `-0.5/GetSize()` 的半纹素吸附对齐地表纹素网格（`Engine/Source/Runtime/Engine/Private/Components/RuntimeVirtualTextureComponent.cpp:334-343`）——两者不要搞混。
20. **地址模式 clamp 上限**：clamp 到 `1 - 1/65536` 而不是 1.0（`Engine/Shaders/Private/VirtualTextureCommon.ush:113-124`），否则页坐标 `uint(UV*SizeInPages)` 会越界 1 页。
21. **Adaptive 页表只在 vLevel<0 才查间接表**（`Engine/Shaders/Private/VirtualTextureCommon.ush:301-324`），且间接表条目为 0 时保持原 uniform（不报错）；极端 tile count 下不要指望总能命中。
22. **关闭 Clear 的 RVT 必须保证整页覆盖**：`bClearTextures=false` 是性能选项（`Engine/Source/Runtime/Engine/Classes/VT/RuntimeVirtualTexture.h:77-79`），页内未被几何覆盖的像素会保留上一次内容。

### 5.4 VSM 静态页与 Nanite 地形

23. **静态页缓存判定**：`ShouldCacheInstanceAsStatic = !bViewUncached && !bAllowWPO && !PrimitiveAsDynamic && !InstanceAsDynamic`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:79-101`）；地形 Nanite 组件是 Static（`Engine/Source/Runtime/Landscape/Private/Landscape.cpp:6813`）、无 WPO 时进入静态页缓存。
24. **缓存失效触发**：材质 WPO/`AlwaysEvaluateWPO` 且未禁用失效（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:11-21`）、实例 deforming（`Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:676-677`）、静态/动态切换（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageOverlap.ush:313-325`）、缓存本身被清（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1447-1502` 合并静态页）。
25. **Nanite 流式 LOD 与静态页**：`r.Nanite.VSMInvalidateOnLODDelta` 默认 0（`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp:129-135`），开启后"未流进到与 Nanite 估计 LOD 匹配的簇"会触发 VSM 失效（`Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:741-745`），使流式完成后重绘；代价是流送跟不上时失效数量暴增（CVar 注释明示）。地形静态页缓存若与 Nanite 流式并存，必须评估该开关。
26. **VSM 页脏标志位**：`HZB=1, INVALIDATE_DYNAMIC=2, INVALIDATE_STATIC=4, WPO_ALLOWED=8`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageOverlap.ush:379-405`），静态实例只在"静态未缓存"时绘制。

---

## 6. 对 MahoEngine2 的落地裁剪建议

Maho 现有可复用底座（均已存在，不应再造轮子）：
- `Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/GeometrySimplify.h:1-16` 已有锁点简化接口（`LockedPositions` = 与其他 group 共享的位置）；`Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/GeometryHierarchyBuild.h:360-382` 已按 `Owners.Locks` 调 `Simplify`。这与 UE `ExternalEdges → LockPosition` 语义一致，**地形构网只需把"跨 Nanite 网格边界的顶点"补进 `Locks`**，不要新写简化器。
- `Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/GeometrySimplifyReduction.h:697-742` 已实现 `LockedEdges`；`:814-826` 已实现两端锁/单端锁代价统计。
- `Plugins/Rendering/TextureGpu/Public/TextureGpu/TextureResidencyTypes.h:49-57` 已有 `FFeedback {Resource,Page,Slot,Requests,Misses,Hits}`，`:62-72` 的目录契约已含 `TileSize/BorderSize/FirstResidentMip`。RVT 应复用该驻留层，而不是新建页池。
- `Plugins/Rendering/Material/Public/Material/MaterialTypes.h:131` 已有 `EMaterialPassType::RvtBake`，`:162` 有 `UsageFlags::RvtBake`；`Plugins/Rendering/Material/Public/Material/MaterialParamLayout.h:192,222` 已有 `RvtBlend` 标志位；`Plugins/Rendering/Material/Public/Material/MaterialCookedFormat.h:699,726` 已分析为 `UsesRvtTerrainBlend`。当前只看到标志位与 ABI，在 Material 模块内未检出对应 GLSL Block（落地前需再全局确认）。

建议裁剪（零 UObject / 零 RDG，纯 GLSL + CPU 数据面）：

1. **地形 Tile 生成器（新增 `TerrainBuilder` 或放进 `GeometryBuilder` 的 Private）**
   - 输入：uint16 高度图 + 法线 B/A 通道 + 权重图 + `FFormat`；输出：`GeometryBuilder` 的簇/页（沿用现有 hierarchy/page 格式）。
   - 直接移植 §4 #1/#2/#4/#5/#6；对角线与渲染/物理严格统一为 `(0,0)-(1,1)`。
   - `NaniteMaxComponents=64` 的切分语义要保留为"每 N 个 tile 一个 mesh"；跨 mesh 边界必须生成裙边（§4 #5），跨簇边界交给现有锁点简化（`GeometryHierarchyBuild` 的 `Locks`）。
   - 不要移植 DDC/UStaticMesh；构建结果直接落 `GeometryBuilder` 的磁盘/内存格式。
   - 挖洞：若不需要 Landscape 洞，可省 Marching Squares（§4 #7），但 `Visibility` 阈值 2/3 的语义若保留需一并搬。

2. **RVT 生产者与页表（放在 `TextureGpu` + 新增 `RuntimeVirtualTexture` 数据面模块）**
   - 复用 `Plugins/Rendering/TextureGpu/Public/TextureGpu/TextureResidencyTypes.h` 的 `TileSize/BorderSize/Page/Feedback`；页表数据结构按 §3.3 位域定义，可做成 CPU 可读的 `uint32` 页表（或 GPU 纹理的 6bit/8bit 两档，与 `DoesSupport16BitPageTable` 对齐）。
   - 页表更新：CPU 直接写（小规模）或移植 `PageTableUpdate.usf` 的 4 角展开（大规模）。
   - 反馈：按像素写 `uint32` 请求 → GPU 去重（§4 #27）→ CPU 合并；Maho 已有 `FFeedback` 结构，只需补 packed request 编解码与 3 帧延迟。
   - 物理页池：直接复用现有驻留/淘汰机制，但必须补 UE 的两条关键回退：`FindNearestPageAddress` + "粗页直写请求级页表项"（§5.3 #18）与驻留率自适应 mip bias。**禁止用全黑/全白作为未命中回退**，使用 `FallbackColor`。

3. **按需多材质烘焙（`RvtBake` Pass）**
   - 输出层布局直接照 §3.4；Maho 若不使用 BC 压缩，可保留等价的"最终通道布局"（BaseColor RGB + Nx in A 等），但**采样端解包必须与烘焙端严格配对**（§4 #28/#29）。
   - WorldHeight 用 R16 线性，范围 = RVT 体积世界 Z 区间；`Packing`/`Unpack` 常量由同一处 CPU 计算后传入两侧（§4 #17/#18）。
   - 页渲染时 UV 范围外扩 border（§3.3），border 宽度 ≥ 采样滤波足迹。

4. **`RvtBlend`（新增 GLSL Block，材质标志已存在）**
   - UE 无内置 Block，建议按 §5.3 #12/#13 的高度混合内核实现：
     `Δh = WorldZ - (r*HeightRange + MinZ)`；
     `w = saturate((BlendDistance - Δh)/max(Falloff, eps))`（越贴近地表权重越高；法线朝上权重 `w *= saturate(N.z)`）；
     对多材质层用 `w_i' = clamp(lerp(-1,1,w_i) + height_i, 1e-4, 1)`，归一化 `Σw_i' = max(1e-4, Σw_i')`；
     BaseColor/Normal/Roughness 分别按归一化权重 lerp（法线用线性混合后归一化，不要直接加权平均）。
   - `Contrast` 用 `pow(w, Contrast)` 或 `saturate((w-0.5)*Contrast+0.5)`，但必须保证 `w∈[0,1]`（先 saturate 再 pow，避免 NaN）。
   - 采样 RVT 时注意：RVT 未命中走 FallbackColor，`DeltaHeight` 需要先判 `IsValid`（可复用 §3.3 的 `(Packed>>4)!=0` 判定），未映射时 `w=0` 而不是拿 fallback 高度算差值。

5. **Heightfield 碰撞（复用现有 Physics 插件）**
   - 高度值沿用 `(uint16-32768)` 整数 + 缩放 `1/128`（§4 #33），物理侧直接按 §2.4 的固定对角线做重心插值；**任何对视觉网格对角线的改动都必须同步给物理**。
   - 多层的 `QF_NoCollision`/`QF_PhysicalMaterialMask` 语义（`Engine/Source/Runtime/Landscape/Classes/LandscapeHeightfieldCollisionComponent.h:180-185`）按需精简，但保留"每 quad 可选无碰撞"位，用于洞/水体。

6. **VSM 交互（若 Maho 计划实现 VSM 静态页）**
   - 参照 `RenderVsmStaticCache_UE56_DISTILL.md`；地形 Nanite 作为静态实例需要：`WPO=false`、实例非 deforming、未切静态/动态；Nanite 流式若与静态页并存，评估 §5.4 #25 的失效开关。

落地红线提醒：
- 拒绝"用裙边掩盖 Nanite 简化裂缝"——裙边只处理跨 mesh 边界，簇内缝隙必须由锁点简化保证；
- 拒绝"用固定常数替代 RVT 体积 Z 范围"；
- 拒绝"权重和按假设 ==1 直接混合"，所有归一化必须带回 §4 #31 的 epsilon；
- 拒绝"采样公式里省 border"或"页表 clamp 到 1.0"。

---

### 附：本次实际读取的核心文件清单

- `Engine/Source/Runtime/Landscape/Private/LandscapeNaniteComponent.cpp`
- `Engine/Source/Runtime/Landscape/Private/LandscapeEdit.cpp`
- `Engine/Source/Runtime/Landscape/Private/LandscapeEditInterface.cpp`
- `Engine/Source/Runtime/Landscape/Private/Landscape.cpp`
- `Engine/Source/Runtime/Landscape/Private/LandscapeCollision.cpp`
- `Engine/Source/Runtime/Landscape/Private/Materials/MaterialExpressionLandscapeLayerBlend.cpp`
- `Engine/Source/Runtime/Landscape/Private/Materials/MaterialExpressionLandscapeLayerWeight.cpp`
- `Engine/Source/Runtime/Landscape/Public/LandscapeDataAccess.h`
- `Engine/Source/Runtime/Landscape/Classes/LandscapeProxy.h`
- `Engine/Source/Runtime/Landscape/Classes/LandscapeHeightfieldCollisionComponent.h`
- `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp`
- `Engine/Source/Developer/NaniteBuilder/Private/Cluster.h`
- `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp`
- `Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.h`
- `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp`
- `Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.h`
- `Engine/Source/Runtime/Engine/Classes/VT/RuntimeVirtualTexture.h`
- `Engine/Source/Runtime/Engine/Private/VT/RuntimeVirtualTexture.cpp`
- `Engine/Source/Runtime/Engine/Private/Components/RuntimeVirtualTextureComponent.cpp`
- `Engine/Source/Runtime/Engine/Private/Materials/MaterialExpressions.cpp`
- `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureRender.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureSceneProxy.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.h`
- `Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.h`
- `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureShared.h`
- `Engine/Source/Runtime/Renderer/Private/VT/AllocatedVirtualTexture.cpp`
- `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedback.h`
- `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp`
- `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp`
- `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/HeightField.h`
- `Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/HeightField.cpp`
- `Engine/Shaders/Private/VirtualTextureCommon.ush`
- `Engine/Shaders/Private/VirtualTextureMaterial.usf`
- `Engine/Shaders/Private/VirtualTextureCompress.usf`
- `Engine/Shaders/Private/PageTableUpdate.usf`
- `Engine/Shaders/Private/GPUFeedbackCompaction.usf`
- `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf`
- `Engine/Shaders/Private/Nanite/NaniteInstanceCulling.usf`
- `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush`
- `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageOverlap.ush`
