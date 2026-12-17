# 方向光 VSM / ManualPCF3x3 过滤与 ShadowFactor 输出契约（UE 5.6 源码蒸馏）

> 调研对象：Unreal Engine 5.6 的 `Engine/Shaders`、`Engine/Source` 只读源码。
> 证据口径：本文所有公式、常量、位宽、条件分支与默认值都来自实际读取的 UE 5.6 文件，并标注 `Engine/...:行号`。没有从训练记忆补写函数或数值。
> 结论先行：**UE 5.6 没有 `ManualPCF3x3` 这个符号；存在的是经典阴影路径的 `Manual3x3PCF` / `ManualPCF`。方向光 VSM 在默认渲染入口中没有调用上述 PCF 核，而是使用单点虚拟页采样或 SMRT 多射线采样。VSM 的“跨页/跨 Clipmap”处理发生在逐样本页表解析与页分配阶段，不是 3x3 权重过滤。**

---

## 1. 工业实践总览与 UE 5.6 模块入口索引

### 1.1 两条完全不同的过滤路径

UE 5.6 把“经典阴影贴图 PCF”和“Virtual Shadow Map 投影”保留成两套实现，二者只在最终光照阶段汇合：

- **经典阴影 PCF**：`Engine/Shaders/Private/ShadowFilteringCommon.ush` 提供 `ManualPCF`、`Manual3x3PCF`、`Manual5x5PCF`、`Manual1x1PCF` 等；调用点是经典阴影投影像素着色器，见 `Engine/Shaders/Private/ShadowProjectionPixelShader.usf:242-260`。默认 `r.ShadowQuality=5` 时，`SHADOW_QUALITY` 走 `Manual5x5PCF`，不是 3x3（`Engine/Shaders/Private/ShadowFilteringCommon.ush:352-364`，`Engine/Source/Runtime/Core/Private/HAL/ConsoleManager.cpp:3953-3958`）。
- **方向光 VSM**：入口是 `ProjectLight` → `TraceDirectional`（默认 SMRT）或 `SampleVirtualShadowMapDirectional`，见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:179-289`。VSM 投影入口包含的依赖列表里没有 `ShadowFilteringCommon.ush`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:14-23`），VSM 目录中也没有 `ManualPCF*` 调用。
- **VSM 的实际“滤波”**：一是逐样本的页表查找/粗级回退；二是 SMRT 用多条抖动射线统计命中比例；三是 One Pass 的蓝噪声抖动，见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionFilter.ush:12-27`。它不是空间 3x3/5x5 深度核。

因此，如果任务目标是“方向光 VSM 的 ManualPCF3x3”，正确的 UE 5.6 对齐方式是：

1. 若要保持 UE 行为：移植 `SampleVirtualShadowMapDirectional` / `TraceDirectional`、页表、Normal Bias、Optimal Slope Bias 和 16-bit ShadowFactor 输出契约，而不是移植 `Manual3x3PCF`。
2. 若要在 VSM 上增加 3x3 PCF：把 `ShadowFilteringCommon.ush` 的 **权重核**作为一个可选的、与 UE VSM 实现不同的扩展；每个 tap 仍必须独立解析虚拟页，不能按 UE VSM 的既有事实声称“UE 就是这么做的”。

### 1.2 关键文件索引

| 角色 | 文件 | 关键行 |
|---|---|---|
| 经典 PCF 配置结构 | `Engine/Shaders/Private/ShadowFilteringCommon.ush` | `13-38` |
| 经典 PCF 核 | `Engine/Shaders/Private/ShadowFilteringCommon.ush` | `40-59`、`61-88`、`91-119`、`121-149` |
| 经典 soft depth 比较 | `Engine/Shaders/Private/ShadowFilteringCommon.ush` | `151-180` |
| 经典 Manual3x3 / Manual5x5 | `Engine/Shaders/Private/ShadowFilteringCommon.ush` | `244-294` |
| 经典 ManualPCF 分派 | `Engine/Shaders/Private/ShadowFilteringCommon.ush` | `352-364` |
| 经典阴影调用点与质量映射 | `Engine/Shaders/Private/ShadowProjectionPixelShader.usf` | `242-260` |
| VSM 投影入口 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf` | `179-289`、`770-893` |
| VSM 单点采样、页回退、斜率偏移 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush` | `102-297`、`378-442` |
| 方向光 SMRT 与斜率 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush` | `16-145`、`175-348` |
| SMRT 深度命中判定 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush` | `26-137` |
| VSM 投影滤波（蓝噪声） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionFilter.ush` | `12-27` |
| 页表格式与地址解析 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush` | `221-328` |
| 页大小/页表大小常量 | `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h` | `10-18` |
| 每灯 4-bit 打包/解包 | `Engine/Shaders/Private/LightGridCommon.ush` | `271-312` |
| MaskBits 查询与回退 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapMaskBitsCommon.ush` | `16-59` |
| 页表清空 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | `2332-2333` |
| 页分配边界（Dilation） | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | `118-124`、`151-157` |
| 页 Dilation shader | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf` | `87-142`、`606-628` |
| 投影输出格式 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp` | `392-410` |
| OnePass 输出 MaskBits | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp` | `258-275` |
| OnePass Mask 格式选择 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | `803-821` |
| 方向光/局部光 CVar | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | `238-244`、`399-513` |
| Clipmap 级别与分辨率 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp` | `29-75`、`145-180`、`228-239` |
| 方向光独立投影入口 | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp` | `873-899`、`976-997` |
| OnePass 开关 | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp` | `70-75` |
| 反向 Z 正交矩阵 | `Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h` | `65-72` |
| 光照衰减 sqrt 编解码 | `Engine/Shaders/Private/Common.ush` | `1251-1274`、`1377-1379` |

### 1.3 方向光 VSM 数据流

```text
PageMarking.usf
  Gbuffer depth -> clipmap level -> virtual page (128x128 texels)
  -> optional PageDilation of +/- diagonal neighbour
  -> PageTable entry / PageFlags

VirtualShadowMapProjection.usf :: ProjectLight
  -> (non-subsurface) P += WorldNormal * NormalBiasLength
  -> RayStartDistance / screen-ray contact offset
  -> TraceDirectional (SMRT, default RayCount=7) OR SampleVirtualShadowMapDirectional (1 sample)
       -> Clipmap level from log2(distance to clipmap origin) + ResolutionLodBias
       -> SampleVirtualShadowMapClipmap
            -> PageTable at requested level
            -> LODOffset > 0: integer page remap + coarser clipmap transform
            -> physical page * 128 + texel-in-page
       -> ComputeVirtualShadowMapOptimalSlopeBias
       -> occluderDepth - slopeBias - rayStartBias > receiverDepth ?
  -> OnePass (local lights): 4-bit/light into uint4 ShadowMaskBits
     OR per-light directional: float2 ShadowFactor into PF_G16R16
```

### 1.4 VSM 的页、页表和 Clipmap 是“虚拟页”而不是纹理图集

- 页大小固定为 128×128：`VSM_LOG2_PAGE_SIZE=7`、`VSM_PAGE_SIZE=1<<7`，见 `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:10-13`。
- 每级虚拟页网格为 128×128（16384 个虚拟页）：`VSM_LOG2_LEVEL0_DIM_PAGES_XY=7`、`VSM_MAX_MIP_LEVELS=8`、`VSM_VIRTUAL_MAX_RESOLUTION_XY=16384`，见 `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:14-18`。
- 物理页池用 `R32_UINT` 存浮点位模式，shader 用 `asfloat` 读取：见 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:980-989` 与 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:97-100`。
- 这决定了：**3x3 PCF 的每一个样本都必须独立做页表解析，不能把物理页池当作连续 2D 阴影纹理做硬件双线性。**

---

## 2. 方向光 VSM 偏移体系：Normal Bias、Receiver-Plane Slope Bias 与 Reverse-Z 比较

### 2.1 Clipmap 级别选择

`CalcAbsoluteClipmapLevel` 用接收点到 clipmap 原点的欧氏距离取 `log2`，再叠加分辨率偏置：

```text
L_abs = log2( length( P_translated + (ViewToShadowTranslation - ClipmapWorldOriginOffset) ) )
        + ResolutionLodBias
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:15-29`。方向光投影随后取 `floor(L_abs)`，并计算相对基础 clipmap 的索引；超出剩余级数时保持初始结果 `ShadowFactor=1.0`（视为无阴影）：见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:350-362`、`390-395`。

每个级别实际覆盖半径为 `2^(AbsoluteLevel+1)`；源码注释明确“级别向下取整，因此半径要覆盖到 2^(Level+1)”：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:157-165`。

方向光默认级别范围为 6..22，共 17 级：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:44-55`。`ResolutionLodBiasDirectional` 默认 -0.5，移动光源偏置默认 +0.5：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:29-42`。实际写入 shader 的 `ResolutionLodBias` 还叠加：

- 由相机投影尺度、视口宽度、虚拟最大分辨率推得的 `log2(LodScale)`；
- 每光源的 `GetVSMResolutionLodBias()`；
- 最后 `max(0, ...)`。

