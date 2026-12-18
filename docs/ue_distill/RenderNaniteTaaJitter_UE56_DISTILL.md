# RenderNaniteTaaJitter_UE56_DISTILL

> 参考版本：UE 5.6。下列参考路径均从 `Engine/` 起算；本报告落盘于 `docs/ue_distill/RenderNaniteTaaJitter_UE56_DISTILL.md`。
>
> 范围：Nanite HW/SW 光栅、VisBuffer/延迟属性解码、两遍 HZB、主视图 VSM 屏幕空间投影、TAA/TSR 的 jitter、重投影、Velocity 与历史过滤。本文只记录源码事实与直接推论，未运行 UE，也未做设备实测。

## 0. 先纠正任务前提中的文件、默认配置与算法混用

| 任务表述 | 5.6 实际源码 |
|---|---|
| `TAAMain.usf` / `PostProcessTemporalAA.usf` | 不存在这两个文件名。主 TAA shader 是 `Engine/Shaders/Private/TemporalAA.usf`，C++ 是 `Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp`。TSR 在 `Engine/Shaders/Private/TemporalSuperResolution/*.usf/ush` 与 `Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp`。 |
| Jitter 在 `FViewMatrices` / `InitView` 中生成 Halton | `FViewMatrices::Init` 不生成 jitter。jitter 序列在渲染器 `Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp` 中生成，先 `SaveProjectionNoAAMatrix()`，再 `HackAddTemporalAAProjectionJitter()`。`FViewMatrices` 只负责保存和应用已经生成好的 jitter。 |
| TAA 默认做 Halton(2,3) 均匀像素抖动 | 基本正确，且默认路径如此：TSR 在视图构造时无条件把 `PrimaryScreenPercentageMethod` 设为 `TemporalUpscale`；TAA 在 `r.TemporalAA.Upsampling` 默认 1 时同样设为 `TemporalUpscale`（`Engine/Source/Runtime/Engine/Private/SceneView.cpp:1009–1017,318–326`）。两者都走 `Halton(i,2)−0.5 / Halton(i,3)−0.5`。只有 TAA 关闭 `r.TemporalAA.Upsampling=0` 且为透视时，才退到 Halton→Box-Muller 高斯。 |
| TAA default 主配置是 `TAA_PASS_CONFIG==0` 的 5 样本、min/max、±2 depth 邻域 | TAA 默认 `r.TemporalAA.Upsampling=1`，因此走 `MainUpsampling`（shader 配置 1/2），不是 Main：是 9 样本、`AA_CROSS=1`、`SAMPLE_DISTANCE` clamp。Main 的 5 样本、min/max、`AA_CROSS=2` 只在关闭时间上采样时使用（`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:1049–1053`，`Engine/Shaders/Private/TemporalAA.usf:133–173`）。 |
| TAA 默认 3×3 YCoCg 方差裁剪 | 5.6 有方差裁剪代码，但默认 TAA（MainUpsampling High）使用 `SAMPLE_DISTANCE`；关闭时间上采样的 Main 使用默认 `MIN_MAX`。两条默认路径都不是方差裁剪。 |
| 深度膨胀选 Velocity 是“Closest 3×3 Depth” | 默认 TAA（MainUpsampling）的 `AA_CROSS=1` 取 ±1 的四角深度；关闭时间上采样的 Main 取 ±2 的四角；TSR 才是 3×3 蝶形邻域选最接近深度并传播 Velocity。默认 TAA 也不是 3×3。 |

以上每条在后续章节给出精确行号。

## 1. Jitter 注入点与矩阵契约

### 1.1 像素偏移、序列与符号

- `r.TemporalAASamples` 默认 8：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:95–99`。只有 temporal accumulation 类 AA、存在 `TemporalViewState`、且 `bAllowTemporalJitter` 才注入 jitter：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5036–5041`。
- TAA 的 sample 数量由 `r.TemporalAASamples` 限制到 1..255；TSR 强制 8，然后把 8 提升到列表中的下一个素数 11（用于打散与帧号等 2 的幂信号的相干）：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5047–5090`。TSR 在 100% 输出时默认 jitter 周期因此是 11；TAA 默认周期是 8。若时间上采样且 `r.TemporalAAScaleSamples` 开启，还会按 `EffectivePrimaryResolutionFraction^-2` 扩样本数；随后只有 TSR 会再取素数，TAA 不取素数：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5060–5065,5075–5088`。
- 采样索引由 `TemporalViewState->TemporalAASampleIndex` 连续增加，达到 `TemporalAASamples` 或 `bCameraCut` 时回 0：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5096–5119`。`TemporalJitterPixels` 是 **per-view** 的，不是 per-pixel。
- Halton 的原始定义是 radical inverse：`Engine/Source/Runtime/Core/Public/Math/Halton.h:9–21`。
- 原始 Halton 的消费分支。先明确默认入口：TSR 在 `FSceneView` 构造时无条件设 `PrimaryScreenPercentageMethod = TemporalUpscale`；TAA 在 `r.TemporalAA.Upsampling` 默认 1 时也同样设为 `TemporalUpscale`：`Engine/Source/Runtime/Engine/Private/SceneView.cpp:318–326,1009–1017`。因此在默认的 TSR/TAA 主视图上，两个引擎都会进入第一个分支，jitter 就是均匀 Halton 抖动；只有把 `r.TemporalAA.Upsampling` 置 0 的 TAA 才会进入高斯分支。
  - `PrimaryScreenPercentageMethod == TemporalUpscale` 时（时间上采样，输入输出像素不一一对齐）：`SampleX = Halton(i+1,2) - 0.5`、`SampleY = Halton(i+1,3) - 0.5`，均匀落在 [-0.5,0.5)：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5124–5128`。
  - 关闭时间上采样的 TAA（`r.TemporalAA.Upsampling=0`），若 `View.IsPerspectiveProjection()`：以 `Halton(i+1,2/3)` 为两个均匀随机数做 Box-Muller，`Sigma = 0.47 * FilterSize`，`OutWindow=0.5`、`InWindow=exp(-0.5*(OutWindow/Sigma)^2)`，最终半径被窗口限制在 0.5，输出还是以像素中心为原点的二维高斯采样：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5200–5225`。`r.TemporalAAFilterSize` 默认 1.0：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:22–27`。
  - 关闭时间上采样的正交 TAA 没有任何分支给 `SampleX/SampleY` 赋值，保持 0：这是 `Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5120–5241` 完整分支结构的直接结果。TSR 不受此限制，因为它总是 `TemporalUpscale`。
- 像素偏移与投影注入的方向：
  - `TemporalJitterPixels` 的单位是**输入视图矩形像素**：后续投影矩阵使用的 NDC 偏移是 `Jndc = (SampleX*2/ViewRect.Width(), SampleY*-2/ViewRect.Height())`：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5240–5243`。
  - 透视投影把 `Jndc` 加到 `ProjectionMatrix` 的 `M[2][0]`、`M[2][1]`；正交投影加到 `M[3][0]`、`M[3][1]`：`Engine/Source/Runtime/Engine/Public/SceneView.h:592–610`。因为 `w=view.z`（透视）或 `w=1`（正交），最终 NDC 偏移在两种投影下都是 `+Jndc`。
  - `SampleX>0` 使 NDC x 增大，屏幕像素 x 向 +x 移动 `SampleX`；`SampleY>0` 使 NDC y 减少，屏幕像素 y 向 +y（向下）移动 `SampleY`。也就是说 `View.TemporalJitterPixels` 表示“从像素中心出发的像素位移”，不是“从像素左上角出发”。
  - 像素中心是 `x+0.5`：TAA compute 线程用 `(DispatchThreadId + 0.5)` 生成输出像素中心：`Engine/Shaders/Private/TemporalAA.usf:2334`；Nanite compute base pass 用 `PixelPos + 0.5`：`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:306–313`；VSM 用 `float2(PixelPos)+0.5`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:803`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:418`。jitter 是相对这个中心的附加偏移，不在投影环节再加一次 `+0.5`。
  - **Reverse-Z 不受 jitter 影响**：jitter 只改 x/y 行，不改 z 行。UE 的 clip z=1 是近平面、z=0 是无限远平面：`Engine/Source/Runtime/Engine/Public/SceneView.h:359–360`。本文所有深度比较仍按反向 Z 的 `max` 选最近解释。
- 时间上采样的 TAA 会在 C++ 侧把 `View.TemporalJitterPixels` 再乘 `InputViewSizeScale` 传进 shader：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:769`；这仍是 jitter 的单位缩放，不是第二次 jitter。
- **关键**：jitter 修改的是“几何在屏幕上的采样位置”，不是 TAA/TSR 的输出像素坐标。因此几何、深度、VisBuffer、HZB、VSM 反推都看同一个 jittered 矩阵；TAA/TSR 的固定输出网格与历史 UV 不带 jitter。

