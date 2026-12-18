# UE 5.6 Nanite 延迟材质分类与着色调度

本文只依据 UE 5.6 的只读源码与 Shader 语料整理。行号对应本次快照；路径统一写作 `Engine/...`。核心目标是把“可见性获胜像素”变成“每个材质段一次、只覆盖有效像素的着色调度”，而不是为每个材质重跑整屏，也不把完整表面属性落成跨 pass 的大记录。

## 0. 命名核对与语料边界

- `NaniteShade.cpp` 在语料中不存在；CPU 侧实现是 `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShading.cpp` 与 `.h`。
- 没有名为 `EvaluateShading` 的符号。CPU 入口是 `Nanite::DispatchBasePass`（`NaniteShading.h:71-82`，`NaniteShading.cpp:1107-1365`）；GPU 入口是 `MainCS`（`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:234-328`）。
- `ShadeBins`、`ClassifyShading`、`TileClassify` 在语料中也不是函数/类型名；对应的实际构件是 `ShadeBinning()`（`NaniteShading.cpp:1367-1714`）、`FShadingBinBuildCS`/`ShadingBinReserveCS`/`ShadingBinValidateCS`（`NaniteShading.cpp:270-410`）和着色入口 `MainCS`。
- 没有 `NaniteMaterialCulling.usf`。材质/着色 bin 的可见性裁剪在 CPU 侧由 `NaniteVisibility.cpp` 的 `FNaniteVisibilityQuery` 完成，GPU 侧体现为着色分箱时只读取 `ShadingMask`、CPU 侧跳过不可见着色命令；没有同名 shader。
- 没有 64×64 tile bitmask。着色分箱的默认 tile 是 8×8，另一种技术是 32×32（`NaniteShadeBinning.usf:33-39`）；`ShadingMask` 是逐像素 R32，一次按 2×2 读取（`NaniteShadeBinning.usf:307-340`）；“满 tile”判断用 wave ballot + `countbits`（`NaniteShadeBinning.usf:213-223`）。未发现 64×64 结构。
- 与分箱直接相关的 GPU 文件是 `NaniteShadeBinning.usf`、`NaniteShadeCommon.ush`、`NaniteDataDecode.ush`、`NaniteAttributeDecode.ush`、`NaniteVertexFactory.ush`、`NaniteExportGBuffer.usf`、`NaniteDepthExport.usf`、`NaniteWritePixel.ush`。`NaniteWritePixel.ush` 是 VisBuffer 的生产端，不承担材质分类。

下文简写均对应以下 `Engine/...` 路径：

| 简写 | 完整路径 |
| --- | --- |
| `NaniteShading.cpp` / `.h` | `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShading.cpp` / `.h` |
| `NaniteVisibility.cpp` | `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteVisibility.cpp` |
| `NaniteShadeBinning.usf`、`NaniteShadeCommon.ush`、`NaniteDataDecode.ush`、`NaniteAttributeDecode.ush`、`NaniteVertexFactory.ush`、`NaniteExportGBuffer.usf`、`NaniteDepthExport.usf`、`NaniteWritePixel.ush` | `Engine/Shaders/Private/Nanite/` 下同名文件 |
| `ComputeShaderOutputCommon.ush` | `Engine/Shaders/Private/ComputeShaderOutputCommon.ush` |
| `NaniteDefinitions.h` | `Engine/Shaders/Shared/NaniteDefinitions.h` |

## 1. 总体数据流

```text
光栅/可见性
  -> VisBuffer64 (depth, cluster, triangle, side)
  -> ShadingMask (R32: shading bin + per-pixel flags)
  -> CPU 为每个可见材质段准备一个着色命令
  -> GPU 3 个分箱 pass (Count / Reserve / Scatter)
       -> per-bin contiguous Element list (pixel or 2x2 quad)
       -> per-bin indirect args (x = ceil(ElementCount / groupSize))
  -> CPU 对每个可见 bin 发一次 DispatchIndirectComputeShader
  -> 材质 BasePass compute 每个线程读 list 元素
       -> 读 VisBuffer64、按需解码几何/材质
       -> 写 GBuffer
```