源码：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:228-239`、`516-541`。

### 2.2 接收端法线偏移（VirtualShadowMap Normal Bias）

**像素世界位置偏移**，不是深度偏移。`ProjectLight` 在采样前执行：

```hlsl
TranslatedWorldPosition += WorldNormal * VirtualShadowMapGetNormalBiasLength(TranslatedWorldPosition);
```

条件：仅 `!ShadingInfo.bIsSubsurface` 时执行；hair 输入也会走这次偏移（其 `WorldNormal` 在 `ProjectLight` 中已被替换为光方向 `L`）。见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:243-250`、`245`。

长度公式：

```text
D_cm = GetDistanceToCameraFromViewVector(P - CameraOrigin)
L_cm = max( 0.02, (r.Shadow.Virtual.NormalBias / 1000.0) * D_cm / GetCotanHalfFieldOfView().x )
```

对应源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:139-145`；C++ 把 CVar 除以 1000 后送入 uniform：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:561-564`、`640`。

- `GetCotanHalfFieldOfView().x` 是 `1 / tan(FieldOfViewWideAngles * 0.5)` 的 X 分量：`Engine/Shaders/Private/CommonViewUniformBuffer.ush:9-27`。
- 透视下 `D` 是到相机的欧氏距离；正交下先用 `length^2 / dot(DistanceVector, ViewForward)` 修正为沿 view forward 的平面深度，见 `Engine/Shaders/Private/Common.ush:1502-1514`。
- 最小值 `0.02` 的单位是 UE 世界单位厘米。
- CVar 默认 `0.5`，注释明确“按相机距离缩放；值大可以避免接近平行光源的表面伪影，但也会可见地偏移阴影并增加命中未映射页的机会”：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:406-412`。

**cm → m 精确换算**（UE 世界单位 cm，Maho 为 m）：

```text
L_m = max( 0.0002, (r.Shadow.Virtual.NormalBias / 1000.0) * D_m / cot(0.5 * FOV_wide) )
```

其中 0.0002 m = 0.2 mm 是最小值。默认 `r.Shadow.Virtual.NormalBias=0.5` 且 FOV=90° 时，系数为 `0.0005 m/m`，即 0.5 mm/m（再乘 FOV 项）。

### 2.3 Receiver-Plane / Optimal Slope Bias

VSM 的 receiver-plane 斜率偏移函数是 `ComputeVirtualShadowMapOptimalSlopeBias`，**不是**经典阴影的 `ProjectionDepthBias`，也没有在 VSM 目录中检索到 `ComputeReceiverPlaneDepthBias`。经典阴影的 receiver/slope bias 以 `ProjectionDepthBias` 四分量形式由 CPU 传入，见 `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1201`；VSM 方向光则使用下述独立公式。

公式（严格按 UE HLSL）：

```text
Plane_w        = (EstimatedGeoWorldNormal, -dot(EstimatedGeoWorldNormal, P))
Plane_uv       = mul(Plane_w, TranslatedWorldToShadowUVNormalMatrix)          // UE 为行向量 HLSL mul
DepthSlopeUV   = -Plane_uv.xy / Plane_uv.z
TexelCenter    = float2(uint2(SmSample.VirtualTexelAddress)) + 0.5
TexelOffset    = TexelCenter - SmSample.VirtualTexelAddressFloat
TexelOffsetUV  = TexelOffset / CalcLevelDimsTexels(SmSample.MipLevel)
OptimalBias    = 2.0 * max(0.0, dot(DepthSlopeUV, TexelOffsetUV))
OptimalBias    = min(OptimalBias, abs(100.0 * ShadowViewToClipMatrix._33))
OptimalBias   *= 1 << (SmSample.VirtualShadowMapId - RequestedVirtualShadowMapId)
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:266-297`。关键点：

- `2.0` 的源码注释是 “2x factor due to lack of precision (probably)”，这是 UE 的代码事实，不是本项目推导。
- `100.0 * abs(_33)` 是防退化斜率的钳制；`_33` 是反向 Z 正交矩阵的 Z scale，见 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:440-447`、`Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h:65-72`。
- 如果实际采样的是更粗的 clipmap/mip，末行按 `2^(sampled-requested)` 放大偏移。注释说明采样级只能比请求级更粗；先钳制再缩放，以保证世界空间一致：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:288-294`。
- 方向光 SMRT 在进入射线遍历前，另有一个斜率版本 `ComputeDepthSlopeDirectionalUV`，把 UV-depth 斜率钳制到 `±0.05`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:16-29`；初值函数使用 `2*max(0,dot)`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:31-36`。

**Slope Bias 与 Normal Bias 是否叠加？** 叠加，且作用域不同：

1. Normal Bias 先在**世界空间移动接收点** `P`，这会影响投影、clipmap 级选择和页查找（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:249`）；因此它会改变实际采样位置。
2. Slope Bias 在**深度空间**从采样得到的遮挡深度中减去，见下一节 `BiasedDepth` 公式。
3. 如果启用了屏幕空间接触阴影/射线起点偏移，`RayStartDistance` 还会沿光方向移动采样；SMRT 初始化时又从 slope bias 里扣除“已被 ray start offset 覆盖”的部分，避免重复偏置：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:104-110`。
4. 不是互斥关系；但 Normal Bias 变大时可能越过遮挡体导致 Peter-Panning，并提高未映射页命中率，CVar 注释本身也说明了这一点（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:406-412`）。

### 2.4 深度比较与 Ray Start Offset

方向光单点路径：

```text
RayStartBias = -RayStartDistance * ShadowViewToClipMatrix._33
BiasedDepth  = SmSample.Depth - OptimalSlopeBias - RayStartBias
if (BiasedDepth > ShadowUVz.z) { ShadowFactor = 0.0; ... }
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:420-437`。由于方向光用 `FReversedZOrthoMatrix`，深度越大越靠近光源；遮挡体深度大于接收体深度时判定遮挡。`RayStartDistance` 在函数入口被钳制为非负：同文件 `383-385`。

局部光透视版本的 `RayStartBias` 需要除以 `ShadowUVz.w`，方向光正交不需要：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:505-510`。遮挡距离公式：

```text
OccluderViewZ    = (OccluderDepth - ShadowViewToClipMatrix._43) / _33
ReceiverViewZ    = (ReceiverDepth - _43) / _33
OccluderDistance = max(1e-6, ReceiverViewZ - OccluderViewZ)
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:299-309`。`VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE=1e-6` 定义在同文件 `13`。

### 2.5 Reverse-Z 与经典 `CalculateOcclusion` 的区别

VSM 每个样本只做：

- 有效页 + `occluderDepth > receiverDepth + biases` → `ShadowFactor=0`；
- 有效页但不遮挡 → `1`；
- 无效页/无页 → 初始化值 `1`（未阴影）。

因此 VSM 单点输出天然是硬 0/1，连续值来自 SMRT 的多射线命中比例或后续滤波，而不是经典 PCF 的 soft depth transition。

经典阴影路径的 `CalculateOcclusion` 则是：

```text
TransitionScale = 1 / ComputeTransitionSize()
ShadowFactor    = saturate( (ShadowmapDepth - SceneDepth) * TransitionScale + 1 )
                  // 等价于 saturate(ShadowmapDepth*T - (SceneDepth*T - 1))
if (bTreatMaxDepthUnshadowed) ShadowFactor = saturate(ShadowFactor + (ShadowmapDepth > 0.99))
```

源码：`Engine/Shaders/Private/ShadowFilteringCommon.ush:151-180`；`TransitionScale` 由 `1.0 / TransitionSize` 写入：`Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1165-1169`。`Engine/Source/Runtime/Renderer/Private/ShadowProjectionPixelShader.usf:242-260` 把该设置交给 `ManualPCF`。

经典阴影的 `TransitionScale` 还在局部光/NoL 路径中被乘上 `ProjectionDepthBiasParameters.z`：`Engine/Shaders/Private/ShadowProjectionPixelShader.usf:247-250`。这不是 VSM 的 `OptimalSlopeBias`，两套公式不要混用。

### 2.6 cm → m 的其他换算

- 级别半径：UE `2^(Level+1)` cm，等价 `2^(Level+1) / 100` m。默认最后一级 22 对应约 `2^23 cm = 83.9 km`。
- 斜率钳制：`abs(100 * _33)` 是归一化反向 Z 深度单位；在当前线性正交深度尺度下，等价于 100 个 UE 世界单位（cm），即 1 m。若 Maho 直接存“有符号光轴米制”，不要照搬这个 100 常数；应直接对米制深度斜率做等效钳制。
- Normal Bias：`0.02 cm -> 0.0002 m`；CVar 0.5 的 `/1000` 系数在米制下仍表示 `0.0005 m/m`（默认 FOV=90° 时）。
- UE 的 `_33` 来自 `-ZScale`：`FReversedZOrthoMatrix` 的第三列第三行为 `-ZScale`，见 `Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h:65-72`；clipmap 的 `ZScale` 构造见 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:440-447`。

---

## 3. `Manual3x3PCF` 及 UE 5.6 实际 PCF 核的逐行数学蒸馏

### 3.1 命名纠正

UE 5.6 实际存在：