### 1.2 矩阵族与 NoAA 的保存

- 在注入前，渲染器把当前投影矩阵保存到 `ProjectionNoAAMatrix`：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:4993–4998`；`FViewMatrices` 中的 `ProjectionNoAAMatrix` 是“不要应用任何 AA jitter”的投影：`Engine/Source/Runtime/Engine/Public/SceneView.h:359–360`。
- 注入后，`ProjectionMatrix`（jittered）和 `InvProjectionMatrix` 一起更新，并重算派生矩阵：`Engine/Source/Runtime/Engine/Public/SceneView.h:749–760`。`GetProjectionMatrix()` 返回 jittered 结果，`GetProjectionNoAAMatrix()` 返回保存的无 jitter 投影：`Engine/Source/Runtime/Engine/Public/SceneView.h:428–436`。
- 各 uniform 的精确定义（见 `Engine/Source/Runtime/Engine/Private/SceneView.cpp:2661–2687`）：
  - `TranslatedWorldToClip` = 当前 `ViewMatrices.GetTranslatedViewProjectionMatrix()`，**含当前 jitter**。
  - `ViewToClip` = 当前 relative view→clip，**含当前 jitter**。
  - `ViewToClipNoAA` = 当前 `ProjectionNoAAMatrix`，**无 jitter，但只是 view→clip，不是 translated-world**。
  - `PrevTranslatedWorldToClip` / `PrevViewToClip` = 上一帧的 translated/projection，**含上一帧 jitter**。
- uniform 表中存在 `ViewToClipNoAA`，但没有 `TranslatedWorldToClipNoAA`，也没有 `PrevViewToClipNoAA`：`Engine/Source/Runtime/Engine/Public/SceneView.h:844–878,852,876`。若某个消费者需要“上一帧的无 jitter 世界→clip”，只能像 UE 那样从 `GetProjectionNoAAMatrix()` 和 translated view 重建，不能假设有现成 uniform。
- `ClipToPrevClip` 与 `ClipToPrevClipWithAA` 的区别是理解 TAA/TSR 的核心：
  - `ClipToPrevClip`：`Inv(current NoAA projection) * current view` 再乘 `prev view * prev NoAA projection`，**两端都不含 AA jitter**：`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2764–2767`。
  - `ClipToPrevClipWithAA`：两端都改用当前/上一帧的 jittered projection：`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2771–2775`。
  - 因此 `ClipToPrevClip` 是“固定输出像素网格”的相机运动映射，`ClipToPrevClipWithAA` 是“带上一帧/当前帧采样偏移”的映射。VSM 半透明历史特意使用后者并注明前者“doesn't contain AA offsets”：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:564–565`。
- `TemporalAAJitter` uniform 是当前/上一帧 jitter 的 NDC 值：`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2782–2784`；`TemporalAAJitter.xy` 是当前帧，`.zw` 是上一帧。Velocity 计算直接减它：`Engine/Shaders/Private/VelocityCommon.ush:9–21`。

### 1.3 上一帧的矩阵是“带上一帧 jitter”的矩阵

- 每帧在 jitter 注入之后才构造 `NewPrevViewInfo`，并把 `View.ViewMatrices`（带本帧 jitter）存进去：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5247–5250`。正常移动帧从 `ViewState->PrevFrameViewInfo` 取上一帧的值：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5315–5328`。
- 其直接后果：
  - `NaniteView.PrevTranslatedWorldToClip`、`NaniteView.PrevViewToClip` 是上一帧 jittered 矩阵。
  - `TemporalAAJitter.zw` 是上一帧 jitter。
  - `Velocity` 在上一帧投影时必须用上一帧 jitter，再在 NDC 里减掉它。