数据流的关键分界是：**共享的只有可见性 + 分类结果；属性不在中间 pass 中展开成固定大记录**。每个材质的着色管线在 bin 身份确定后执行，材质着色线程按自己的需要解码获胜三角形。

## 2. 分类发生在可见性导出，不在分箱时重新解码

### 2.1 每像素一个 `ShadingMask`

- `NaniteExportGBuffer.usf:108-119` 在 GBuffer 导出中对有效获胜像素计算
  `GetMaterialShadingBin(Cluster, PrimitiveId, MeshPassIndex, TriIndex)`，并把它和 decal receiver、distance field、lighting channels 打进 `PackShadingMask`。背景像素写出 0（`NaniteExportGBuffer.usf:139-149`）。
- `NaniteDepthExport.usf:139-148`、`184-192` 对深度导出走同样的公式，并在 `215-217` 对每个像素写 mask，包括非 Nanite 像素的 0。它先用 wave 判断 tile 内是否有 Nanite 覆盖（`:111`），但 mask 的写出是逐像素覆盖。
- `NaniteDataDecode.ush:763-811` 定义 `FShadingMask` 和打包布局：最低位是 `bIsNanitePixel`；1..3 位 lighting channels；4..17 位 `ShadingBin`（14 位）；18 位 decal receiver；19 位 distance field；20..23 位 VRS rate。
- 因为分箱阶段只需要读这张 1 word/像素的 mask，**不需要在分箱时再解 VisBuffer、材质槽、实例或三角形**。重解码被推到最终着色线程。

### 2.2 shading bin 是材质段的稳定身份

- `FNaniteMaterialSlot`（`NaniteAttributeDecode.ush:300-316`）把材质段数据拆为 `ShadingBin`、`RasterBin`、`FallbackRasterBin`；`ShadingBin` 来自材质数据高 16 位。
- `GetMaterialShadingBinFromIndex` / `GetMaterialShadingBin`（`NaniteAttributeDecode.ush:387-393`、`453-461`）用相对材质索引、图元索引、mesh pass 查表，再取该材质段的 shading bin。
- 光栅 bin 和着色 bin 是两套身份。光栅 bin 会根据 two-sided、spline、skinned、shadow 等重映射（`NaniteAttributeDecode.ush:396-419`）；着色 bin 不能从 raster bin 反推，必须由材质段绑定得到。

### 2.3 材质可见性裁剪

- `NaniteVisibilityQuery` 同时维护光栅 bin 与着色 bin 的可见性位图（`NaniteVisibility.cpp:53-74`）；分析阶段扫描图元引用，把可见的 primary shading bin 置位（`NaniteVisibility.cpp:266-305`），聚合后输出 `ShadingBinVisibility` 并统计可见数量（`NaniteVisibility.cpp:98-111`）。
- 查询谓词 `IsShadingBinVisible` 在 `NaniteVisibility.cpp:164-172`。CPU 在录制着色命令时用 `Intermediates.VisibilityData` 的 bit 判断是否跳过该 bin（`NaniteShading.cpp:904`、`:1300`、`:1352`）。
- 这是一套“命令级跳过”的材质裁剪，不是逐像素全屏遮罩；没有被任何可见材质引用的 bin 不会产生无效的间接派发。

### 2.4 VisBuffer 的生产方式

- `NaniteWritePixel.ush:20-35` 的 `WritePixel` 用 64 位 `InterlockedMax` 把 `(PixelValue, DepthInt)` 写入 `OutVisBuffer64`；`FVisBufferPixel::EarlyDepthTest`（`:48-65`）读回当前 64 位值并比较深度。64 位记录同时携带获胜簇/三角形和深度。
- `UnpackVisPixel`（`NaniteDataDecode.ush:813-824`）从该 64 位值得到 `VisibleClusterIndex = x >> 7`、`TriIndex = x & 0x7F`、`DepthInt = y`。着色线程只读这一条记录，不读多份材质专属副本。