- `PCF2x2`：`ShadowFilteringCommon.ush:44-59`
- `PCF3x3`：`ShadowFilteringCommon.ush:66-88`
- `PCF3x3gather`：`ShadowFilteringCommon.ush:97-119`
- `HorizontalPCF5x2` / `PCF1x1`：`ShadowFilteringCommon.ush:122-149`
- `Manual3x3PCF`：`ShadowFilteringCommon.ush:244-261`
- `Manual5x5PCF`：`ShadowFilteringCommon.ush:263-294`
- `Manual2x2PCF`：`ShadowFilteringCommon.ush:297-310`
- `Manual1x1PCF`：`ShadowFilteringCommon.ush:334-349`
- `ManualPCF`：`ShadowFilteringCommon.ush:352-364`

没有 `ManualPCF3x3` 或 `Manual3x3` 这个名称。`Manual3x3PCF` 的注释是 “medium quality, 4x4 samples, using and not using gather4”（`244-261`）；它自身调用 4 次 `Gather`，每次 2×2，合计 4×4 个深度纹素，然后合成 3×3 有效核。`ManualPCF` 是分派器：`SHADOW_QUALITY==1` → `ManualNoFiltering`；`==2` → `Manual1x1PCF`；`==3` → `Manual3x3PCF`；否则 → `Manual5x5PCF`（`352-364`）。

### 3.2 所有权重都作用在“可见度”上，不是原始深度

经典 PCF 不是先对深度做平均再比较。`FetchRowOfThree` 对每个深度样本调用 `CalculateOcclusion(Values, Settings)`（`ShadowFilteringCommon.ush:216-223`）；`Manual3x3` 对每个 `Gather` 的 4 个深度调用 `CalculateOcclusion`，再交给 `PCF3x3gather`（`244-259`）。`Manual1x1` 同理（`334-348`）。也就是说：

```text
O_i = CalculateOcclusion(ShadowDepth_i, Settings)  // [0,1]
ShadowFactor = sum_i w_i * O_i / sum_i w_i
```

这是 VSM/PCF 移植的关键工业约定：遮挡因子过滤，避免跨页/跨深度的深度值被线性混合后产生“中间深度”造成漏光。

### 3.3 精确权重公式

把亚纹素小数记为 `f`。源码中的一维权重可以统一写成：

```text
K=2 (Manual2x2):  w(f) = [1-f, 1, f]            , 归一化 /4
K=3 (Manual3x3):  w(f) = [1-f, 1, 1, f]         , 归一化 /9
K=5 (Manual5x5):  w(f) = [1-f, 1, 1, 1, 1, f]   , 归一化 /25
K=1 (Manual1x1):  w(f) = [1-f, f]               , 归一化 /1
```

二维权重是 `w(fy) ⊗ w(fx)`。一维权重和为对应核宽（3、5、2），因此归一化分母是 `3*3=9`、`5*5=25`、`2*2=4`。这就是源码中的 `1/9`、`0.04f`、`0.25f`：

- `PCF2x2` 使用 `0.25f`：`ShadowFilteringCommon.ush:58`。
- `PCF3x3` / `PCF3x3gather` 使用 `1/9`：`66-88`、`97-119`。
- `Manual5x5PCF` 使用 `0.04f`：`263-294`。
- `PCF1x1` 不写显式归一化，权重和本来为 1：`144-149`。

**推导**：对宽度为 K 的均匀 box kernel，在亚纹素位移 `f` 下，离散响应分布在 `K+1` 个整数位置：`[1-f, 1, ..., 1, f]`，中间有 `K-1` 个 1，总和为 K。K=3 得 `[1-f,1,1,f]`；K=5 得 `[1-f,1,1,1,1,f]`；当 `f=0` 时末端权重为 0，退化为 K 个等权中心采样。源码使用这种写法正是为了避免在硬件 Gather 的 2×2 边界上和整数 texel 格点上重复/漏采样。

#### 3.3.1 `Manual3x3PCF` 的采样坐标与 4×4 足迹

```
TexelPos      = ShadowPosition * ShadowBufferSize.xy - 0.5
Fraction      = frac(TexelPos)
TexelCorner   = floor(TexelPos)
SamplePos     = (TexelCorner + 1.0) * ShadowBufferSize.zw
```

源码：`ShadowFilteringCommon.ush:248-254`。`ShadowBufferSize.xy` 是阴影贴图尺寸，`.zw` 是其倒数：`FPCFSamplerSettings` 定义见 `13-38`，CPU 写入见 `Engine/Source/Runtime/Renderer/Private/ShadowRendering.h:1172-1177`。

随后 4 次 Gather，偏移分别是：

- `int2(-1,-1)`：左上 2×2，源码变量 `SampleValues0`
- `int2(+1,-1)`：右上 2×2，`SampleValues1`
- `int2(-1,+1)`：左下 2×2，`SampleValues2`
- `int2(+1,+1)`：右下 2×2，`SampleValues3`

见 `ShadowFilteringCommon.ush:252-258`。每次 Gather 返回 2×2，并在 `CalculateOcclusion` 后成为可见度。`PCF3x3gather` 的注释说明 Gather 的 `xyzw` 是“以查询位置左下方的样本开始，逆时针”的顺序（`91-97`）。

因此：

- **没有 9 个 texel 中心逐个采样**。
- 也没有 4×4 个中心采样后直接做 16 次相同权重。
- 它是 **4×4 个 texel 源足迹**，以 `w(f)` 的分数重叠组合成 **3×3 有效箱式核**；4 次 Gather 是硬件级优化。
- 若用普通点采样等价移植，需要取 4×4 的 16 个 texel，按上述 `w3` 二维权重加权；当 `Fraction=0` 时只有 3×3 个非零权重。

`PCF3x3gather` 的精确累加结构（源码 `ShadowFilteringCommon.ush:99-118`）：

```text
R.x = V0.w*(1-fx) + V0.z + V1.w + V1.z*fx
R.y = V0.x*(1-fx) + V0.y + V1.x + V1.y*fx
R.z = V2.w*(1-fx) + V2.z + V3.w + V3.z*fx
R.w = V2.x*(1-fx) + V2.y + V3.x + V3.y*fx
return dot(R, [1-fy, 1, 1, fy] / 9)
```

其中 `V0` 左上是 `Gather(...,(-1,-1))`，`V1` 右上是 `(+1,-1)`，`V2` 左下是 `(-1,+1)`，`V3` 右下是 `(+1,+1)`。`PCF3x3gather` 本身没有 `saturate`，但输入的 `CalculateOcclusion` 已经饱和到 `[0,1]`；`PCF3x3` 的非 gather 版本显式 `saturate`（`66-88`）。移植时不要把这两个版本误当成不同的核；它们只是同一个权重公式的不同数据组织。

#### 3.3.2 `Manual5x5PCF` 的采样坐标

```
TexelPos = ShadowPosition * N - 0.5
Fraction = frac(TexelPos)
SamplePos = (floor(TexelPos)+1) * (1/N)
```

`Gather` 偏移为：X/Y 各取 `-2, 0, +2`，总共 9 次 Gather，形成 6×6 源足迹（`ShadowFilteringCommon.ush:266-290`）。水平函数 `HorizontalPCF5x2`（`122-141`）把每一行 6 个 texel 的权重压成两个值；垂直方向再按 `[1-fy,1,1,fy]` 组合，最终乘 `0.04 = 1/25`（`276-293`）。它在整数 `Fraction` 时退化为 5×5 个中心采样。

#### 3.3.3 其他核

- `Manual2x2PCF`：`TexelPos=P*N`，`Fraction=frac`，`TexelCenter=floor+0.5`，然后 `FetchRowOfThree` 取 3×3 个纹素，`PCF2x2` 用 `[1-f,1,f]` 归一化 `/4`（`297-310`、`44-59`）。它是 3×3 源足迹合成 2×2 有效核。
- `Manual1x1PCF`：一次 Gather 取 2×2，`PCF1x1` 做 `lerp` 后归一化（`334-349`、`144-149`）；实质是 1×1 的双线性查询。
- `ManualNoFiltering`：一个采样直接 `CalculateOcclusion`（`328-332`）。

### 3.4 `ManualPCF` 仅在经典路径使用

经典投影像素着色器的调用：

```hlsl
Shadow = ManualPCF(ShadowPosition.xy, Settings);
```

在 `Engine/Shaders/Private/ShadowProjectionPixelShader.usf:258-260`，并且 `Settings` 在 `242-256` 初始化。`ManualPCF` 还通过移动端经典光照路径调用（`Engine/Shaders/Private/MobileLightingCommon.ush:134-136`）。

VSM 不包含这个 include，VSM 投影函数也没有调用 `ManualPCF` / `Manual3x3PCF`。不要因为两者都叫 ShadowMap 就认为默认方向光 VSM 在跑 Manual3x3。

### 3.5 VSM 的实际方向光采样与“连续 ShadowFactor”

`ProjectLight` 在方向光分支：