- 切镜头、首帧、时间重置、大幅相机移动、显式重置时，`bResetCamera` 成立，`PrevViewInfo` 会被当前帧替代并置 `bPrevTransformsReset`：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5265–5269,5315–5329`。这类帧不能当成连续运动帧使用；TAA/TSR 自身也会在 `bCameraCut` 时清历史（见第 5 节）。

### 1.4 矩阵消费者速查

| 消费者 | 使用的矩阵/坐标 | 是否含 jitter |
|---|---|---|
| Nanite HW/SW 顶点光栅 | `NaniteView.TranslatedWorldToClip` | 是（本帧） |
| Nanite 属性解码/屏幕导数 | 像素中心 NDC + jittered 三角形 `PointClip` | 几何是；像素中心否 |
| Nanite / 普通 BasePass 深度、Vel、GBuffer | 当前 jittered view/projection | 是（本帧） |
| 当前 HZB 遮挡测试 | `NaniteView.TranslatedWorldToClip` / `ViewToClip` | 是（本帧） |
| 上一帧 HZB 遮挡测试 | `PrevTranslatedWorldToClip` / `PrevViewToClip` + 上一帧 HZB 测试矩形 | 是（上一帧） |
| VSM 主视图屏幕投影/页标记 | `View.SVPositionToTranslatedWorld`（来自 jittered InvVP） | 是（本帧） |
| 主视图 TAA/TSR 相机重投影 | `View.ClipToPrevClip` | 否（NoAA 两端） |
| TAA/TSR 历史采样 UV | 输出像素网格/`ScreenPos`，无 jitter | 否 |
| Velocity 生成（Nanite/普通） | 当前+上一帧 jittered clip，再在 NDC 减 `TemporalAAJitter` | 输入是；输出 velocity 否 |
| TAA 当前帧输入滤波权重 | `SampleOffsets - TemporalJitterPixels` | 以 jitter 对齐 |
| TAAU/TSR 输入像素选择 | `ViewportUV*InputSize + jitter` | 是；用于输入采样 |

## 2. Nanite 光栅、VisBuffer 与 Jitter

### 2.1 HW/SW 光栅都直接用含 jitter 的矩阵

- 主视图的 Nanite packed view 直接取当前/上一帧的 `GetTranslatedViewProjectionMatrix()`、`GetProjectionMatrix()`：`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShared.cpp:137–155`。`FPackedView` 的字段包括 `TranslatedWorldToClip`、`ViewToClip`、`PrevTranslatedWorldToClip`、`PrevViewToClip`（`Engine/Shaders/Private/Nanite/NaniteDataDecode.ush:171–180`、`Engine/Shaders/Private/Nanite/NanitePackedNaniteView.ush:8–17`）。Nanite shader 侧 `ResolveView(FNaniteView)` 原样复制这些矩阵：`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:111–129`。
- **SW**：`CreateRaster` 建立视口映射 `Raster.ViewportScale = float2(0.5,-0.5)*ViewSize`、`Raster.ViewportBias = 0.5*ViewSize + ViewRect`，再乘 `NANITE_SUBPIXEL_SAMPLES` 并加 0.5：`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:207–257`。`NANITE_SUBPIXEL_BITS=8`，所以 1 像素分为 256 个子像素：`Engine/Shaders/Shared/NaniteDefinitions.h:5–8`。顶点先算 `PointClip = mul(PointTranslatedWorld, NaniteView.TranslatedWorldToClip)`，再 `CalculateSubpixelCoordinates` 做 `floor(subpixel*256+0.5)/256`：`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:725–751`，`Engine/Shaders/Private/Nanite/NaniteRasterizationCommon.ush:54–58`。因此 SW 的亚像素覆盖判定量是在 jittered 投影之后再做 1/256 像素量化；+0.5 是 0.5/256 像素的拍整偏置，不是 TAA 的像素中心 +0.5。
- **HW**：`CommonRasterizerVS` 同样 `mul(..., NaniteView.TranslatedWorldToClip)`：`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:2050–2079`；之后用 `ClipSpaceScaleOffset` 映射到 raster context（`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:2089–2094`，packed 值在 `Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShared.cpp:165–167`），最终 `Out.Position = PointClip`：`Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:2130`。HW 走硬件光栅，不使用 256 定点；jitter 已经在其 clip 坐标里。
- 所以 HW 与 SW 都不需要额外的 jitter uniform；“是否包含 jitter”完全由 `TranslatedWorldToClip` 决定。给 Nanite 一套 jittered view、再给 TAA 一套 noAA 矩阵，二者必须来自同一个 `View.ViewMatrices` 快照，否则会出现半像素级错位。

### 2.2 VisBuffer 延迟解码：像素中心无 jitter，三角形有 jitter

- Nanite 不把完整顶点属性写进 VisBuffer；VisBuffer 记录深度/可见簇/三角形，属性在着色 pass 重新取。`FetchNaniteMaterialPixelParameters` 先按屏幕像素从 VisBuffer 解出深度、簇、三角形，再重建三角形并重算 barycentrics：`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:870–950`。
- 精确公式：
  - `SvPosition.xy` 是当前像素中心（HLSL `SV_Position` 或在 compute 路径中的 `PixelPos+0.5`）。
  - `PixelClip = (SvPosition.xy - ViewRect.xy) * ViewSizeInv.zw * (2,-2) + (-1,1)`：这是**无 jitter** 的像素中心 NDC，`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:923`。
  - 三角形的 `PointClip0/1/2` 来自 `NaniteView.TranslatedWorldToClip`：**含当前 jitter**，通过 `Tri.Verts[*].PointClip` 传入：`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:949`；顶点生成见 `Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:521–535`。
  - `CalculateTriangleBarycentrics(PixelClip, PointClip0/1/2, ViewSizeInv)` 以像素中心 NDC 对 jittered 三角形求重心：`Engine/Shaders/Private/Barycentrics.ush:29–82`。
- **不要在属性解码里再减 jitter**：jitter 已经体现在三角形 clip 坐标中；像素中心本身是固定的 NDC 采样点。如果把 `PixelClip` 再减一次 jitter，等于在错误的亚像素位置计算 barycentric。
- 屏幕导数：
  - `CalculateTriangleBarycentrics` 的两条边函数差 `C_dx = Pos201Y - Pos120Y`、`C_dy = Pos120X - Pos201X` 来自 NDC 顶点差；jitter 是每个顶点的相同 NDC 平移，在差里抵消。其导数最后只乘 `2*ViewInvSize.x`、`-2*ViewInvSize.y`：`Engine/Shaders/Private/Barycentrics.ush:29–82`。
  - SW 的可编程路径同样由 `Engine/Shaders/Private/Nanite/NaniteRasterizer.ush:121–122` 计算 `Barycentrics_dx/dy`，再由 `Engine/Shaders/Private/Nanite/NaniteRasterizationCommon.ush:70–97` 使用；`Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush` 的 `Lerp` 以 TDual 同时传播 value/dx/dy：`Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush:724–771`。
  - 因此“导数被 jitter 平移”不成立；jitter 只改变求值点（像素中心对应的世界表面点），不改变屏幕导数的幅度。真正会制造导数错位的是把 jittered NDC 与 unjittered 像素中心混用，或者 jitter 后没有按 ViewRect 换算回像素单位。
  - 另一条 HW 可编程/Masked/PDO 路径会在 `Engine/Shaders/Private/Nanite/NaniteRasterizer.usf:2817–2830` 用 `ddx/ddy(In.TexCoords)`；这同样是对 jittered 三角形的插值求导，和上面的解析路径不是同一路径，但结论一致。Nanite 的 deferred base pass 用 compute 2×2 quad 保证 ddx/ddy 有效：`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:180–183`，并显式在注释中提醒 WorkGraph/VRS 边缘像素的导数可能不正确：`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:314–316`。这不是 jitter 问题，不应通过“补偿 jitter”修。
- Nanite base pass 的实际像素中心：compute 路径的 `SVPositionXY = PixelPos + ... + 0.5`：`Engine/Shaders/Private/ComputeShaderOutputCommon.ush:306–313`；材质参数从 `GetMaterialPixelParameters(Interpolants, In.SvPosition)` 进入：`Engine/Shaders/Private/BasePassPixelShader.usf:847`，Nanite 分支再使用已重建的 `WorldPosition_CamRelative`、`ScreenPosition`：`Engine/Shaders/Private/BasePassPixelShader.usf:876–880`。Nanite 自己的 `GetMaterialPixelParameters(NaniteView, ...)` 从 VisBuffer 读取并用同一套 jittered 矩阵重建：`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:983–1000`。
- `Engine/Shaders/Private/Nanite/NaniteVisualize.usf` 也遵循同一规则：`SvPosition = PixelPos+0.5`，`PointClip` 用 jittered `TranslatedWorldToClip`，`PixelClip` 由像素中心生成：`Engine/Shaders/Private/Nanite/NaniteVisualize.usf:216,370–374`。不要把 debug 可视化当成“无 jitter 视图”使用。

### 2.3 深度反推与 Nanite Velocity：这里必须用 jittered InvViewProj

- 深度值是 raster 出来的 device Z，写入 GBuffer/场景深度时常为 `asfloat(DepthInt)`：`Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:50–60,137`；`Engine/Shaders/Private/Nanite/NaniteDepthExport.usf:206` 也写出场景深度。device Z 的 z 行不含 jitter，x/y 行才含。
- 由像素坐标和深度反推世界位置时，UE 使用 `View.SVPositionToTranslatedWorld`。这个矩阵包含 jittered `InvTranslatedViewProjectionMatrix`：`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2574–2580`。`View.ScreenToTranslatedWorld` 也同样由 jittered InvVP 组成：`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2748–2751`。
- Nanite 的静态 Velocity 路径：
  - `ScreenPos = SvPositionToScreenPosition(SvPosition)`：来自像素中心，是无 jitter 的 NDC。
  - `WorldPos = SvPositionToWorld(SvPosition)`：用 jittered InvVP 还原出当前像素中心实际对应的世界点。
  - `ScreenPosPrev = mul(PrevWorldPos, NaniteView.PrevTranslatedWorldToClip)`：用上一帧 jittered 投影。
  - `Velocity = Calculate3DVelocity(ScreenPos, ScreenPosPrev)`：`Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:525–531`。
  - `Calculate3DVelocity` 在 NDC 上分别减当前/上一帧的 `TemporalAAJitter.xy/.zw`：`Engine/Shaders/Private/VelocityCommon.ush:9–21`。
  - 因此 velocity 是“去掉了帧间 jitter 的屏幕运动向量”，但世界点重建必须使用 jittered 逆矩阵；这正是“jittered 重建 + 去 jitter velocity”的组合。
- 动态/蒙皮路径使用当前 `TranslatedWorldToClip` 求三角形 barycentric，再用上一帧 `PrevTranslatedWorldToClip` 投影；WPO 的 `PrevPointPostDeform` 也使用上一帧的 WPO：`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:463–535,699`。所有最终都进入同一个 `Calculate3DVelocity`。
- WPO 簇的 Velocity 特例：深度/可见性出口对 WPO 簇不写 Velocity，因为必须由 base pass 重算：`Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:121–134`；base pass 的 Nanite 分支用 `MaterialParameters.ScreenPosition` 和 `PrevScreenPosition` 调 `Calculate3DVelocity`：`Engine/Shaders/Private/BasePassPixelShader.usf:1142–1146`。只依赖 depth-pass velocity 会漏掉 WPO 运动，TAA/TSR 会拖影。
- `Engine/Shaders/Private/Nanite/NaniteDepthExport.usf:180` 也在 depth export 路径调用同一 Velocity 函数；`Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:134` 在 GBuffer 出口调用。两路输入都是 `SvPosition` 和 depth，和 TAA/TSR 使用同一 velocity 编码。
- 只有当 primitive 带 `OUTPUT_VELOCITY` 且不是 WPO 时，depth-pass 才输出非零 velocity：`Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:393`。否则 TAA 的相机重投影仍由 `ClipToPrevClip` 提供，但动态物体没有 velocity。

### 2.4 建议的执行顺序（Nanite 侧）

1. 渲染器在 jitter 前保存 `ProjectionNoAAMatrix`。
2. 每帧只生成一次 `TemporalJitterPixels`，由 `HackAddTemporalAAProjectionJitter` 同时改当前投影。
3. 用该 `ViewMatrices` 生成当前 packed view；用上一帧快照生成 prev 矩阵。
4. Nanite HW/SW、深度、VisBuffer、material base pass、HZB 都用当前 packed view。
5. Velocity 用 jittered 世界重建 + prev jittered 投影，最后由 `Calculate3DVelocity` 去掉两帧 jitter。
6. 不要给 Nanite 单独再传一个 “jitter offset”；那会和投影矩阵里的 jitter 重复。

## 3. HZB 与两遍遮挡

### 3.1 NaNite 的两遍分别测哪一帧

- 主 pass 的 **HZB 遮挡测试**用上一帧 HZB；当前帧先做“主”剔除、光栅、VisBuffer 写入。随后（`bTwoPassOcclusion` 时）用当前 SceneDepth 和本次 Nanite 主 pass 的深度重建当前 HZB，再对被上一帧判为遮挡的簇做 post pass：`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp:6444–6454,6457–6519`。
- 主 pass 用 `View.PrevViewInfo.NaniteHZB/HZB` 作为上一帧 HZB：`Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp:1397`。上一帧 HZB 无效或 `r.Nanite.CullingTwoPass` 关闭时直接禁用双遍：`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp:3821–3825`。
- post pass 的“当前 HZB”来自 `SceneTextures.SceneDepthTexture` 和 `RasterContext.VisBuffer64`，由 `BuildHZBFurthest` 构建：`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp:6474–6493`。它是当前帧的深度，因此天然是当前 jitter 的。

### 3.2 遮挡测试用哪套矩阵

- 当前帧剔除：`Frustum()` 用 `NaniteView.TranslatedWorldToClip` 和 `NaniteView.ViewToClip`：`Engine/Shaders/Private/Nanite/NaniteCullingCommon.ush:371–376`。
- 上一帧 HZB 测试：`HZB()` 用 `PrevLocalToTranslatedWorld`、`NaniteView.PrevTranslatedWorldToClip`、`NaniteView.PrevViewToClip`；`bPrevIsOrtho` 也由 `PrevViewToClip` 判断：`Engine/Shaders/Private/Nanite/NaniteCullingCommon.ush:451–470`。
- post pass 当前 HZB 测试：用当前 `Rect`（来自当前 `Frustum()` 的 `FrustumCull`）与 `NaniteView.TranslatedWorldToClip`/`ViewToClip`：`Engine/Shaders/Private/Nanite/NaniteCullingCommon.ush:475–487`。
- HZB 本身只是深度纹理，构建函数不接投影矩阵；涉及矩阵的部分只有“把包围盒投到哪些屏幕像素”。所以：

> **上一帧 HZB 的屏幕矩形必须用上一帧 jittered 矩阵；当前 HZB 的屏幕矩形必须用当前 jittered 矩阵。两遍都不应改用 NoAA 矩阵。**

- HZB 测试矩形不是直接取当前 `ViewRect`：`CreatePackedViewFromViewInfo` 的 `HZBTestViewRect` 默认是 `View.PrevViewInfo.ViewRect`：`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShared.cpp:264–268`；`FDeferredShadingSceneRenderer::RenderNanite` 对单视图显式传 `FIntRect(0,0,PrevViewRect.Width(),PrevViewRect.Height())`：`Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp:1286–1297`。`Engine/Source/Runtime/Renderer/Private/ViewData.cpp:91` 也把 prev HZB 测试矩形设为 0 基的上一帧尺寸。动态分辨率、左右分屏或 `ViewRect.Min` 变化时，直接用当前 `ViewRect` 会让上一帧 HZB 的矩形错位。
- HZB 的屏幕矩形构造只保留像素中心覆盖的部分：`GetScreenRect` 在 `RectUV*ViewSize + ViewRect + float4(0.5,0.5,-0.5,-0.5)` 后取整，并强制规定 `zw >= xy`：`Engine/Shaders/Private/Nanite/NaniteHZBCull.ush:71–95`。它没有额外的 1 像素膨胀；投影矩阵错一个亚像素都会改变像素中心是否落在包围盒内。
- 实例层级剔除和簇剔除都复用同一套逻辑：`Engine/Shaders/Private/Nanite/NaniteInstanceCulling.usf:432`、`Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:457`、`Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:773`。因此 HZB 矩阵错误会同时影响实例级和簇级，不是只在某一层出错。

### 3.3 为什么 NoAA 会误剔除

- HZB 里的深度来自当前/上一帧实际 raster 的深度，带有该帧的亚像素 jitter。用 NoAA 投出的屏幕矩形相对真实覆盖最多偏移 ±0.5 像素（均匀 jitter；高斯路径同样在该范围内）；`GetScreenRect` 又以像素中心为准，所以包围盒可能少掉边缘的一列/一行像素，或者把本不该覆盖的像素算进去。
- 对上一帧 HZB，如果用了 NoAA 而 HZB 来自上一帧 jittered 深度，上一帧深度同样有偏移；两个偏移叠加，最坏接近 1 像素的错位。在遮挡边界、薄几何、移动相机、动态分辨率下会表现为边缘闪、局部过绘或错误的遮挡判定。所有“上一帧 HZB 用 NoAA”的捷径都与 `HZBTestViewRect` 的坐标域不一致。
- `PrevViewInfo` 的矩阵是上一帧 jitter 后的值（第 1.3 节），不是上一帧的 NoAA 值；这提供了直接的源码依据：上一帧 HZB 的预测也必须使用上一帧 jitter。
- 例外与边界：切镜头/大移动/显式重置时 `PrevViewInfo` 被当前替换（`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5265–5269,5315–5329`），此时不能把替换后的 prev 当作旧的 HZB 投影；`PrevHZB==nullptr` 时双遍整体关闭（`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp:3821–3825`）。这属于历史有效性边界，不是 jitter 补偿问题。

## 4. VSM 屏幕空间投影与深度重建

### 4.1 主视图 VSM 投影用 jittered 逆矩阵

- 主视图 VSM 投影 shader 从主视图 SceneDepth 读取 `DeviceZ`，构造 `SvPosition = float4(float2(PixelPos)+0.5, DeviceZ, 1)`，再 `SvPositionToTranslatedWorld(SvPosition)`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:789–804`。
- `SvPositionToTranslatedWorld` 使用 `View.SVPositionToTranslatedWorld`，而该矩阵由 jittered `InvTranslatedViewProjectionMatrix` 构成：`Engine/Shaders/Private/Common.ush:1515–1524`，`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2574–2580`。因此 VSM 阴影投影反推世界坐标时，必须让递进当前的 jittered 逆矩阵与 Nanite 深度/SceneDepth 的 jitter 匹配；改用 `ClipToPrevClip` 或 NoAA 投影会把阴影查找点横向推走约 0.5 像素。
- VSM 的页标记也使用同一规则：`InitPositionData` 用 `float2(PixelPos)+0.5` 并调 `SvPositionToTranslatedWorld`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:418–419`；VSM 合成从 mask bits 解码时也用 `SvPositionToTranslatedWorld`：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionComposite.usf:52–54`。
- 结论：**凡是“深度来自 jittered 主视图、要反推世界坐标去查阴影”的路径，必须用 jittered InvViewProj（通常是 `View.SVPositionToTranslatedWorld` / `ScreenToTranslatedWorld`）。**