## 3. CPU 侧：每个着色 bin 一个材质管线

### 3.1 命令集合

- `BuildShadingCommands`（`NaniteShading.cpp:445-557`）遍历 `Scene.NaniteShadingPipelines`：
  - 分配 `MetaBufferData` 并对每个 bin 写入 `MaterialBitFlags`（`:461-476`）；`.XYZ` 由 GPU 分箱填写。
  - 若平台支持 shader bundle，则创建 CS bundle，记录数为 `MaxShadingBin + 1`、参数步长 16（`:478-492`）。
  - 建立 `FNaniteShadingCommand` 列表与 bin→command 索引（`:495-545`）。
  - 可选按 `BoundTargetMask`、`ComputeShader`、`ShadingBin` 排序，减少状态与间接参数读取的 cache miss（`:515-537`）。
- `LoadBasePassPipeline`（`NaniteShading.cpp:579-707`）为每个材质加载 BasePass compute/workgraph shader：使用 `NaniteVertexFactory`（`:590-591`）、`GetBasePassShader`（`:641-650`），并保存 `ComputeShader`/`WorkGraphShader`、`BoundTargetMask`、`bNoDerivativeOps`、`MaterialBitFlags`、Shader bindings（`:664-703`）。
- 材质 flags（`NaniteShading.cpp:559-577`）包含 `bPixelDiscard`、`bPixelDepthOffset`、`bWorldPositionOffset`、`bAllowVRS`、`bDisplacement`、`bNoDerivativeOps`、`bTwoSided`、`bVertexUVs`，并把 `BoundTargetMask` 放在高 8 位。`bNoDerivativeOps` 决定后面走 pixel 还是 quad 分箱。

### 3.2 每个 bin 一次间接派发

- `RecordShadingParameters`（`NaniteShading.cpp:717-744`）把 root constant 设为：`X = ShadingBin`，`Y = bNoDerivativeOps ? 0(pixel) : 1(quad)`，`Z = bHighPrecision`，`W = DataByteOffset`。
- `RecordShadingCommand`（`NaniteShading.cpp:746-771`）绑定该 bin 的 compute PSO、设置参数，然后 `DispatchIndirectComputeShader(IndirectArgsBuffer, ShadingBin * IndirectArgStride)`。
- `DispatchBasePass`（`NaniteShading.cpp:1107-1365`）在 `ShadingBinCount == 0` 时直接返回（`:1128-1132`）；每个 command 的间接参数偏移 16 字节（`:1151`）。非并行路径逐个 `RecordShadingCommand`（`:1349-1359`）；并行路径按 command 数拆到多个任务清单，每个任务把各自的 dispatch 录制进去（`:1251-1330`）。
- 若平台支持 shader bundle，`DispatchComputeShaderBundle`（`NaniteShading.cpp:875-961`）把可见 command 填入 bundle 的 record；不可见或 PSO 未就绪的 record 被标为无效（`:904-928`、`:948-951`）。命令仍然按 bin 身份Dispatch，而不是回到整屏。

## 4. GPU 分箱：Count / Reserve / Scatter

### 4.1 tile、线程与图元