```text
if GetSMRTRayCount() > 0:
    TraceDirectional(...)
else:
    SampleVirtualShadowMapDirectional(...)
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:269-289`。`GetSMRTRayCount()` 读取 `VirtualShadowMap.SMRTRayCountDirectional`：同文件 `102-109`。**在启用 VSM 后**，默认 `r.Shadow.Virtual.SMRT.RayCountDirectional=7`，所以 UE 5.6 默认方向光 VSM 是 SMRT，不是单点：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:468-473`。将其设为 0 才回到单点 `SampleVirtualShadowMapDirectional`。

SMRT 的连续可见度就是命中/未命中比例：

```text
Result.ShadowFactor = RayMissCount / RayCount
RayCount = min(i+1, MaxRayCount)
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:235-318`，关键在 `306-316`。`SMRTFindSample` 用 `SampleVirtualShadowMapClipmap`，每个步进样本都是一个虚拟页查询：同文件 `124-145`。单条射线只要命中一个遮挡深度就记为 hit；步进/比较逻辑见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:53-136`。

SMRT 的深度比较中还包含一个相对误差保护，注释明确说明用于避免数值精度造成全阴影区闪烁：

```text
CompareTolerance = abs(DeltaReferenceDepth) * 1.05
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:83-90`。这是 Maho 移植数值深度比较时值得复用的工业保护。

`VirtualShadowMapProjectionFilter` 的蓝噪声抖动只在这条投影路径中显式调用：

- 条件：`ShadowFactor > 1/60 && ShadowFactor < 1`；
- 加 `(BlueNoiseScalar - 0.5) * (1/15)`；
- 再 `saturate`。

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionFilter.ush:18-26`。调用点在 OnePass 分支：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:847`；逐光的 `OutShadowFactor` 分支（`874-885`）没有调用该滤波函数。它是以 4-bit 量化步长数量级做的噪声，不是 3x3 空间核。

### 3.6 跨物理页（128×128 边界）与跨 Clipmap 级的工业处理

#### 3.6.1 页表项格式

`FShadowPhysicalPage` 的位布局（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:221-265`）：

```text
bits [0:9]    PhysicalAddress.x
bits [10:19]  PhysicalAddress.y
bits [20:25]  LODOffset
bits [30]     bThisLODValidForRendering
bits [31]     bAnyLODValid
```

`VSM_PHYSICAL_PAGE_INVALID = 0x00000000`（同文件 `238-240`）；页表每帧清 0：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2332-2333`。`bThisLODValid = bAnyLODValid && LODOffset==0`（`VirtualShadowMapPageAccessCommon.ush:256-265`）。

#### 3.6.2 逐样本页表查询

方向光：

1. `SampleVirtualShadowMapDirectional` 先按接收点选 clipmap 级。
2. 调用 `SampleVirtualShadowMapClipmap`。
3. 该函数把 UV 乘以 128 得到 `BasePage`，先查请求级页表；如果 `bAnyLODValid` 且有 `LODOffset`，说明该页实际上映射在更粗的 clipmap 级。
4. 用整数页变换和浮点 UV/深度变换，把请求级坐标改写到粗级，随后在粗级页表中读取物理页。
5. 物理地址：

```text
PhysicalTexelAddress = PhysicalPageEntry.PhysicalAddress * VSM_PAGE_SIZE
                     + (VirtualTexelAddress & VSM_PAGE_SIZE_MASK)
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:193-244`，特别是 `199-240`；`VirtualShadowMapPageAccessCommon.ush:267-328`。

**边界保护**：回退到粗级时，先计算整数页地址（`CalcClipmapOffsetLevelPage`），再把虚拟 texel 地址钳制在该页的 `128×128` 范围内；浮点 texel 地址故意不钳制，以保持 Optimal Slope Bias 的亚纹素信息。源码注释明确这一点：`VirtualShadowMapProjectionCommon.ush:214-228`。整数页变换：

```text
OffsetScale = VSM_LEVEL0_DIM_PAGES_XY >> 2 = 128 >> 2 = 32
BasePageOffset  = 32 * ProjectionDataA.ClipmapCornerRelativeOffset
LevelPageOffset = 32 * ProjectionDataB.ClipmapCornerRelativeOffset
vPage = (BasePage - BasePageOffset + (LevelPageOffset << LevelOffset)) >> LevelOffset
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:177-189`。这套整数运算用于避免在页边界做浮点比较时漏掉已映射页。

#### 3.6.3 跨 Clipmap 级的 UV/深度变换

```text
Scale = LevelOffset >= 0 ? 1 / 2^LevelOffset : 2^(-LevelOffset)
Bias.xy = 0.25 * (OffsetB - Scale * OffsetA)
Bias.z  = ShadowViewToClipMatrixB[3][2] - Scale * ShadowViewToClipMatrixA[3][2]
ClipmapUV = ShadowMapUV * Scale + Bias.xy
Depth_out = (PhysicalDepth - Bias.z) / Scale
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:148-175`、`220-240`。其中 `OffsetA/B` 是 `ClipmapCornerRelativeOffset`。`0.25 = 32 / 128` 的来源是：

- 每级半径 `2^(Level+1)`，每级宽度是 `4` 个半径：`HalfLevelDim = 2*RawRadius`、`RadiiPerLevel=4`，见 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:323-324`、`342-350`。
- 每级 128 页，故每半径 32 页：`PageOffset = CornerOffset * (Level0DimPagesXY >> 2)`，见同文件 `386-389`。
- `ClipmapCornerRelativeOffset` 以半径为单位，转成页比例时是 `32/128=0.25`。

这也是 UE 跨级采样不出现接缝的核心实现：各级的 snapped origin 不同，必须用这个仿射变换把 UV 和深度统一到请求级参考系。源码里也注明了相对 Z bias 会因缓存导致的深度范围固定而变化：`VirtualShadowMapProjectionCommon.ush:169-172`。

#### 3.6.4 无效页、空纹素与回退

- 无效页表项（全 0）→ `bAnyLODValid=false` → `FVirtualShadowMapSample.bValid=false`。
- `SampleVirtualShadowMapDirectional` 的初始值 `ShadowFactor=1.0`（`InitVirtualShadowMapSampleResult`，`VirtualShadowMapProjectionCommon.ush:350-362`），因此未映射页/超出 clipmap 范围的默认合同是**未阴影**。
- SMRT 中无效样本不会成为 hit；所有射线均未命中时返回 `1.0`；射线未命中数/总射线数形成连续值（`VirtualShadowMapProjectionDirectional.ush:306-318`）。
- 已映射物理页被清成 0：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:884-890`。在方向光反向 Z 下 0 是远平面，不会大于接收深度，因此表现为未遮挡；这不是“空纹素遮挡”。
- “页缺失”主要在**页分配阶段**靠 Page Dilation 缓解：`r.Shadow.Virtual.PageDilationBorderSizeDirectional` 默认 0.05，见 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:118-124`。页标记时根据 group 奇偶生成对角方向 `±` 偏置，并额外标记 `PageAddressFloat ± PageDilationOffset` 页：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:606-612`、`124-141`。注释明确“不必检查 8 个相邻页，只需一个对角方向即可，且只需检查一个对角以最小化开销”：`606-609`。

#### 3.6.5 UE VSM 不做跨页 PCF

VSM 的物理页池由页表映射，页与页在物理地址上相邻不代表空间连续；采样使用 `PhysicalPagePool.Load`，不是带过滤的 `Sample`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:97-100`。因此，**在 VSM 上直接套 3x3 PCF 时，每一个 tap 必须独立解析页表，而不是直接对物理页池做双线性采样**。硬件双线性会把不同页的无效/邻页 texel 混合，违背 UE 的页表隔离语义。

另外，UE VSM 的页内采样是 `Load` 单点，没有跨页的 `LODOffset` 权重混合；`SampleVirtualShadowMapClipmap` 只选择一个页表项并在必要时整体回退到粗级，不把细级与粗级结果按权重混合。SMRT 也只用每条射线的一个 clipmap 起点与逐样本回退，不做“跨级可见度 lerp”（`VirtualShadowMapProjectionDirectional.ush:38-71`、`124-145`）。

---

## 4. ShadowFactor 连续可见度输出与打包契约

### 4.1 方向光逐光路径：16-bit，不是 4-bit，也不是 R16F

方向光在默认调用点走 per-light 投影：`LightProxy != nullptr` 时把输出绑定为 `OutShadowFactor`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp:258-275`）。`ProjectLight` 返回的 `Result.ShadowFactor` 写入：

```hlsl
OutShadowFactor[PixelPos] = Result.ShadowFactor.xx;
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:874-885`。

绑定的位图格式是 `PF_G16R16`：

```cpp
FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(
    Extent, PF_G16R16, FClearValueBinding(ClearColor),
    TexCreate_ShaderResource | TexCreate_UAV);
```