### 4.2 VSM 半透明历史的特殊反例

- VSM 半透明前层深度的上一帧重投影特意用 `View.ClipToPrevClipWithAA`，源码注释明确写 `ClipToPrevClip` “doesn't contain AA offsets”：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:558–566`。它的输入是 `SvPositionToScreenPosition`（无 jitter 的像素中心 NDC）加 depth，目的正是把当前屏幕坐标映射到带 AA 偏移的上一帧历史。
- 这只说明 `ClipToPrevClipWithAA` 有专门用途，不代表 TAA/TSR 要用它。TAA/TSR 的历史是固定像素网格，必须用 `ClipToPrevClip`；VSM 半透明历史是带 AA 偏移的屏幕历史，二者不能互抄。

## 5. TAA/TSR：重投影、Velocity 与防鬼影数学

### 5.1 TAA 的相机重投影（静态场景 + 运动相机）

- 主 TAA 关键路径：
  - `PosN.xy = ScreenPos`，来自输出像素中心；`PosN.z = SceneDepth`：`Engine/Shaders/Private/TemporalAA.usf:2027–2030`。
  - `ThisClip = (PosN.xy, PosN.z, 1)`，`PrevClip = mul(ThisClip, View.ClipToPrevClip)`，`PrevScreen = PrevClip.xy/PrevClip.w`，`BackN = PosN.xy - PrevScreen`：`Engine/Shaders/Private/TemporalAA.usf:2089–2093`。
  - `HistoryScreenPosition = ScreenPos - BackN`：`Engine/Shaders/Private/TemporalAA.usf:2117`。