- 着色分箱默认 `SHADING_BIN_TILE_SIZE = 8`，另一种是 `32`；线程数是 `TILE_SIZE²`（`NaniteShadeBinning.usf:33-39`），因此 8×8 为 64 线程组、32×32 为 1024 线程组。`ShadingBinBuildCS` 的 `numthreads` 直接使用这个值（`:754-760`），group 坐标乘 tile 大小后加 `MortonDecode(ThreadIndex)` 得到每个线程的 quad 坐标（`:755-759`）。
- CPU 侧 `GroupDim = (8,8)` 或 `(32,32)`（`NaniteShading.cpp:1420`），`QuadDispatchDim` 按 2×2 的 quad 尺寸计算（`:1417-1422`）。
- 每个线程读取自己 2×2 quad 的四个 `ShadingMask`（`NaniteShadeBinning.usf:307-340`），用位域解包得到 `bIsNanitePixel`、`ShadingBin` 等，再按 view rect 裁剪（`:326-338`）；四个像素的有效位由 `PackQuadMask` 打包（`NaniteShadeCommon.ush:18-29`、`NaniteShadeBinning.usf:340`）。完全无有效像素的 wave/group 提前返回（`:342-366`）。
- 分箱的 `ShadingCount` 和 `ShadingScatter` 使用同样的 tile/图元网格，`ShadingReserve` 按 64 线程处理一个 bin（`:764-765`、CPU `:1422`）。

### 4.2 Count：每个 quad 对每个 bin 投票

- `ShadingBinBuildCS` 的 COUNT permutation 使用 `while (WaveActiveAnyTrue(ActiveMask))` 循环（`NaniteShadeBinning.usf:412-465`）：
  - `VotedBin = WaveReadLaneFirst(ShadingBins[firstbitlow(ActiveMask)])` 取当前活动 lane 的 bin；
  - `CalculateBinCoverage`（`:88-97`）把 2×2 内 bin 相同的像素组成 mask；
  - 如果材质 `bNoDerivativeOps`，按 VRS 采样点做 `WaveActiveSum`，只在 wave 首 lane 对 `ElementCount` 做一次原子加（`:427-435`）；否则按 quad 模式，`bWriteQuad` 决定每个 2×2 quad 只写一个元素，并累加 `AddCount = WaveActiveCountBits(true)`（`:438-461`）。
- 因此计数原子操作按 wave 聚合，不是每个像素对全局计数做一次原子加。`TotalNanitePixels`/helper 统计也只在 wave 级别累加（如 `:468-470`、`:659-665`）。

### 4.3 Reserve：给每个 bin 一段连续区间和 indirect args

- `ShadingBinReserveCS`（`NaniteShadeBinning.usf:764-831`）对每个 bin：
  - `bNoDerivativeOps` 时元素数是像素数，否则是 quad 数乘以 2（每个 quad 占两个 32 位 word）。
  - 通过 `InterlockedAdd(OutShadingBinAllocator[0], ElementCount, RangeStart)` 分配连续区间（`:780-785`、`:802-808`）。
  - 把 `BinPixelCount` 换算成 `ceil(BinPixelCount / COMPUTE_MATERIAL_GROUP_SIZE)`，写入 4×32 位 indirect args；quad 模式包含 helper lane（`:811-830`）。`COMPUTE_MATERIAL_GROUP_SIZE` 在 `NaniteShadeCommon.ush:12-16` 中根据平台 wave 模式取 32 或 64。
- CPU 侧 `ShadingReserve` 的派发维度是 `ceil(ShadingBinCount / 64)`（`NaniteShading.cpp:1608`），`ShadingValidate` 的派发维度相同（`:1648`）。

### 4.4 Scatter：按 bin 和 full-tile/loose 写入

- `ShadingBinBuildCS` 的 SCATTER permutation（`NaniteShadeBinning.usf:466-668`）：
  - 再次逐 quad 计算 bin 覆盖；
  - 用 `WaveActiveCountBits`/`WavePrefixCountBits`/`WavePrefixSum` 归并 full-tile 与 loose 两类元素（`AllocateElements`，`:225-305`）；
  - 每个 bin 在 `RangeStart` 处写 full tile，区间尾部写 loose；full tile 每 4 个像素合并成 4 个 word，quad 模式每 4 像素 2 words（`:549-585`、`:633-657`）；
  - 通过 `IsFullTile`（`:213-223`）判断当前 2×2 的四个像素是否都属于同一个 wave 子块，满 tile 写连续 16 字节，否则写 loose 尾部；
  - VRS 还会维护 write mask 和 coarse pixel 写掩码（`:472-503`、`:589-631`）。