源码：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapProjection.cpp:392-404`。`PF_G16R16` 在像素格式表中是两个 16-bit 分量、4 字节（`Engine/Source/Runtime/Core/Private/Misc/PixelFormat.cpp:48`），与 `PF_G16R16F`（float16）是两个不同的格式（同表 `49`）。因此：

- 逐光中间缓冲：**16-bit UNORM × 2 通道**。
- 不是 `R8_UNORM`，不是 `R16F`。
- 第二通道在这条路径写的是同一个 `ShadowFactor`（`.xx`），但文档接口以 `float2` 存在。

**最终屏幕阴影掩码的 sqrt 编码**：

- 常规方向光投影入口 `bModulateRGB=false`：`ShadowSceneRenderer.cpp:985-996`。
- `VirtualShadowMapCompositePS` 在 `bModulateRGB==0` 时执行 `EncodeLightAttenuation(...)`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionComposite.usf:36-42`。
- `EncodeLightAttenuation = sqrt(x)`；`DecodeLightAttenuation = x^2`。源码注释说明 sqrt 是为了把更多位分配给暗部、减少 banding：`Engine/Shaders/Private/Common.ush:1251-1274`。
- 读取端 `GetPerPixelLightAttenuation` 调用 `DecodeLightAttenuation`：`Engine/Shaders/Private/Common.ush:1377-1379`。
- 存在 `bModulateRGB=true` 的专门路径（例如按 RGB 调制，代码注释举了水面），它会直接写线性 `ShadowFactor.xxxx`，不走 sqrt 编码：`ShadowSceneRenderer.cpp:873-899`、`VirtualShadowMapProjection.cpp:561-575`。Maho 落地时必须选定“每缓冲一个语义”，不能在同一 shader 中混用平方与线性。

因此，方向光标准路径的端到端契约是：

```text
ProjectLight: linear ShadowFactor [0,1]
  -> PF_G16R16 intermediate
  -> Composite: encode sqrt
  -> final ShadowMask texture
  -> shading: square decode
```

### 4.2 OnePass 路径：每灯 4-bit，线性量化

`VirtualShadowMapProjection` 的 `ONE_PASS_PROJECTION` 分支把每灯结果写入 `uint4 ShadowMaskBits`：

```hlsl
uint4 ShadowMask = InitializePackedShadowMask(); // 0
...
FilterVirtualShadowMapSampleResult(PixelPos, Result);
PackShadowMask(ShadowMask, Result.ShadowFactor, Index);
OutShadowMaskBits[PixelPos] = ShadowMask;
```

源码：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:817-856`。

打包函数：

```hlsl
uint Value = uint(round(InShadowFactor * 15.0f)) & 15U;
uint Dword = InLightIndex / 8;
InOutShadowMask.x ^= (Dword==0) ? Value << ((InLightIndex)*4U)     : 0U;
InOutShadowMask.y ^= (Dword==1) ? Value << ((InLightIndex-8U)*4U)  : 0U;
InOutShadowMask.z ^= (Dword==2) ? Value << ((InLightIndex-16U)*4U) : 0U;
InOutShadowMask.w ^= (Dword==3) ? Value << ((InLightIndex-24U)*4U) : 0U;
```

源码：`Engine/Shaders/Private/LightGridCommon.ush:285-294`。解包：

```hlsl
uint MaskBits = (InShadowMask[Dword] >> (InLightIndex - Dword*8U)*4U) & 15U;
return float(MaskBits) / 15.0f;
```

源码：`LightGridCommon.ush:296-301`。特性和风险：

- 每灯 **4 bit**，每 DWORD 8 灯，`uint4` 最多 32 灯。
- 初值必须为 0，且用 **XOR** 写入；每个灯槽每像素只能写一次。若在错误前提（非零初值/重复写）下使用 XOR，会翻转而不是覆盖。源码提供 `InitializePackedShadowMask()` 返回 0：`LightGridCommon.ush:275-278`。
- `& 15U` 只做位截断；输入必须先归一化到 `[0,1]`。`round(x*15)` 量化步长为 `1/15`，最大误差约 `1/30`。
- 另有带 dither 的 `UnpackShadowMask` 重载：仅当 `0<ShadowFactor<1` 时加 `(Dither-0.5)/16`，见 `LightGridCommon.ush:303-312`。VSM 的 `GetVirtualShadowMapMaskForLight` 使用的是无 dither 的 2 参数版本（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapMaskBitsCommon.ush:41-46`）。
- 蓝噪声抖动发生在打包前：`VirtualShadowMapProjectionFilter.ush:18-26`，幅度 `1/15`。

`GetPackedShadowMaskMaxLightCount()` 默认由 `r.Shadow.Virtual.OnePassProjection.MaxLightsPerPixel=16` 给出（`VirtualShadowMapArray.cpp:238-244`），在数组初始化时被钳制到 32（同文件 `724`）。最终格式根据灯数选择：

```cpp
if (<=8)  return PF_R32_UINT;          // 32 bpp
if (<=16) return PF_R32G32_UINT;       // 64 bpp
else      return PF_R32G32B32A32_UINT; // 128 bpp
```

源码：`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:803-821`；函数注释明确 “Currently 4bpp/light”（`803-808`）。因此默认 16 灯是 `PF_R32G32_UINT` / 64 bpp，而不是每灯一个 16-bit 通道。

OnePass 的 MaskBits 消费者是 `GetVirtualShadowMapMaskForLight`，见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapMaskBitsCommon.ush:16-59`。当目标灯的 light-grid 索引不在 `maxLightCount` 内时，它不报错，而是回退到单点 VSM 采样，并用 `StaticBias=200.0`：同文件 `41-57`。这是“每灯全量过滤”与“溢出灯回退”的工业边界设计。

OnePass 还有一条把 MaskBits 合成到屏幕 ShadowMask 的路径（`VirtualShadowMapCompositeFromMaskBitsPS`）：先 `GetVirtualShadowMapMaskForLight` 取出线性可见度，再调用 `EncodeLightAttenuation` 写入最终屏幕掩码，见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionComposite.usf:44-59`。所以区分两个阶段：

- OnePass 存储的 `ShadowMaskBits`：**4-bit、线性**；直接光照消费者按 `/15` 读取；
- 合成后的屏幕 ShadowMask：**sqrt 编码**，由 `GetPerPixelLightAttenuation` 平方还原。

### 4.3 两种输出的语义差异

| 路径 | 存储 | 每灯位宽 | 编码 | 消费者 |
|---|---|---|---|---|
| 方向光逐光 | `PF_G16R16`，`float2` | 16 bit/通道 | 中间线性；标准最终屏幕掩码经 `sqrt` | `GetPerPixelLightAttenuation` square |
| OnePass 局部光 | `PF_R32_UINT`/`R32G32`/`R32G32B32A32` | 4 bit | 线性，`round(f*15)` | `UnpackShadowMask` `/15` |
| OnePass 溢出灯 | 无默认 mask 位 | — | 回退单点 VSM | `SampleVirtualShadowMapLocal` |