- 这里 **`ScreenPos` 是固定输出像素中心的 NDC，没有任何 jitter 项**；`ClipToPrevClip` 在 `Engine/Source/Runtime/Engine/Private/SceneView.cpp:2764–2767` 由两端 NoAA 矩阵组成。由第 1.2 节可知：
  - 仅靠深度反推相机运动时，不要把当前像素 uv 再减去 `TemporalAAJitter`；否则等于从本来已经无 jitter 的 `ScreenPos` 里减掉一个投影偏移，反而制造每帧约半像素的漂移。UE 的答案是直接用 `ClipToPrevClip`。
  - 如果你改用 `ClipToPrevClipWithAA`（两端 jittered），就必须让输入的 clip 也带对应的 jitter；`ClipToPrevClipWithAA` 不是 TAA/TSR 的相机重投影路径，TAA/TSR 也用不到它。
- Velocity 是另一条路径：`GBufferVelocityTexture` 的有效像素用 `DecodeVelocityFromTexture(EncodedVelocity).xy` 覆盖 `BackN`：`Engine/Shaders/Private/TemporalAA.usf:2096–2108`。Velocity 的生成已经由 `Calculate3DVelocity` 减去当前/上一帧 jitter（`Engine/Shaders/Private/VelocityCommon.ush:11–12`）。TAA 不再对 velocity 减 jitter；对 velocity 再减一次会产生同向偏移。
- 相机运动分支的 depth 会从邻域选取更近深度（见 5.2），但 `PosN.xy` 仍保持当前像素中心；只有 `PosN.z` 和 velocity 采样位置被邻域深度替换。不要因为 `PosN.z` 选了邻居，就把 `PosN.xy` 也换成邻居 UV。

### 5.2 TAA 的深度膨胀、邻域裁剪与历史

- 先区分两条 TAA 路径。5.6 默认走第一条（`MainUpsampling`），不是 `TAA_PASS_CONFIG==0` 的 Main：
  - **默认 MainUpsampling（`TAA_PASS_CONFIG` 1/2）**：`r.TemporalAA.Upsampling` 默认 1 使 `FSceneView` 设 `PrimaryScreenPercentageMethod=TemporalUpscale`（`Engine/Source/Runtime/Engine/Private/SceneView.cpp:318–326,1009–1017`）；`AddGen4MainTemporalAAPasses` 因此选 `ETAAPassConfig::MainUpsampling`（`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:1049–1053`）。shader 配置为 `AA_BICUBIC=1`、`AA_CROSS=1`、`AA_DYNAMIC=1`、`AA_TONE=1`、`AA_YCOCG=1`、`AA_UPSAMPLE=1`、`AA_UPSAMPLE_ADAPTIVE_FILTERING=1`（`Engine/Shaders/Private/TemporalAA.usf:133–151`）；默认 High 质量再设 `AA_HISTORY_CLAMPING_BOX=SAMPLE_DISTANCE`、`AA_FILTERED=1`、`AA_DYNAMIC_ANTIGHOST=1`、`AA_SAMPLES=9`（`Engine/Shaders/Private/TemporalAA.usf:168–173`）；`r.TemporalAA.Quality` 默认 2（High）：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:46–53`。
  - **关闭时间上采样的 Main（`TAA_PASS_CONFIG==0`，`r.TemporalAA.Upsampling=0`）**：`AA_BICUBIC=1`、`AA_CROSS=2`、`AA_DYNAMIC=1`、`AA_TONE=1`、`AA_YCOCG=1`（`Engine/Shaders/Private/TemporalAA.usf:67–81`）；High 再开 `AA_FILTERED=1`、`AA_DYNAMIC_ANTIGHOST=1`（`:88–93`）；`AA_SAMPLES` 默认 5、`AA_CLIP` 默认 0、`AA_HISTORY_CLAMPING_BOX` 默认 `MIN_MAX`（`:259–269,332–334`）。该路径的 jitter 是 Halton→Box-Muller 高斯（见 1.1）。
- **深度膨胀（Depth Dilation）**：默认 `MainUpsampling` 的 `AA_CROSS=1` 取像素四角 (±1,±1) 深度；只有关闭时间上采样的 Main 是 ±2。两种路径都按反向 Z 取最大 device Z（最近深度），若比中心更近，就令 `VelocityOffset` 指向该像素并在 `PosN.z` 使用它：`Engine/Shaders/Private/TemporalAA.usf:2036–2075`。这是四个角而不是 3×3；3×3 最近深度与 3×3 velocity 是 TSR 的做法（见 5.3）。
- **当前帧输入滤波**：
  - 默认 `MainUpsampling` 在 shader 侧用 `PPCo = ViewportUV*InputViewSize + TemporalJitterPixels`、`dKO = PPCo - (floor(PPCo)+0.5)`，以 `ComputeSampleWeigth` 对 `dPP` 计算 3×3/9 样本的空间权重：`Engine/Shaders/Private/TemporalAA.usf:1549–1612`、`Engine/Shaders/Private/TemporalAA.usf:1462–1487`。jitter 通过 `PPCo` 进入，滤波核被平移到实际的 jittered 采样位置。
  - 关闭时间上采样的 Main 走 C++ 侧 `PixelOffset = SampleOffsets - TemporalJitterPixels` 计算的 3×3 高斯权重（`r.TemporalAACatmullRom=0` 默认）：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:407–457`，`r.TemporalAACatmullRom` 默认 0：同文件 `28–33`；Main High 的 `AA_SAMPLES=5` 用 plus 模板并取 `PlusWeights`：`Engine/Shaders/Private/TemporalAA.usf:1559–1612`。
  - 两条路径都把 jitter 放入滤波核/输入坐标，而不是输出像素坐标；这是“避免把 jitter 当成输出位移”的关键之一。`r.TemporalAACatmullRom` 只控制当前帧滤波核；**历史采样的 Catmull-Rom 是另一回事**，由 `AA_BICUBIC` 控制。