- 这一设计把 2×2 的粒度转化为 list 元素：pixel 模式一个元素是 4 字节，quad 模式一个元素是 8 字节（`PackShadingPixel`/`PackShadingQuad`，`:137-163`）。不是逐像素展开材质输入。
- 可选写掩码优化：
  - 计数 pass 可在 full-tile 时更新目标的 CMask，减少后续 fast clear（`NaniteShading.cpp:1499-1581`，`NaniteShadeBinning.usf:698-751`）；
  - CMask 8×8 的聚合也用 wave lane swizzle 后只由每 16 线程的一条 lane 做 `InterlockedOr`（`:740-749`）。
- Validate pass（`:832-845`）只做 `ElementCount == WrittenCount` 断言，默认由 `GNaniteValidateShadeBinning` 关闭（`NaniteShading.cpp:147-153`、`:1640-1649`）。

### 4.5 内存布局与规模

`FNaniteShadingBinMeta`（`Engine/Shaders/Shared/NaniteDefinitions.h:584-604`）每个 bin 4 个 32 位 word：`ElementCount`、`WrittenCount`、`RangeStart`、`MaterialFlags`。`FNaniteShadingBinScatterMeta` 额外存 `RangeEnd`、`FullTileElementCount`、`LooseElementCount`（`:599-604`）。`FNaniteShadingBinStats` 统计像素/quad/helper（`:618-624`）。

CPU 分配（`NaniteShading.cpp:1426-1451`）：

- bin meta 按 `ShadingBinCountPow2` 向上取 2 次幂（`:1408-1409`、`:1429-1436`）；
- `ShadingBinData` = meta 字节数 + `PixelCount * 8` 字节，即最坏按每像素 8 字节预留，但实际 list 是稀疏的（`:1427`、`:1439`）；
- `ShadingBinArgs` = 16 字节 × 2 次幂 bin 数（`:1443`）；
- scatter meta = 结构体 × 2 次幂 bin 数（`:1450`）；
- 写入偏移由 `DataByteOffset` 传给着色器（`:1438`、`:1481`、`:1617`），meta 在头部，数据在头部之后。

相对于“每像素存 128 个 word 的表面记录”，这里每个有效元素只需要 1 个 word（pixel）或一个 2×2 quad 2 个 word；没有属性、切线、辅助流、材质参数快照。材质与绑定身份由 bin 决定，几何/属性由着色线程从 VisBuffer 解码。

## 5. 着色线程的工作

### 5.1 入口、线程和元素解码

- `MainCS`（`ComputeShaderOutputCommon.ush:234-328`）的 `numthreads` 是 `COMPUTE_MATERIAL_GROUP_SIZE`，即 32 或 64。它不按屏幕坐标直接派发，而是按 bin 的元素 list 派发。
- `ShadingBin = GetRootConstant0()`、`bQuadBinning = GetRootConstant1()!=0`、`DataByteOffset = GetRootConstant3()`（`:27-30`、`:243-245`）。
- `PixelIndex = GroupID * groupSize + ThreadIndex`；读 bin meta 的 `ElementCount` 和 `RangeStart`（`:247-250`）。`ElementIndex = bQuadBinning ? PixelIndex>>2 : PixelIndex`；越界 return（`:251-257`）。
- quad 模式读取 `Load2(DataByteOffset + (RangeStart*4 + ElementIndex*8))`，解码左上角坐标、VRS shift 和 4 个写掩码（`:265-278`）；pixel 模式读取单 word 并解码坐标/写掩码（`:279-297`）。
- 采样位置取第一个 live 像素的中心，作为 centroid-like 位置，而不是总在 2×2 左上角（`:311-313`）；quad 模式下所有 lane 都执行材质着色，只有写掩码对应的 lane 才导出（`ProcessPixel`，`:180-227`），这样 `ddx/ddy` 在 helper lane 上仍然合法。
- `MainCS` 另有边界检查，避免 WorkGraph 版越界访问 VisBuffer（`:316-325`）。