`ShadowFactor` 的语义始终是：**0 = 完全遮挡，1 = 完全可见**。源码注释在 `FVirtualShadowMapSampleResult` 中直接写明：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:335-346`。`InitVirtualShadowMapSampleResult` 默认 `ShadowFactor=1.0`（`350-362`）。这是 Maho 对 `shBuffer` 的必须遵守的符号约定。

---

## 5. 工业避坑与边界条件

### 5.1 掠射角与退化平面

- `DepthSlopeUV = -Plane_uv.xy / Plane_uv.z` 没有显式 epsilon 保护；平面在阴影 UV 空间中接近侧视时 `z` 分量接近 0，除法会急剧放大甚至产生 Inf/NaN。源码能看到的保护是：方向光 SMRT 的 `ComputeDepthSlopeDirectionalUV` 把斜率钳制到 `±0.05`（`VirtualShadowMapProjectionDirectional.ush:24-29`），以及 `OptimalSlopeBias` 最终被 `min(..., abs(100*_33))` 钳制（`VirtualShadowMapProjectionCommon.ush:288-289`）。Maho 若用显式几何法线，建议先做 `abs(z) > eps` 判定；否则应把 bias 置为 clamp 上限，不要让 NaN 进入比较。
- `EstimatedGeoWorldNormal` 若为零向量/未归一化，平面项和 dot 都会退化。UE API 注释把“几何平面法线”作为理想输入（`VirtualShadowMapProjectionCommon.ush:370-376`）；`ProjectLight` 实际传入的是 G-Buffer 的 `WorldNormal`（`VirtualShadowMapProjection.usf:245-249`、`GetProjectionShadingInfo` `89-94`）。Maho 有 dx/dy 重建的几何法线与 `dlSurface` 着色法线时，建议：**斜率偏移优先用几何法线，Normal Bias 对齐 UE 现行行为用着色法线**；两者必须各自归一化和有退化保护，最终以测试决定是否反过来用，不要混成同一个变量。
- `2.0` 因子是 UE 的精度补偿注释项，不是物理常数；移植时不要把它和 Normal Bias 的 `0.5` 直接做单位比较。

### 5.2 空纹素、无效页与“0”的语义

- UE 页表无效值是 `0x00000000`（`VirtualShadowMapPageAccessCommon.ush:238-240`），页表每帧清 0（`VirtualShadowMapArray.cpp:2332-2333`）。
- 物理页内容清成 `0U`（`VirtualShadowMapPhysicalPageManagement.usf:884-890`），在反向 Z 中 0 是远平面；因此无效页/空页不应被解释为遮挡体。
- Maho 规定“0 保留给空纹素”，且打算继续使用该约定。移植时应显式区分：
  - 页表 key/tag 无效 → 该 tap 无效，不计入权重；
  - 页有效但 `depth==0` → 空纹素，等价于无遮挡，不能参与 `occluder > receiver` 的遮挡比较；
  - 接收端深度本身接近 0 时，不能把 0 距离当作“被遮挡”。
- 在固定权重 PCF 中，如果某个 tap 判为无效，**应删掉该 tap 并对其余权重归一化**；只有全部 tap 无效才回退 `1.0`。UE 的 VSM 没有跨页 3x3，因此没有现成的“跨页 PCF 权重归一”代码；这属于 Maho 扩展。若直接按固定 `/9` 并把无效 tap 当 0，会在页边界出现变暗伪影；若当 1 并保持 `/9`，会漏掉遮挡。两害相权，归一化和全无效回退 1 最符合 UE 的“未映射默认无阴影”语义，但必须作为独立机制测试。

### 5.3 Clipmap 接缝与跨级

- 各级的 `ClipmapCornerRelativeOffset` 不同；必须用 `Scale/Bias` 变换统一 UV 和深度。否则在视野/光源移动造成 origin snapping 时会出现页级跳变；`CalcClipmapOffsetLevelPage` 用整数页运算并钳制，就是为避免浮点边界漏页（`VirtualShadowMapProjectionCommon.ush:177-228`）。
- 粗细级深度范围不同，UE 在 `SampleVirtualShadowMapClipmap` 中把采样深度变换回请求级：`(depth - Bias.z)/Scale`，见 `VirtualShadowMapProjectionCommon.ush:235-240`。如果 Maho 使用全局绝对米制深度，可以免去该深度重标定，但 UV 仿射变换和页地址整数变换仍不能省；需要在移植文档中显式声明这一简化，避免“看到 UE 有 Bias.z 就照抄”的无效复杂度。
- 采用 SMRT 时，射线起点选一个最细映射 clipmap，后续样本允许页回退到更粗级（`GetMappedClipmapId`，`VirtualShadowMapProjectionDirectional.ush:38-71`）；UE 不会把细级与粗级结果平滑混合。Maho 若在 3x3 PCF 中对不同 tap 使用不同级，建议每个 tap 独立计算自己的 slope bias/clipmap，再把**可见度**按权重合并；不要在合并前直接平均不同级的原始深度。
- 不要把 `Mip` 和 `Clipmap Level` 混在一起：方向光 clipmap 的每个级是一个独立 VSM；局部光 VSM 才主要使用 8 个 mip（`VSM_MAX_MIP_LEVELS=8`，`VirtualShadowMapDefinitions.h:17`）。默认方向光是 17 个 clipmap，不是 8 个 mip。Maho 的 32 级需要独立的页表/物理页预算评估；UE 默认物理页上限是 2048（`VirtualShadowMapArray.cpp:91-100`），不能把 UE 默认预算直接套到 32 级。

### 5.4 Peter-Panning、接触阴影与 SMRT 射线长度

- Normal Bias 是沿法线的世界位置偏移，不是沿光方向的深度偏移。值过大时阴影接触点脱离物体（Peter-Panning），同时增大进入未映射页的概率；UE 的 CVar 注释直接点名“visibility offset shadows”和“increase the chance of hitting unmapped pages”（`VirtualShadowMapArray.cpp:406-412`）。
- SMRT 的射线长度按到相机的距离缩放，默认 `RayLengthScaleDirectional=1.5`；CVar 注释明确：太大会导致阴影脱离接触点，太小会限制屏幕空间半影尺寸（`VirtualShadowMapArray.cpp:499-505`、`VirtualShadowMapProjectionDirectional.ush:224-229`）。
- 斜率外推/`ExtrapolateMaxSlopeDirectional=5.0` 可以软化半影，但 CVar 注释警告可能“second occluder”后漏光（`VirtualShadowMapArray.cpp:482-489`）。这是 Maho 未来若接入 SMRT 时必须保留的参数语义，不能把它当作普通 blur radius。
- 接触阴影的 `ScreenRayLength` 默认 0.015，作用是在进入 VSM/SMRT 前做屏幕空间偏移（`VirtualShadowMapArray.cpp:399-404`、`VirtualShadowMapProjection.usf:254-267`）；SMRT 初始化时扣除已被 RayStartOffset 覆盖的 slope bias（`VirtualShadowMapProjectionDirectional.ush:104-110`），不要重复叠加。

### 5.5 数值精度与 FMA

- 经典 `CalculateOcclusion` 将 `(ShadowmapDepth - SceneDepth)*T + 1` 改写为 `ShadowmapDepth*T - (SceneDepth*T - 1)`，源码注释说明是为了让每像素常量从每样本常量中提出，便于优化（`ShadowFilteringCommon.ush:167-170`）。Maho 若手写同样的软过渡，可保留这个符号重排，但必须用 FMA/float 一致性测试验证边值。
- VSM 页池存的是 `R32_UINT`，shader 以 `asfloat` 还原；不要让插值器、打包或半精度中间量破坏深度位模式（`VirtualShadowMapProjectionCommon.ush:97-100`、`VirtualShadowMapCacheManager.cpp:980-989`）。
- SMRT 的 `1.05` 相对容差是为避免全阴影区的精度闪烁（`VirtualShadowMapSMRTTemplate.ush:83-90`）。Maho 若采用单点/多步比较，建议保留等价的 relative tolerance，而不是固定世界 epsilon；固定 epsilon 在远距离和近距离会失衡。
- 32 级 clipmap 的绝对米制深度会跨越很大范围；UE 通过 LWC、translated world 和逐级 origin 相对偏移来避免大数精度损失（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:368-377`、`PixelFormat`/`R32_UINT` 页池）。Maho 应使用相对级原点或相对相机坐标，不要在 shader 中直接对绝对米制大坐标做 `float` 相减后再判别。

### 5.6 打包/解包坑

- `PackShadowMask` 使用 XOR，要求 `InitializePackedShadowMask()` 的 0 初值，并且每灯槽只写一次；不要在同一像素循环里重复写同一 Index（`LightGridCommon.ush:285-294`）。
- `& 15U` 无法把超范围输入钳制为合法值，只会截断；`ShadowFactor` 必须在 `[0,1]` 内。UE 在抖动/比较路径中普遍做 `saturate`，Maho 应在打包前 `clamp`。
- 4-bit **存储**不 sqrt 编码；方向光 final screen mask 的 16-bit 及 OnePass MaskBits 合成后的屏幕掩码才 sqrt。不要把 4-bit 存了 sqrt，或把 16-bit 中间缓冲提前 sqrt；这会让 `UnpackShadowMask` 与 `DecodeLightAttenuation` 各自多/少一次平方。
- 4-bit 的 `UnpackShadowMask` 有 dither 重载，但 OnePass VSM 的消费者当前用无 dither 版本（`LightGridCommon.ush:296-312`，`VirtualShadowMapMaskBitsCommon.ush:41-46`）；如果 Maho 自己加 dither，必须注意它是在解包后加，而 UE OnePass 是在打包前由 `ProjectionFilter` 加，别重复。

### 5.7 CVar 默认值表

| CVar | 默认 | 出处 |
|---|---:|---|
| `r.Shadow.Virtual.Enable` | 0 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:78-89` |
| `r.Shadow.Virtual.MaxPhysicalPages` | 2048 | 同上 `91-100` |
| `r.Shadow.Virtual.PageDilationBorderSizeDirectional` | 0.05 | 同上 `118-124` |
| `r.Shadow.Virtual.PageDilationBorderSizeLocal` | 0.05 | 同上 `151-157` |
| `r.Shadow.Virtual.OnePassProjection.MaxLightsPerPixel` | 16 | 同上 `238-244` |
| `r.Shadow.Virtual.ScreenRayLength` | 0.015 | 同上 `399-404` |
| `r.Shadow.Virtual.NormalBias` | 0.5 | 同上 `406-412` |
| `r.Shadow.Virtual.SMRT.AdaptiveRayCount` | 1 | 同上 `414-419` |
| `r.Shadow.Virtual.SMRT.RayCountDirectional` | 7 | 同上 `468-473` |
| `r.Shadow.Virtual.SMRT.SamplesPerRayDirectional` | 8 | 同上 `475-480` |
| `r.Shadow.Virtual.SMRT.ExtrapolateMaxSlopeDirectional` | 5.0 | 同上 `482-489` |
| `r.Shadow.Virtual.SMRT.TexelDitherScaleDirectional` | 2.0 | 同上 `491-497` |
| `r.Shadow.Virtual.SMRT.RayLengthScaleDirectional` | 1.5 | 同上 `499-506` |
| `r.Shadow.Virtual.ResolutionLodBiasDirectional` | -0.5 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:29-34` |
| `r.Shadow.Virtual.ResolutionLodBiasDirectionalMoving` | 0.5 | 同上 `36-42` |
| `r.Shadow.Virtual.Clipmap.FirstLevel` | 6 | 同上 `44-49` |
| `r.Shadow.Virtual.Clipmap.LastLevel` | 22 | 同上 `50-55` |
| `r.Shadow.Virtual.Clipmap.FirstCoarseLevel` | 15 | 同上 `57-62` |
| `r.Shadow.Virtual.Clipmap.LastCoarseLevel` | 18 | 同上 `64-69` |
| `r.Shadow.Virtual.Clipmap.ZRangeScale` | 1000 | 同上 `71-76` |
| `r.Shadow.Virtual.UseReceiverMaskDirectional` | false | 同上 `145-150` |
| `r.Shadow.Virtual.OnePassProjection` | 1 | `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:70-75` |
| `r.ShadowQuality` | 5 | `Engine/Source/Runtime/Core/Private/HAL/ConsoleManager.cpp:3953-3958` |