- **历史采样**：
  - 两条 TAA 路径的 `AA_BICUBIC` 都是 1，用 `GetBicubic2DCatmullRomSamples` 做 5 个 bilinear tap 的 Catmull-Rom 近似：`Engine/Shaders/Private/TemporalAA.usf:1840–1856`，`Engine/Shaders/Private/TextureSampling.ush:128–188`（`BICUBIC_CATMULL_ROM_SAMPLES=5`）。在静态相机且 history 与当前像素整数对齐时，Catmull-Rom 退化为中心 tap，不会因重采样导致额外模糊。
  - `SampleHistory` 对 history 的采样没有 jitter 项，只使用 `HistoryScreenPosition`：`Engine/Shaders/Private/TemporalAA.usf:1834–1905`。C++ 的 `ScreenPosToHistoryBufferUV` 也只由 viewport/history 尺寸构造：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:808–828`。
- **邻域裁剪（variance vs min/max / sample-distance）**：
  - 源码有 `HISTORY_CLAMPING_BOX_VARIANCE` 分支：在转换后的 YCoCg 上对 `AA_SAMPLES` 个样点（Main 5，MainUpsampling High 9）计算 `m1`、`m2`，`StdDev=sqrt(|m2-m1^2|)`，`Min=m1-1.25*StdDev`、`Max=m1+1.25*StdDev`，然后和当前 filtered 值取 min/max 扩展：`Engine/Shaders/Private/TemporalAA.usf:1714–1742`。YCoCg 变换位于 `Engine/Shaders/Private/TemporalAA.usf:597–613,867–880`。
  - **默认 MainUpsampling High 不是方差裁剪也不是 min/max**，而是 `HISTORY_CLAMPING_BOX_SAMPLE_DISTANCE` + 9 个样点：`Engine/Shaders/Private/TemporalAA.usf:170–173,1559`。它只把距当前输出像素一定距离内的邻居纳入 min/max，用于减少上采样时的块状伪影。
  - 关闭时间上采样的 Main 才走默认 `MIN_MAX`，Main High 实际使用中心+上下左右 5 个邻居：`Engine/Shaders/Private/TemporalAA.usf:332–334,1782–1817`。`AA_CLIP` 默认 0，所以 `ClampHistory` 执行逐通道 clamp，而不是颜色 AABB 相交：`Engine/Shaders/Private/TemporalAA.usf:269,1933–1969`。
  - 结论：**5.6 的两条 TAA 路径都不是“YCoCg 3×3 方差裁剪”。** 默认 MainUpsampling 是 sample-distance，Main 是 min/max。若要按任务中的方差裁剪落地，必须把它作为显式可选配置，而不是对默认行为的描述。
- **Karis HDR 权重**：
  - TAA 的 `HdrWeight4 = 1 / (Luma4(Color) * Exposure + 4)`、`HdrWeightY = 1 / (Color * Exposure + 4)`：`Engine/Shaders/Private/TemporalAA.usf:624–635`。它用于当前帧输入滤波的逐样本权重（`Engine/Shaders/Private/TemporalAA.usf:1621–1644`）以及最终 history/current 加权（`Engine/Shaders/Private/TemporalAA.usf:2286–2292`、`WeightedLerpFactors` 在 `:684–693`）。
  - 它等价于 Karis 的可逆亮度权重：高亮样本不会因为绝对亮度大而压过正常样本；这是防 firefly/高亮闪烁的设计。TAA 本身不用 reversible tonemap，YCoCg 只是颜色基变换；TSR 才有可逆的 GCS（见 5.3）。
- **动态防鬼影**：
  - `AA_DYNAMIC_ANTIGHOST=1` 在五邻域读取 velocity 的有效位；若当前位置不是 dynamic 但 history alpha 标记为 dynamic，则 `IgnoreHistory=true`：`Engine/Shaders/Private/TemporalAA.usf:2147–2166`。历史 alpha 在最终输出按 `Dynamic4` 写入：`Engine/Shaders/Private/TemporalAA.usf:2306–2312`。
  - 这是与 Nanite velocity 的接口：Nanite 必须为需要支持运动的 primitive 写 velocity（包括 WPO 的 base pass 补偿），否则动态防鬼影会把历史带进静态像素，或动态像素没有正确的 `BackN`。
- **最终混合**：
  - `BlendFinal = FilteredTemporalWeight * CurrentFrameWeight`；默认 `CurrentFrameWeight=0.04`：`Engine/Shaders/Private/TemporalAA.usf:2227–2231`，C++ 参数赋值 `Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:731`，默认值 `:40–44`。
  - 随速度做 `BlendFinal = lerp(BlendFinal, 0.2, saturate(Velocity/40))`：`Engine/Shaders/Private/TemporalAA.usf:2233`；再保证非零最小更新 `max(..., saturate(0.01*LumaHistory/|LumaFiltered-LumaHistory|))`：`:2246`；responsive 像素强制 1/4：`:2254`；camera cut 时 `BlendFinal=1` 并忽略历史：`:2268–2277`。
  - 关闭时间上采样的 Main 中 `FilteredTemporalWeight=1`（结构默认，`Engine/Shaders/Private/TemporalAA.usf:844`），所以 Main 在 100% 输出下静态帧的当前帧权重就是 0.04。**默认 MainUpsampling** 中该因子由 `FilteredTemporalWeight = ComputePixelWeigth(IntermediaryResult, dKO)` 产生（`Engine/Shaders/Private/TemporalAA.usf:1687`，函数在 `:1491–1525`）；因此有效当前权重是 0.04 乘以与 jitter/上采样相关的像素权重，不再是一个与 jitter 无关的常数。
- **TSR 与 TAA 的差异**：
  - `r.TSR.History.SampleCount` 默认 16（最小 8，最大 32），含义是每个输出像素历史最多累积的样本数：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:43–51`。`HistoryHisteresis = 1/HistorySampleCount`，上采样时再按 `MaxHistorySampleCount / OutputToHistoryResolutionFractionSquare` 改变有效样本数：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:3067–3068`。
  - TSR 的输入坐标映射把 jitter 当作输入像素偏移：`CommonParameters.InputJitter = View.TemporalJitterPixels`（`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:2030`），shader 的 `ViewportUVToInputPPCo = Identity * InputViewportSize + InputJitter + InputPixelPosMin`（同文件 `:3061`），`InputPPCo = ApplyScreenTransform(HistoryPixelPos, HistoryPixelPosToInputPPCo)` 后取最近输入像素：`Engine/Shaders/Private/TemporalSuperResolution/TSRUpdateHistory.usf:656–698`。这仍属于“输入采样使用 jitter”，不是历史 UV 使用 jitter。
  - TSR 的相机运动静态速度：`ComputeStaticVelocity` 用 `View.ClipToPrevClip` 对 `(ScreenPos, DeviceZ)` 重投影：`Engine/Shaders/Private/TemporalSuperResolution/TSRDepthVelocityAnalysis.ush:29–37`；它与 TAA 一样是 NoAA 重投影。`RotationalClipToPrevClip` 也是 `ComputeInvProjectionNoAAMatrix` 与 `ComputeProjectionNoAAMatrix` 构造：`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:2005–2013`。
  - TSR 的 3×3 最近深度/速度：`FetchDepthVelocity3x3` 读取 3×3 邻域，`FindClosestDepthOffset` 选最近深度并返回偏移：`Engine/Shaders/Private/TemporalSuperResolution/TSRDilateVelocity.usf:177–226`、`Engine/Shaders/Private/TemporalSuperResolution/TSRDepthVelocityAnalysis.ush:270–322`。VSM 文中“Closest 3×3 Depth”更贴近 TSR，而不是 TAA。
  - TSR 的历史 5-tap Catmull-Rom：`Engine/Shaders/Private/TemporalSuperResolution/TSRUpdateHistory.usf:952–1025`，样本数定义沿用 `Engine/Shaders/Private/TextureSampling.ush:128`。
  - TSR 的色调空间是 GCS：`LinearToGCS(C)=C/(C+0.17)`，逆变换 `GCSToLinear`；`kGCSPreceptionAdd=0.17`：`Engine/Shaders/Private/TemporalSuperResolution/TSRColorSpace.ush:50,59–83`。TSR 的当前/历史最终混合使用 Karis 权重：`Engine/Shaders/Private/TemporalSuperResolution/TSRColorSpace.ush:162–195`（源码区段直接标注 `KARIS HDR WEIGHTING`），并在 `Engine/Shaders/Private/TemporalSuperResolution/TSRUpdateHistory.usf:1216–1236,1256–1258,1284–1294` 使用。
  - TSR 的低频/失效控制：`LowFrequencyRejection` 由历史拒绝纹理得到并在 `Engine/Shaders/Private/TemporalSuperResolution/TSRUpdateHistory.usf:711–860` 参与权重；`HistoryHisteresis` 与当前/上一权重在 `:1113–1168`；最终 blended color 按 `PrevWeight`/`CurrentWeight` 再乘 Karis 权重：`:1284–1294`。不要把“低频收敛权重”理解成 TAA 的 0.04；TSR 的对应量是历史样本上限和 hysteresis，另有独立的 low-frequency rejection 掩码。
- 像素/矩阵对照表（把 1.4 与本节合并后的最终契约）：

| 项目 | 5.6 行为 |
|---|---|
| TAA 相机运动重投影 | 当前像素中心 NDC + depth → `ClipToPrevClip`（NoAA）→ 上一帧屏幕 NDC |
| TAA 动态速度 | 用 `DecodeVelocityFromTexture` 的 velocity 代替 `BackN`；velocity 生成时已减去两帧 jitter |
| TAA 历史 UV | 只用 `HistoryScreenPosition` 映射 to history，无 jitter |
| TAA 当前帧滤波 | 默认 MainUpsampling 9-tap（3×3，`PPCo` 含 jitter）；Main 5-tap plus（`SampleOffsets - TemporalJitterPixels`） |
| TSR 输入采样 | `InputJitter` 加到 input pixel 坐标 |
| TSR 历史重投影 | `ClipToPrevClip`（NoAA）+ velocity/depth；历史 UV 无 jitter |
| TSR 深度扩展 | 3×3 邻域；默认 TAA 为 ±1 四角，Main TAA 为 ±2 四角 |

## 6. 静态相机多帧收敛：精确条件与“8–16 帧”的真相

### 6.1 条件

1. 相机与场景静止，连续帧，无 `bCameraCut`、无大移动重置、无 `PrevViewInfo` 替换：`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5265–5269,5315–5328`。
2. 当前/上一帧的 NoAA view-projection 相同，因此 `ClipToPrevClip` 对静态像素退化为 identity（`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2764–2767`）；当前帧不是近裁剪/离屏。
3. 历史被接受：不在 `bCameraCut`（`Engine/Shaders/Private/TemporalAA.usf:2268–2277`），不被 responsive 强制 1/4（`:2254`），不被动态防鬼影因 velocity 标记拒绝（`:2147–2166`），且当前邻域 clamp 不会把历史值全部裁掉（默认 MainUpsampling 为 sample-distance/9 样本，`Engine/Shaders/Private/TemporalAA.usf:170–173`；Main 为 min/max，`:1782–1817`）。
4. 历史采样处于整数像素对齐：静态相机下 `ScreenPosToHistoryBufferUV` 把输出像素中心映射到历史缓冲对应中心（`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp:808–828`）；TSR 同理。此时 Catmull-Rom 中心 tap 主导，`history` 重采样不引入额外低频模糊。
5. jitter 序列仍每帧推进（TAA 默认 8 个位置、TSR 默认 8→11 个位置），并且当前帧滤波核按 jitter 位移后仍把样本正确归到像素中心。
6. 分辨率与历史布局固定；没有做 history 的二次缩放/抖动重投影。

### 6.2 “8–16 帧”不能当成 UE 的硬常数

- **默认是均匀 Halton，不是高斯**：TSR 在 `FSceneView` 构造时无条件设 `TemporalUpscale`；TAA 在 `r.TemporalAA.Upsampling` 默认 1 时同样设 `TemporalUpscale`（`Engine/Source/Runtime/Engine/Private/SceneView.cpp:318–326,1009–1017`）。因此默认 TSR/TAA 都走 `Halton-0.5` 均匀分支（`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5124–5128`），8 个/11 个样点是均匀抖动；只有 `r.TemporalAA.Upsampling=0` 的 TAA 才退到高斯（`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5200–5225`），正交且关闭上采样时才可能出现 0 抖动。
- **8 与 11 的来源**：TAA 默认 `r.TemporalAASamples=8`（`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:95–99`）；TSR 强制 8 后再取下一个素数 11（`Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp:5053,5075–5088`）。8/11 是 jitter 位置数/序列周期，不是“8 帧就精确等于 8 次盒式 SSAA”。
- **16 的来源**：`r.TSR.History.SampleCount` 默认 16（`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:43–51`），是 TSR 的 history 样本上限；不是 TAA 的参数。TAA 没有 16 样本硬上限，它是指数历史。
- **TAA 的权重不是 8 帧均匀平均**：默认 `MainUpsampling` 下当前帧有效权重是 `CurrentFrameWeight(0.04) × FilteredTemporalWeight`，后者由 `ComputePixelWeigth` 按 jitter 得到的 `dKO` 和上采样比例计算（`Engine/Shaders/Private/TemporalAA.usf:1687,1491–1525,2231`）；100% 上采样时 `UpscaleFactor=1`，该因子随 jitter 变化（约 0.76–1）。因此旧内容权重约为 `(1 - 0.04×F)^N`，`F≈1` 时第 8 帧约 0.72、第 16 帧约 0.52，1/e 时间常数约 24.5 帧。TSR 则用 `HistoryHisteresis=1/16` 和 16 样本上限（`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:3067–3068`）。
- 默认路径用均匀 Halton 后，“8–16 帧近似 SSAA”在统计意义上比高斯路径更有依据；但“精确收敛”仍不成立：TAA 默认 9 个当前帧样点（`AA_SAMPLES=9`，`Engine/Shaders/Private/TemporalAA.usf:170–173`）、9-tap 顺序/空间滤波、`SAMPLE_DISTANCE` 邻域 clamp、Karis 权重与动态防鬼影；TSR 的 rejection/hysteresis 也不是简单盒式平均。**默认 TAA 的当前帧滤波是 9-tap，默认邻域裁剪是 sample-distance；Main 的 5-tap/min/max 只在关闭时间上采样时出现。**
- 如果 Maho 要复刻“8–16 帧近似 SSAA”的统计语义，应：
  - 使用默认的时间上采样 jitter（均匀 Halton-0.5）并把 TSR 的 jitter 周期按 8→11 的规则处理；
  - 明确 history 是 TAA 的指数权重还是 TSR 的 16 样本上限/hysteresis；
  - 显式建模邻域 clamp（sample-distance 或 min/max）对边缘样本的截断；
  - 在静态相机测试中量化 `(1 - 0.04×F)^N` 的残余历史、jitter 位置覆盖率和 9-tap 当前帧滤波的实际结果，而不是只看第 8/16 帧截图。

### 6.3 为什么不会糊、也不会 1px 抖动

- **不会糊的前提**：历史 UV 使用固定的输出像素网格（无 jitter），静态相机下与当前像素整数对齐；Catmull-Rom 在整数对齐时退化为中心 tap。当前帧输入滤波核按 jitter 平移，而不是在输出像素上再采样；所以每个 jitter 样本仍对整个像素面积负责。若历史 UV 带 jitter、或用了 `ClipToPrevClipWithAA`，就会出现半像素/1 像素的重复重采样，表现为拖影或抖动。
- **不会 1px 抖动的前提**：jitter 只在投影矩阵中移动几何/深度采样位置；输出 `ScreenPos`、history 映射、最终输出像素坐标都不带 jitter。Velocity 减 jitter 是去补偿，不是把 jitter 加进 velocity。Nanite 的 NaniteView、TAA 的 `TemporalJitterPixels`、TSR 的 `InputJitter` 都来自同一个 `View` jitter；任何一环进行双重补偿都会出现 1px 级时间抖动。
- **近似 SSAA 的物理含义**：每个输出像素每帧只取 1 个 jittered sample；多帧把样本分布到像素内不同位置，history 是滤波器。只要样本位置覆盖（8/11 个）且历史权重足够平滑，方差降低，视觉上接近 SSAA。它不是严格的盒式 8×MSAA：样本数、权重、颜色空间、邻域 clamp 都与固定 8× MSAA 不同。
- **失败条件清单**：
  - HZB 用 NoAA 投影测试 jittered HZB（第 3 节）→ 边缘误剔除/过绘。
  - VSM 用 NoAA InvVP 反推带 jitter 的深度 → 半透明/阴影查找错位。
  - TAA 用 `ClipToPrevClipWithAA`（或对 `ScreenPos` 再减 jitter）→ 历史 UV 带 jitter，拖影/抖动。
  - Velocity 少减或多减一次 jitter → 动态物体条带/拖影。
  - 属性解码把 `PixelClip` 再减 jitter → barycentric 与纹理坐标偏移。
  - `HZBTestViewRect` 用当前 `ViewRect` 而非上一帧尺寸 → 动态分辨率/分屏错位。
  - 只用 depth-pass velocity，忽略 WPO 的 base-pass velocity → WPO 拖影。

## 7. P0 落地检查表（按本报告顺序）

1. **View 层**：在 `FViewMatrices` 中保留 `TemporalAAProjectionJitter` 与 `ProjectionNoAAMatrix`；在 jitter 注入前保存 NoAA；jitter 注入后把 `TemporalAAJitter` 作为 current.xy/prev.zw 上传（对应 `Engine/Source/Runtime/Engine/Public/SceneView.h:592–610`、`Engine/Source/Runtime/Engine/Private/SceneView.cpp:2782–2784`）。
2. **Jitter 生成**：每帧/每视图只生成一次；TAA 默认 8、TSR 8→11；默认 TSR/TAA（`r.TemporalAA.Upsampling=1`）都走均匀 Halton-0.5；仅 TAA 关闭上采样时才按 `PrimaryScreenPercentageMethod` 落入透视高斯/正交零抖动；不要在主循环自行重采样 jitter。
3. **矩阵出口**：同时提供 jittered `TranslatedWorldToClip`/`ViewToClip` 和 NoAA `ViewToClipNoAA`（或可重建的 NoAA projection）；明确不存在 `TranslatedWorldToClipNoAA`（`Engine/Source/Runtime/Engine/Public/SceneView.h:844–878`）。
4. **Nanite**：HW/SW 顶点统一乘 jittered `TranslatedWorldToClip`；SW 定点做 1/256 量化；VisBuffer 延迟解码用像素中心 NDC + jittered 三角形 `PointClip`；解析导数不额外补偿 jitter。
5. **Velocity**：世界点用 jittered 逆矩阵重建，上一帧用 `PrevTranslatedWorldToClip`；最后 NDC 减 `TemporalAAJitter.xy/.zw`；WPO 须由 base pass 重算 velocity。
6. **HZB**：主 pass 用上一帧 jittered 矩阵 + 上一帧 HZB 测试矩形；post pass 用当前 HZB + 当前 jittered 矩阵；两遍都不切 NoAA；无效 HZB 时按条件禁用双遍。
7. **VSM**：屏幕空间投影与页标记用 `SVPositionToTranslatedWorld`（jittered 逆 VP）；只有明确需要 AA 偏移的旧历史（如半透明前层）才用 `ClipToPrevClipWithAA`。
8. **TAA/TSR 重投影**：相机运动用 `ClipToPrevClip`；不额外减当前 jitter；动态 velocity 已由 `Calculate3DVelocity` 去 jitter；历史 UV 保持固定输出网格。
9. **TAA 滤波**：当前帧滤波权重/输入坐标按 jitter 平移；默认 MainUpsampling 是 9-tap（3×3）+ `SAMPLE_DISTANCE` clamp；关闭上采样的 Main 才是 5-tap plus + `MIN_MAX`；两条默认路径都不是 variance。历史使用 5-tap Catmull-Rom；`CurrentFrameWeight` 默认 0.04（MainUpsampling 还会乘 jitter 相关的 `FilteredTemporalWeight`）；高亮用 Karis 权重；动态防鬼影读取 velocity 有效位。
10. **静态收敛验收**：用固定相机、静止场景，默认 TAA/TSR 下检查 8/11 帧周期覆盖、TAA 的 `(1 - 0.04×F)^N` 残余历史、TSR 的 16 样本上限、边界是否被 clamp 截断、是否出现 1px 时间抖动；不要把默认 TAA 的 9-tap/指数历史当成 8 帧盒式 SSAA，若要固定样本上限的语义应单列算法选择并做数值对照。

## 8. 源文件索引

| 主题 | 关键文件 |
|---|---|
| jitter 生成/上一帧状态 | `Engine/Source/Runtime/Renderer/Private/SceneVisibility.cpp`；`Engine/Source/Runtime/Renderer/Private/ViewData.cpp` |
| 矩阵与 View uniform | `Engine/Source/Runtime/Engine/Public/SceneView.h`；`Engine/Source/Runtime/Engine/Private/SceneView.cpp` |
| Nanite 光栅/视图打包 | `Engine/Shaders/Private/Nanite/NaniteRasterizer.usf`、`Engine/Shaders/Private/Nanite/NaniteRasterizer.ush`、`Engine/Shaders/Private/Nanite/NaniteRasterizationCommon.ush`；`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShared.cpp` |
| Nanite 属性/导数 | `Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush`、`Engine/Shaders/Private/Nanite/NaniteAttributeDecode.ush`、`Engine/Shaders/Private/Nanite/NaniteVisualize.usf`；`Engine/Shaders/Private/Barycentrics.ush` |
| Nanite 深度/Velocity | `Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf`、`Engine/Shaders/Private/Nanite/NaniteDepthExport.usf`、`Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush`；`Engine/Shaders/Private/VelocityCommon.ush` |
| HZB/双遍 | `Engine/Shaders/Private/Nanite/NaniteCullingCommon.ush`、`Engine/Shaders/Private/Nanite/NaniteHZBCull.ush`、`Engine/Shaders/Private/Nanite/NaniteInstanceCulling.usf`、`Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf`；`Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp`；`Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp` |
| VSM 投影 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionComposite.usf` |
| TAA | `Engine/Shaders/Private/TemporalAA.usf`；`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp`；`Engine/Shaders/Private/TextureSampling.ush` |
| TSR | `Engine/Shaders/Private/TemporalSuperResolution/*.usf/.ush`；`Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp` |
| 相关的已存蒸馏 | [旧帧预测、本帧复测和最终深度](RenderTemporalOcclusion.md)；[混合光栅](RenderHybridRaster.md)；[存储光栅](RenderStorageRaster.md)；[VSM 投影](RenderVsmProjection.md) |

---

**最终判断**：UE 5.6 的协同契约不是“统一用 NoAA”或“统一用 jitter”，而是**按消费者分域**：几何、VisBuffer 属性、需要从深度还原世界的消费者（VSM、Nanite/BasePass velocity 的 world 重建）、HZB 用各自帧的 jittered 矩阵；TAA/TSR 的相机重投影用两端 NoAA 的 `ClipToPrevClip`；velocity 在生成时从两帧 jittered clip 中减去 jitter；jitter 只进入几何投影/深度、当前帧滤波权重、输入采样坐标与 velocity 的两帧去补偿；output/history UV 始终是固定像素网格，绝不带 jitter。把这四类坐标分清，才能同时避免 HZB 误剔除、VSM/深度错位、材质导数偏移、TAA/TSR 拖影和 1px 时间抖动。