### 5.2 在这一线程内解码 VisBuffer

- `GetMaterialPixelParameters`（`NaniteVertexFactory.ush:1000-1018`）在 `IS_NANITE_SHADING_PASS` 中用 `Interpolants.PixelPos` 从 `NaniteShading.VisBuffer64` 读 64 位获胜记录（`:1013`）；越界像素取 0，得到无效 cluster，从而跳过大部分工作（`:1009-1014`）。
- `FetchNaniteMaterialPixelParameters`（`NaniteVertexFactory.ush:850-998`）解包胜者（`UnpackVisPixel`），取 VisibleCluster、Primitive/Instance 数据、Cluster，解三角形索引，计算顶点变换与透视重心（`:878-975`），再构造材质像素参数（`:977`）。
- 属性解码可能包含法线、切线、UV、辅助流；材质着色器只消费其生成的代码实际引用的字段，未引用字段的中间结果可由编译器 DCE。UE 没有把这些字段跨 pass 写成固定 128-word 记录。
- Shader 里保留了 `bCalcTriIndices`、`bCalcBarycentrics` 等条件；对 shading pass 两者都为 true（`:1017`）。这条路径对每个获胜像素只重取一次三维属性。
- `NaniteShading.cpp:1220` 的 `ShadeBinning` 调用发生在 dispatch 之前；dispatch 使用 `Binning` 的 list 和 args；`CreateNaniteShadingPassParams` 把 `ShadingBinData`、`VisBuffer64`、材质绑定等传入着色（`NaniteShading.cpp:963-1105`）。

### 5.3 pixel 模式与 quad 模式的来源

- `GNaniteShadeBinningMode`（`NaniteShading.cpp:124-137`）支持 Auto / Force Pixel / Force Quad。Auto 的输入是 `HasNoDerivativeOps`（`NaniteShading.cpp:429-443`）：如果该材质的 compute shader 不需要硬件屏幕导数，则走 pixel 分箱；否则走 quad 分箱以保留 2×2 的导数语义。
- 这与 `MainCS` 的 `bQuadBinning` 分支一致。pixel 模式 list 是 1 word/像素，quad 模式 list 是 1 word/quad 坐标 + 1 word/写掩码。
- 因此“有解析导数可用”的材质可以避免 quad 的 helper lane 开销和 2×2 打包；有硬件 `ddx/ddy` 需求的材质仍可用 quad 模式保持正确性。

## 6. 为什么不会出现“每个材质整屏遍历一次”

- 可见性阶段只产出一份 `VisBuffer64` 和一份逐像素 `ShadingMask`；所有材质共享它们。
- 分箱阶段以 2×2 的 `ShadingMask` 为单位分类，把有效像素按 bin 追加到各自连续区间。一个 bin 只处理属于它的元素，list 长度等于该 bin 的有效像素/quad 数。
- CPU 对每个 bin 发一次 `DispatchIndirectComputeShader`，间接参数由 `ceil(ElementCount / groupSize)` 决定。像素数为 0 的 bin 产生 x=0 的 dispatch，CPU 侧也可通过可见性位图跳过录制。
- 因此材质数量增加时，增加的是“每个 bin 的元素总量 + 每 bin 一次间接派发”，而不是“材质数 × 整屏像素”。整屏读取只发生在廉价的 mask 分箱和可见性本身；每个获胜像素的完整属性解码只发生在最终着色一次。
- 这里避免的是**每个材质整屏重复遍历**，不是避免每个像素的几何解码。UE 仍会在着色线程里解获胜三角形；但由于每个像素只属于一个 bin，这份解码在每个像素上执行一次。

### 6.1 Uber 通用着色与 Binned Tile 的取舍