注意：`r.Shadow.Virtual.Enable` 在 stock UE 5.6 的 CVar 默认是 0；实际项目通常由工程配置/设备配置启用。不要把 CVar 默认值当作“VSM 是否被工程使用”的唯一依据。

---

## 6. 对 MahoEngine2 的落地移植与裁剪建议

### 6.1 结论分级

- **direct-port（可直接复用数学/布局）**：Manual3x3/5x5 的分数权重公式、Normal Bias 距离公式、Optimal Slope Bias 的平面投影数学、反向 Z 比较的保护形式、SMRT 的 `1.05` 相对容差、4-bit 打包/解包公式。
- **adapt-interface（需要换数据底座）**：`SampleVirtualShadowMapClipmap` 的页表解析、`CalcClipmapRelativeTransform`、`VirtualShadowMapPageAccessCommon` 的物理地址计算、OnePass MaskBits 通道布局、方向光 16-bit 中间缓冲及标准屏幕掩码 sqrt 编码。
- **reference-only（不可直接作为 VSM 行为）**：`ShadowFilteringCommon.ush` 的空间 PCF 核是经典阴影贴图实现；VSM 上不存在默认的跨页 3x3 权重路径。Maho 若实现“VSM-aware 3x3”，应标注为在 UE 页/偏移数学之上的新滤波层。

### 6.2 函数级 GLSL 450 等价映射

| UE 函数/数学 | Maho GLSL 450 等价 | 级别 |
|---|---|---|
| `VirtualShadowMapGetNormalBiasLength` | 见 6.3；`distance` + `1/tan(0.5*fovX)`，米制最小值 0.0002 | direct-port |
| `ComputeVirtualShadowMapOptimalSlopeBias` | 平面 → UV 空间斜率 → `2*max(0,dot(slope, offsetUV))`，用米制深度时独立做世界单位钳制 | direct-port / adapt |
| `SampleVirtualShadowMapClipmap` | 逐 tap 查页表、LODOffset 回退、`texelFetch` 物理页 | adapt-interface |
| `SampleVirtualShadowMapDirectional` | 单个 VSM 样本 + 反向 Z 比较 + 默认 lit 的无效页语义 | adapt-interface |
| `TraceDirectional` | 可选 SMRT：7 条蓝噪声射线、每条 8 步、命中计数 | adapt-interface |
| `Manual3x3PCF` 权重 | `w=[1-f,1,1,f]`，4×4 源足迹 /9；只作为可选滤波层 | direct-port（核）/ reference-only（VSM 路径） |
| `Manual5x5PCF` 权重 | `w=[1-f,1,1,1,1,f]`，6×6 源足迹 /25 | direct-port（核） |
| `PackShadowMask/UnpackShadowMask` | 4-bit 打包；或按 6.7 改为 Maho 的更宽格式 | direct-port（若保持 4-bit） |
| `EncodeLightAttenuation` | 如果 Maho 最终屏幕掩码需要暗部精度，采用 `sqrt`/`square` 成对契约 | direct-port |

### 6.3 Normal Bias 的 GLSL 450 落地

设 `P_m` 为米制世界位置，`d_m` 为到相机距离，`fovX` 为水平 FOV，`c = 1.0/tan(0.5*fovX)`，保留 UE 参数语义（默认 0.5，即 0.5 mm/m at FOV 90°）：

```glsl
float mahoNormalBiasMetres(float d_m, float c, float cvarNormalBias)
{
    // UE 的 shader 公式原样为 max(0.02, (N/1000)*d_cm/c)，单位为 cm；
    // 世界单位换成 m 时 0.02cm -> 0.0002m。
    return max(0.0002, (cvarNormalBias / 1000.0) * d_m / c);
}
```

使用建议：

- 只对非次表面材质执行；UE 对 subsurface 跳过该世界位置偏移（`VirtualShadowMapProjection.usf:243-250`）。
- 法线先归一化；在 Maho 中用 `dlSurface`（着色法线）做偏移方向，避免与 dx/dy 几何法线的高频细节混用；若决定改用几何法线，必须整体测试 Peter-Panning 和自阴影。
- 偏移后再做 clipmap 级选择和页表查询，这是 UE 的顺序（`ProjectLight` 先加偏移，再调用 `TraceDirectional`/`SampleVirtualShadowMapDirectional`）。不要在偏移前先查页表再复用结果。
- 注意 0.0002m 最小值是米制，不是 UE 的 0.02。若把 `cvarNormalBias` 重新定义成“米/米”，务必在 C++ 层明确语义，不要在 shader 里重复除 1000。

### 6.4 Optimal Slope Bias 的 GLSL 450 落地

如 2.3 所述，使用与几何法线一致的平面。GLSL 矩阵乘法需要注意：

- UE shader 是 HLSL `mul(rowVector, matrix)`；GLSL 若把同一矩阵按列主序上传，等价写法需要 `transpose(M) * v`（具体取决于上传时是否已经把 UE 的 row-major 矩阵转置）。**不要凭习惯直接写 `M * v`，应以平面变换测试为准**。
- 如果 Maho 的矩阵定义为 `world -> shadowUV` 且采用列向量，`P_uv = transpose(inverse(M_worldToUV)) * P_w` 是平面变换的安全表达；等价于 UE 构造的 `TranslatedWorldToShadowUVNormalMatrix` 的语义。但无论用哪种写法，必须与 UE 的平面斜率在常量法线/平面测试中对齐。

公式（保持 UE 的分数形式）：

```glsl
float mahoOptimalSlopeBias(
    vec3 geometricNormalWorld, vec3 translatedWorldPos,
    mat4 worldToShadowUV, mat4 normalMatrix, // 按项目上传约定
    vec2 virtualTexelAddressFloat, vec2 texelCenter,
    float mipDim, float zScale33)
{
    vec3 n = normalize(geometricNormalWorld);
    vec4 planeW = vec4(n, -dot(n, translatedWorldPos));
    // UE: mul(planeW, TranslatedWorldToShadowUVNormalMatrix)（HLSL 行向量）
    vec4 planeUV = transpose(normalMatrix) * planeW; // 仍需按实际矩阵上传约定校正
    vec2 slope = -planeUV.xy / planeUV.z;
    vec2 offsetUV = (texelCenter - virtualTexelAddressFloat) / mipDim;
    float bias = 2.0 * max(0.0, dot(slope, offsetUV));
    // UE: min(bias, abs(100 * _33))，单位是当前归一化深度
    bias = min(bias, abs(100.0 * zScale33));
    return bias;
}
```

- 若深度存的是**绝对米制**而不是 UE 归一化反向 Z，则更干净的方式是直接对米制深度求 `d(depth)/d(uv)`，用同样的 `2*max(0,dot(..., offsetUV))` 得到米制 bias；不要再乘以 `100*_33` 的归一化常数。此时应把“UE 的 100 世界单位 = 1m”作为量级参考，用实际米制范围设定 clamp。
- 保留 `max(0,...)`，保证 receiver-plane bias 只向“更不遮挡”的方向修正。
- 如果采样 fallback 到了粗级，且 Maho 不是全局绝对深度，则需按 UE 的 `1 << (sampledId-requestedId)` 乘以斜率偏置（`VirtualShadowMapProjectionCommon.ush:291-294`）；若使用全局米制深度，该缩放不应照搬。
- `Plane_uv.z` 加 epsilon 保护（见 5.1）；不要静默产生 NaN。

### 6.5 页表/页回退的 GLSL 450 形态

Maho 已有 `128×128` 页、`128×128` 页/级、最多 32 级。可直接保留 UE 的整数地址结构，但 SSBO/纹理布局应由 Maho 定义。关键约定：

- 用 `texelFetch` 或 `imageLoad` 读取页表与物理页，**禁止**对物理页池使用 `texture` 双线性；只对页内单个 texel 做显式加权。
- 页表项至少编码：`physicalPageX/Y`、`LODOffset`、`valid`、`validForRendering`。Maho 的“key==0”可作为无效页/空页的哨兵，但要与空纹素深度语义区分。
- UV 进页表前保证在 `[0,1)`，避免向 `uvec2` 转换时的负值/越界；UE 的页边界查询使用整数页 math（`CalcClipmapOffsetLevelPage`）和显式 clamp（`VirtualShadowMapProjectionCommon.ush:214-228`），Maho 32 级时要复制这个保护。
- 每级若独立 snap origin，复制 UE 的 `ClipmapIndex = max(0, ClipmapLevel - BaseProjectionData.ClipmapLevel)`、`Scale=1/2^offset`、`Bias=0.25*(offsetB-scale*offsetA)` 形式，并做整数页变换；不要用浮点 `floor` 比较页地址。
- `PageDilationBorderSizeDirectional=0.05` 的机制建议直接复刻：页标记阶段在 `PageAddressFloat ± dither*0.05` 处额外 mark 页，且只做对角两个方向即可。这样在 3x3 PCF 跨页时，可减少“邻页未映射”导致的大量 invalid tap。

### 6.6 VSM-aware 3x3 的建议扩展（明确不是 UE 默认行为）

如果 Maho 要在 VSM 上实现 3x3，而不是只做单点/SMRT，建议这样做：

1. 在接收点选择一个 clipmap 基准级（用 UE 的 `log2(distance)+bias` 逻辑），所有 tap 使用这个基准的 UV 网格，避免每个 texel 重新按距离切级造成 LOD 接缝。
2. 对每个 tap：
   - 计算基准 UV + `(tap - 1)` texel 偏移；
   - 查该基准页表；若 `LODOffset>0`，按 UE 的回退逻辑取粗级页；
   - 保留该 tap 的实际 `VirtualShadowMapId`、`LODOffset`、虚拟地址与物理地址；
   - `texelFetch` 得到遮挡深度；
   - 每个 tap 用自己的 `SampleId` 和斜率偏置（或用基准深度范围统一后再比较，但不要直接混合原始深度）。
3. 每个 tap 先做遮挡判定得到 `O_i=[0,1]`，再按 `w3` 的 4×4 权重累加；如果 tap invalid，则去掉其权重，最后除以**有效 tap 的权重和**。全部 invalid 时返回 1.0。
4. 权重布局可直接用 `w4=[1-fx,1,1,fx]` × `w4=[1-fy,1,1,fy]` /9；如果采用 9 个中心样本而不是 UE 的 4×4 足迹，则它不是 UE `Manual3x3PCF` 的等价核，应明确标注为简化核。
5. 性能：精确 3x3 需要 16 个虚拟页查询（UE 的 4×4 足迹），比 UE 默认单点/SMRT 查询数量高；更合理的是先落 SMRT 或单点+斜率偏移，再以可配置质量级别加入 3x3。若要保留 4×4 的硬件 Gather 优化，必须先确认 2×2 quad 全部落在同一个物理页/同一个页表项；跨页的 quad 必须回退到逐 tap 路径。

### 6.7 `shBuffer` 数据通路建议

现状是“每灯槽 1-bit request + 1-bit occlusion”。建议把 **request 与最终 visibility 解耦**：

```text
request bits（页标记/投影阶段使用，可为每个像素/灯槽的位图）
    ↓
Projection 产生 float ShadowFactor
    ↓
最终 visibility 存储（按项目灯数选格式）
    ↓
Shading 只读取 ShadowFactor 并做一次乘法
```

推荐优先级：

1. **方向光单灯/少灯**：每灯存 16-bit linear UNORM（或按 UE 方向光契约，最终屏幕掩码用 sqrt 编码，中间仍保持线性）。这与 UE `PF_G16R16` 的语义最接近；如果 `shBuffer` 是每像素每灯槽的 SSBO，可采用 `R16_UNORM`/`uint16`。优势：SMRT 的 1/7 增量、3x3 权重和亚纹素抖动都能较平滑地保留。
2. **多灯紧凑场景**：每灯 8-bit linear（如 `R8_UNORM`/每 4 灯一个 `uint`）。量化步长 1/255，优于 UE OnePass 的 1/15；如果最终屏幕掩码需要暗部精度，可在最终写屏时按 UE 的 `sqrt`/`square` 编解码，但 shBuffer 内保持线性语义。
3. **要与 UE OnePass 完全对齐/每像素 32 灯**：4-bit/灯，按 DWORD 打包（每 DWORD 8 灯），`uint4` 存 32 灯；必须复刻 UE 的 `InitializePackedShadowMask()` 零初值、XOR/覆盖语义和打包前蓝噪声抖动。不要对方向光使用 4-bit 作为唯一高精度路径。
4. **旧几何射线后端兼容**：旧后端仍写 0/1，但通过同一个 `decodeVisibility` 接口写 0/max（8-bit: 0/255；16-bit: 0/65535；4-bit: 0/15）。消费者不因后端分支而改变语义；0 仍为完全遮挡、max 为完全可见、无效/未映射为 max。这样不需要为旧后端保留一套并行的 1-bit 解包路径。
5. **request bit 的处置**：不要把 request 和最终 factor 永久打包成同一紧凑字段。request 只在页标记/投影之前使用；把它保留为单独的 transient mask（或至少在投影完成后从 shBuffer 移除），可让最终 visibility 的 bit budget 全部用于连续值。UE 自身也是把页表/页请求与 `ShadowMaskBits` 分开的（页表见 `VirtualShadowMapPageAccessCommon`，最终 mask 见 `LightGridCommon`）。
6. **Dither 位置**：如果采用 4-bit/8-bit，把 dither 放在量化前，而不是让每个消费者各自 dither；UE 的 VSM OnePass 是在 `FilterVirtualShadowMapSampleResult` 中先抖动再 `PackShadowMask`（`VirtualShadowMapProjectionFilter.ush:18-26`，`VirtualShadowMapProjection.usf:847-848`）。若 Maho 采用 UE 风格的 4-bit `UnpackShadowMask(...,Dither)`，也只能选其中一条路径，不能前后都加。

### 6.8 Maho 的坐标/单位适配清单

- 世界位置与法线：全部用米制，Normal Bias 最小值 0.0002m；深度比较保持“0=完全遮挡，1=完全可见”。
- 若继续使用“有符号光轴米制、`occluder > receiver` = 遮挡”，则比较应写成：

```text
occluderDepth - slopeBias - rayStartBias > receiverDepth  // 对正向光轴深度
```

并在 0/空纹素处短路为可见。若 Maho 的正方向定义与 UE 的“深度越大越靠近光”相反，必须统一翻转比较号和 slope bias 的符号；不要同时改两处。
- 反向 Z 归一化深度可以考虑只用于输出/调试；页表、斜率和 Normal Bias 尽量保持米制绝对深度，避免 32 级 Clipmap 的逐级深度缩放误差。若使用逐级归一化，必须移植 UE 的 `(depth-Bias.z)/Scale` 和 `1<<offset` 斜率缩放（`VirtualShadowMapProjectionCommon.ush:235-240`、`291-294`）。
- 保留 `1e-6` 级别的最小遮挡距离（UE `VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE`，`VirtualShadowMapProjectionCommon.ush:13`、`299-321`），但对绝对米制深度要重新评估 1e-6 m 是否足够。
- 法线偏移使用 `distance` 而不是 `linear depth`，因为 UE 的 `GetDistanceToCameraFromViewVector` 在透视下是欧氏距离（`Common.ush:1502-1514`）；用线性深度会让边缘和中心偏置不一致。
- 阴影输出若要做屏幕空间阴影掩码，确认 `sqrt` 编码只发生一次；若 shBuffer 已经存了 sqrt，不要再 `EncodeLightAttenuation` 一次。

---

## 7. 最终建议

1. **不要把 `Manual3x3PCF` 当成 VSM 默认路径**：UE 5.6 方向光 VSM 的默认实现是页表 + 单点/7-ray SMRT + Normal Bias + Optimal Slope Bias + 蓝噪声，不是 3x3 空间 PCF。Maho V1 应先对齐这条真实管线，再决定是否把 3x3 作为可选质量层。
2. **先移植偏移与页回退，再移植滤波**：Normal Bias、Optimal Slope Bias、页表 LODOffset、整数页变换、无效页=lit 的契约，是跨页/跨级不炸的基础；缺了这些，3x3 只会在页边界产生比单点更严重的伪影。
3. **把手动 3x3 做成“VSM-aware 权重过滤”**：权重可复用 `w3=[1-f,1,1,f]/9`（4×4 源足迹），但每个 tap 必须独立查页表、独立比较、再按有效权重归一化；这不是 UE 源码中已有的 VSM 路径，应在 Maho 文档和代码注释中明确标注扩展来源与边界。
4. **输出优先 16-bit linear 或 8-bit linear**：方向光单独使用 16-bit 与 UE `PF_G16R16` 语义最接近；多灯用 8-bit linear 比 UE OnePass 的 4-bit 更利于连续 SMRT/PCF。若必须 32 灯 128b 打包，再采用 4-bit+dither，但应知道它只适合“质量/带宽”折中，不是方向光默认精度。
5. **先写一个跨页/跨级数值单测**：用 1×1 常量深度、页边界左右相邻、两个 clipmap 级的相同世界平面、空纹素 `depth==0`、无效页、掠射角平面六组输入，验证单点/SMRT/3x3 的输出与权重归一化，再把参数接到真实场景。这比先调 CVar 更能暴露“把物理页当连续纹理”“把无效 tap 当 0”“把 depth 混合后再比较”这三类根本错误。