- 这条路径不是把所有材质塞进一个 Uber compute shader。`LoadBasePassPipeline` 为每个材质段从 `GetBasePassShader` 取得该材质的 BasePass compute 或 workgraph shader（`NaniteShading.cpp:579-707`）；`FNaniteShadingCommand` 持有各自的 `ComputeShader`/`WorkGraphShader` 和 shader bindings；`DispatchBasePass` 逐 command 设置 PSO 并 `DispatchIndirect`（`:746-771`、`:1349-1359`）。
- 这样，材质分支和绑定切换被限制在 bin 边界：每个 bin 只跑自己的材质管线，也只看自己的像素表。若改用单一 Uber shader，就要在每个像素上承担材质分支、参数读取和更多寄存器压力，或退化成每材质一次整屏 pass；Binned Tile 用 list 换掉了这两种代价。
- 代价是 bin 数量多时会出现更多 PSO、参数块、shader 绑定和命令。UE 用按 `BoundTargetMask`/shader 排序（`NaniteShading.cpp:515-537`）、shader bundle（`:875-961`）和并行命令录制（`:1251-1330`）来摊薄这部分 CPU/驱动开销；这些是二阶段扩展，不是分箱语义的前提。
- 若当前只有一个着色变体，Binned Tile 可以退化为“单 bin 的紧凑像素表 + 一次间接派发”。它仍然保留列表压缩、只处理覆盖像素、不在每像素上展开完整表面记录的价值；只有出现多材质/多着色变体时，才需要增加更多 bin。

## 7. Shared memory、wave 与 group 级优化

- 分箱 shader 的 `groupshared` 只有少量标量：`GroupVotedBin`、`GroupFullTileCount_LooseCount`、`GroupFullTileOffset`、`GroupLooseOffset`、`GroupEarlyOut`（`NaniteShadeBinning.usf:81-86`），没有逐像素的大数组。
- `bSingleWave = WaveGetLaneCount() >= SHADING_BIN_TILE_THREADS`（`:342`）。单 wave 路径直接用 `WaveActiveAnyTrue`、`WaveActiveSum`、`WavePrefixCountBits`、`WaveReadLaneFirst` 等 wave 原语；非单 wave 路径才使用 `GroupMemoryBarrierWithGroupSync` 和 group 级累计（`:225-305`、`:505-534`）。
- 2×2 的 bin 投票通过 `CalculateBinCoverage` 和 `firstbitlow` 在寄存器里完成，不用 shared memory 存每个 bin 的数组。scatter 的区间偏移由 wave/group prefix 计算，只有第一个 lane 或 group 内对应线程做全局原子加。
- 8×8 tile 的线程排布用 `MortonDecode`（`:755-759`）保持空间局部性；`IsFullTile` 用 wave ballot 检查 2×2 是否完整属于同一 shading tile，从而把 4 个像素合并成一次连续写出（`:213-223`、`:549-585`）。
- 可选硬件写掩码优化复用上一轮 `ShadingMask` 的 CMask 路径（`:698-751`）；它与延迟材质分类是正交的，可在像素已经聚合后再消除目标 tile 的清零成本。

## 8. 与“每像素中间记录 + 双 pass”的对照

| 维度 | 延迟分类 + per-bin list | 逐像素完整中间记录 |
| --- | --- | --- |
| 中间数据 | `ShadingMask` 1 word/像素；list 1 word/pixel 或 2 words/quad | 固定布局的全部表面属性 |
| 交叉 pass 依赖 | Count/Reserve/Scatter + per-bin 间接派发 | 记录写、记录读、再按批复用 |
| 无效像素 | 不进 list；空 bin 不派发 | 往往由消费者判空或写出空记录 |
| 材质数量扩展 | 每 bin 一次间接派发，元素总量受像素数约束 | 容易演变为每材质整屏遍历或每像素保存全材质状态 |
| 属性解码 | 着色线程内按材质需要解码一次 | 中间 pass 固定展开全部字段，即便下游不用 |
| 绑定/纹理 | bin 身份 + 材质管线确定；活跃 role 可编译期裁剪 | 通用消费者逐 role 查表 |
| 权限/正确性 | bin 身份来自已发布材质段，和光栅 bin 分离 | 中间记录的每个字段都要另行验证其来源 |

该表只比较架构形态；不表示延迟分类在所有帧上都更快。分箱本身有三个全屏轻量 pass（读 4 字节 mask、组内统计），对于 “全屏都由单一材质覆盖” 的极端帧，它的收益可能不及直接派发；但它把最昂贵的逐像素属性/材质工作限制在有效元素上，且能随材质数量和 bin 复杂度扩展。

## 9. 工程移植时的边界条件

1. **bin 身份不能用光栅 bin 代替**（`NaniteAttributeDecode.ush:396-419`）。如果要把当前基于材质段的绑定映射为着色 bin，应使用材质段/绑定身份，并保持 pass、two-sided、masked 等属性对 bin 的影响。
2. **pixel/quad 模式与导数可用性绑定**。分析型导数可以走 pixel 模式；一旦材质需要硬件屏幕导数，则必须走 quad 并保留 helper lane 的导出掩码（`ComputeShaderOutputCommon.ush:180-227`）。
3. **视口裁剪**。分箱输入坐标必须按 ViewRect 封边（`NaniteShadeBinning.usf:307-338`）；CPU 的 `DispatchOffsetTL` 与 `AlignedDispatchOffsetTL` 对齐到 2×2、4×4（VRS）或 8×8（写掩码）（`NaniteShading.cpp:1463-1472`）。移植时不能把 2×2 边界处理简化成逐像素，否则尾部、奇数尺寸和 VRS 的组合会越界。
4. **list 容量与溢出**。`ShadingBinData` 最坏按 PixelCount×8 字节预留；scatter 用 full-tile 区间和 loose 尾部，二者写偏移必须严格在 `[RangeStart, RangeEnd)` 内；`WrittenCount` 与 `ElementCount` 的 validate（`NaniteShadeBinning.usf:832-845`）是可观测性入口。
5. **辅助 lane 不导出**。quad 模式中只有写掩码为真的 lane 允许 `ExportPixel`；helper lane 仍参与材质计算以得到正确 `ddx/ddy`（`ComputeShaderOutputCommon.ush:203-227`、`:276-277`）。
6. **空 bin 与不可见 bin 要分开**。CPU 的 `VisibilityData` 是整 bin 的可见性；空 bin 由 `ElementCount=0` 产生 0 dispatch。两者在统计时不要混成一个错误码。
7. **bin meta 的最上级初始值**。`MetaBufferData` 只在 CPU 初始化 `MaterialFlags`；GPU 分箱写 `.XYZ`，并依赖 Count 阶段清零/覆盖（`NaniteShading.cpp:468-476`、`:1432-1437`）。移植时必须明确哪些字段初始化为零、哪些字段由哪一 pass 写，避免先读后写。
8. **Shader bundle / 并行录制不是正确性前提**。它们只减少 CPU/命令写入开销；没有 bundle 时，逐 bin 的 `DispatchIndirectComputeShader` 语义相同（`NaniteShading.cpp:1349-1359`）。

## 10. 对当前实现最有用的三条结论

1. **分类前移**：把 shading bin 和每像素 flags 在可见性导出时固化到一个 1 word mask 里；分箱和后续调度只读 mask，不再解材质/实例/三角形。
2. **共享可见性，分离着色**：由一份 `VisBuffer64` 和一份 per-pixel mask 驱动多个 per-bin 间接派发；属性在材质着色线程里按需解码，避免把完整表面记录写入再读出。
3. **用 wave/group 聚合代替逐像素原子与逐像素校验**：2×2 投票、`WaveBallot`、`WaveActiveSum`、`WavePrefixCountBits`、per-wave 首个 lane 的全局原子、full-tile 连续写，是这套设计能把 bin 分箱做成 3 个廉价 pass 的具体原因。16×16/64×64 tile 或逐像素 bitmask 不是这套实现的形态。
