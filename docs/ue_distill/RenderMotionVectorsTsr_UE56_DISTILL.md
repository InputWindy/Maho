# RenderMotionVectorsTsr_UE56_DISTILL

> 参考版本：UE 5.6。本报告所有 `Engine/...` 路径均相对 UE 引擎根目录；写入位置为 `docs/ue_distill/RenderMotionVectorsTsr_UE56_DISTILL.md`。
>
> 本文只记录源码事实与由源码直接推出的公式，未做外部运行或对照实测。行号以对应 UE 5.6 参考源码为准。
>
> 与已有蒸馏 `docs/ue_distill/RenderNaniteTaaJitter_UE56_DISTILL.md` 的分工：该文解决 **Jitter 注入与矩阵分域**；本文解决 **GpuScene 上一帧变换追踪 → Velocity Buffer 生成/编码 → TAA/TSR 用何处速度重投影 → 3x3 深度膨胀 / 5-tap Catmull-Rom / YCoCg-Clipping / Disocclusion / 历史置信度** 的端到端等式，并给出 Reverse-Z + Vulkan 对照换算。

## 0. 先纠正/补充任务前提

| 任务表述 | 5.6 实际源码 |
|---|---|
| `NaniteEmitDepthTargets.usf` 发射 Nanite velocity | 该文件不是 velocity 计算点。Nanite 的 velocity 统一由 `Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:384-532` 的 `CalculateNaniteVelocity` 计算，调用点是 `Engine/Shaders/Private/Nanite/NaniteDepthExport.usf:180`（深度出口）与 `Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:134`（GBuffer 出口）。WPO 簇在出口处刻意不写（`NaniteExportGBuffer.usf:121-134`），改由 base pass 用 `Engine/Shaders/Private/BasePassPixelShader.usf:1295-1300` 重算。 |
| TSR 用“3x3 最近深度”选速度 | 3x3（或蝶形 2x2×wave）邻域确实被 **读取**（`Engine/Shaders/Private/TemporalSuperResolution/TSRDepthVelocityAnalysis.ush:91-106`），但当前启用的 `FindClosestDepthOffset` 只比较 **中心 + 四个正交通道（±x,±y）**：循环是 `for (uint i = 0; i < 4; i += 2)`，配合 `kPairOffsets = {(1,0),(1,1),(0,1),(-1,1)}` 实际取 `(1,0)` 与 `(0,1)` 两对（`TSRDepthVelocityAnalysis.ush:280-316`，`Engine/Shaders/Private/TemporalSuperResolution/TSRKernels.ush:79-84`）。对角深度只参与协方差/双线性权重，不参与最近深度选择。 |
| TSR 用 YCoCg 邻域裁剪 | 5.6 的 TSR **不再用 YCoCg**：它用 `GCS/SMCS`（`Engine/Shaders/Private/TemporalSuperResolution/TSRColorSpace.ush:58-160`）。YCoCg 变换还留在 `Engine/Shaders/Private/TemporalAA.usf:597-619`（`AA_YCOCG` 默认主路径为 1）。TSR 的“邻域统计”是 **3x3 加权包围盒 + 误差扩张**（`Engine/Shaders/Private/TemporalSuperResolution/TSRShadingAnalysis.ush:473-590`），不是 `mu ± k·sigma`。方差裁剪代码只存在于 `TemporalAA.usf:1714-1743` 且默认不启用。 |
| `ClipToPrevClip` 在 `SceneView.cpp:2764-2767` | 参考源码中该矩阵在 `Engine/Source/Runtime/Engine/Private/SceneView.cpp:2812-2818`（NoAA）与 `:2820-2826`（WithAA），`TemporalAAJitter` 在 `:2832-2834`。本文统一以实际读取行号为准。 |
| 速度 TAA 采样是 3x3 | TAA 的深度膨胀只取四角（`AA_CROSS` = 1 或 2 个像素的四角，`TemporalAA.usf:2042-2087`）；动态防鬼影是 plus 五邻域（`TemporalAA.usf:2166-2173`）。完整 3x3/9 点是**当前帧滤波**与历史框，不是最近深度。 |

---

## 1. 工业实践总览与模块入口索引

### 1.1 一句话架构

UE 把“像素怎么动”拆成三份**互不重叠**的信息，任何消费者只按优先级合并：

1. **相机运动**：由 `View.ClipToPrevClip`（两端 NoAA 矩阵）对 `(ScreenPos.xy, DeviceZ)` 做一次齐次投影得到，不需要任何缓冲。
2. **物体/蒙皮/WPO 运动**：由 GpuScene 的“上一帧 LocalToWorld”在世界空间算一次，再投到当前/上一帧 jittered clip，最后在 NDC 里**减去两帧 jitter**，编码进 SceneVelocity 纹理。
3. **纹理层速度（有且仅有需要时）**：以 2D 材质速度或多 pass 覆盖，`PRIMITIVE_SCENE_DATA_FLAG_HAS_PIXEL_ANIMATION` 把“几何速度不可信”这一事实作为 1 bit 写进速度纹理（`Common.ush:2099, 2116-2119, 2162-2167`）。

消费端（TAA/TSR）的规则是：**velocity 缓冲里 `Encoded.x > 0` 就整条采用（xy 直接用、TSR 还读 z）；否则回落到相机重投影**。

### 1.2 入口索引（按执行顺序）

| 阶段 | 入口 | 关键行 |
|---|---|---|
| 上一帧变换状态（CPU） | `Engine/Source/Runtime/Renderer/Private/ScenePrivate.h` `FComponentVelocityData` / `FSceneVelocityData` | `:2752-2763`、`:2768-2859` |
| 每帧滚动 Prev=Cur | `Engine/Source/Runtime/Renderer/Private/RendererScene.cpp` `FSceneVelocityData::StartFrame` | `:3642-3670` |
| bOutputVelocity 判定 | 同文件 `GetPrimitiveUniformShaderParameters_RenderThread` | `:3672-3689` |
| 是否登记速度状态 | 同文件 `ShouldPrimitiveOutputVelocity` + 更新回写 | `:4996-5003`、`:6778-6782` |
| 上一帧变换上传到 GpuScene | `Engine/Source/Runtime/Renderer/Private/GPUScene.cpp` | `:543`、`:1356/1372/1387`、`:1441-1461`、`:1663` |
| GpuScene 顶点侧解码 | `Engine/Shaders/Private/SceneData.ush` | `:244-279`、`:1151`、`:1226-1251` |
| 实例动态数据与 bHasMoved | `Engine/Shaders/Private/Nanite/NaniteSceneCommon.ush` | `:31-42` |
| 速度 pass 开关/格式 | `Engine/Source/Runtime/Renderer/Private/VelocityRendering.cpp` | `:30-37`、`:206-248`、`:417-433`、`:446`、`:475-502`、`:524-543` |
| 速度 VS/PS | `Engine/Shaders/Private/VelocityShader.usf` | `:12-17`、`:44-97`、`:108-184` |
| 速度核心等式 | `Engine/Shaders/Private/VelocityCommon.ush` | `:9-21` |
| 速度编解码 | `Engine/Shaders/Private/Common.ush` | `:253-267`、`:2099-2167` |
| Nanite 速度 | `Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush` / `NaniteDepthExport.usf` / `NaniteExportGBuffer.usf` | `:384-532` / `:180` / `:121-134` |
| BasePass/WPO 速度重算 | `Engine/Shaders/Private/BasePassPixelShader.usf` | `:1289-1308` |
| 相机重投影矩阵 | `Engine/Source/Runtime/Engine/Private/SceneView.cpp` | `:2812-2826` |
| jitter | `Engine/Source/Runtime/Engine/Private/SceneView.cpp` | `:2832-2834` |
| TAA | `Engine/Shaders/Private/TemporalAA.usf` + `Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp` | 见第 4 节逐条 |
| TSR 深度/速度分析 | `Engine/Shaders/Private/TemporalSuperResolution/TSRDepthVelocityAnalysis.ush`、`TSRDilateVelocity.usf`、`TSRKernels.ush` | 见第 4 节 |
| TSR 历史拒绝 | `TSRShadingAnalysis.ush`、`TSRRejectShading.usf`、`TSRClosestOccluder.ush` | 见第 4 节 |
| TSR 历史更新 | `TSRUpdateHistory.usf`、`TSRColorSpace.ush`、`TSRCommon.ush` + `TemporalSuperResolution.cpp` | 见第 4 节 |
| Catmull-Rom 公共实现 | `Engine/Shaders/Private/TextureSampling.ush` | `:101-186` |

### 1.3 可执行的最小闭环（先理解这个，再看细节）

```
CPU(render thread)                 GPU
---------------------------------  --------------------------------------------
StartFrame(): Prev=Cur             SceneData.ush:
mark dirty next frame                 PrevLocalToWorld(instance)  ← 上帧快照
UpdatePrimitiveTransform():        Velocity pass(VelocityShader / Nanite):
  VelocityData.LocalToWorld=Now       ClipC = PrevTranslatedWorldToClip * PrevWorldPos
  (首次)Prev=Now                      ClipA = TranslatedWorldToClip    * CurWorldPos
GPUScene upload:                      V = (ClipA.xy/w - J_cur) - (ClipC.xy/w - J_prev)
  LastUpdateSceneFrameNumber=Now      encode(V) → SceneVelocity(G16R16 / A16B16G16R16, clear=0)
  instance payload: PrevLocalToWorld                     │
                                                        ▼
                                    TAA/TSR: velocity.x>0 ?
                                      yes → 用 V.xy（+V.z 作深度速度）
                                      no  → V = ClipToPrevClip(ScreenPos, DeviceZ)
```

---

## 2. 核心架构、管线阶段与数据流（ASCII）

```
                       ┌───────────────────────────────┐
                       │ FSceneVelocityData (CPU)       │
                       │ LocalToWorld / PreviousL2W     │
                       │ LastFrameUsed/Updated          │
                       └───────────────┬───────────────┘
        StartFrame: Prev=Cur           │ UpdateTransform(仅 HasDynamicTransform)
        + 次帧强制重上传                │ + 首帧用组件传入 PreviousTransform
                                       ▼
                       ┌───────────────────────────────┐
                       │ GPUScene primitive/instance    │
                       │  Primitive: PreviousLocalToRelativeWorld
                       │             WorldToPreviousWorld
                       │  Instance: LastUpdateSceneFrameNumber
                       │            + payload=PrevLocalToWorld(动态实例)
                       │            + 静态实例: LocalToWorld*WorldToPreviousWorld
                       └───────────────┬───────────────┘
                                       │ SceneData.ush 解码
                     ┌─────────────────┴──────────────────┐
                     ▼                                    ▼
        ┌────────────────────────┐          ┌───────────────────────────┐
        │ VelocityShader.usf(普通)│          │ Nanite *Export*.usf        │
        │ VS: PrevWorld→PrevClip │          │ CalculateNaniteVelocity:   │
        │ PS: V=…                │          │ 世界重建(当前 jittered)     │
        └───────────┬────────────┘          │ →PrevLocalToWorld→PrevClip │
                    │                       └────────────┬──────────────┘
                    └──────────────┬─────────────────────┘
                                   ▼
                   ┌─────────────────────────────────────┐
                   │ SceneVelocity (encoded)             │
                   │ clear = 0  ⇒ “无速度，用相机重投影”   │
                   └──────────┬───────────────┬──────────┘
                              ▼               ▼
              ┌──────────────────────┐  ┌──────────────────────────────┐
              │ TAA                  │  │ TSR                          │
              │ 四角深度膨胀 → 速度   │  │ DilateVelocity: 邻域最近深度    │
              │ YCoCg+clamp → Catmull │  │  → 膨胀速度(+jacobian/boundary)│
              │ → BlendFinal          │  │ RejectShading: 3x3 包围盒拒绝   │
              └──────────┬───────────┘  │ UpdateHistory: 5-tap CR +       │
                         │              │   Karis 权重 + validity 衰减     │
                         ▼              └──────────┬─────────────────────┘
                    OutputColor                      ▼
                                             OutputColor (TSR)
```

要点：

- **速度缓冲不是“世界速度”，而是“屏幕 UV/NDC 速度”**；它之所以是 2D，是因为 jitter 已在生成时被减掉，消费端永远不会再加/减 jitter（`VelocityCommon.ush:9-21`，`TemporalAA.usf:2095-2114`）。
- **速度缓冲里 z 分量只给“需要深度速度的消费者”**（TSR、Lumen/SSR/MotionBlur），TAA 只用 xy。z 是 `DeviceZ_cur - DeviceZ_prev`，即 **Reverse-Z 符号下为负表示靠近相机**。
- 天空/未写速度像素不是“速度为 0”，而是“**没有速度项**”：clear=0，消费端回落 `ClipToPrevClip`。这两种语义绝不能混用。

---

## 3. GpuScene `PrevTransform` 与 Velocity Buffer 编码/解码契约

### 3.1 上一帧变换的 CPU 追踪（语义与更新策略）

**(a) 只有“会动”的 primitive 才被追踪。** `FPrimitiveSceneProxy::HasDynamicTransform()` = `IsMovable() || bIsBeingMovedByEditor`（`Engine/Source/Runtime/Engine/Public/PrimitiveSceneProxy.h:1028-1030`）。`ShouldPrimitiveOutputVelocity` 必须是动态变换且平台支持速度渲染（`Engine/Source/Runtime/Renderer/Private/RendererScene.cpp:4996-5003`）。静态 primitive 根本不进入 `FSceneVelocityData`，其 `PreviousLocalToWorld` 就等于 `LocalToWorld`，`bOutputVelocity=false`。

**(b) 每帧滚动。** `FSceneVelocityData::StartFrame`（`RendererScene.cpp:3642-3670`）：

```
InternalFrameIndex++
for each entry:
    PreviousLocalToWorld = LocalToWorld        // 把上帧的当前值滚成“上一帧”
    bPreviousLocalToWorldValid = true
    if (InternalFrameIndex - LastFrameUpdated == 1 && PrimitiveSceneInfo)
        PrimitiveSceneInfo->MarkGPUStateDirty(EPrimitiveDirtyState::ChangedTransform)
    if (tick%100==0 && InternalFrameIndex - LastFrameUsed > 10)
        删除该条目 + 标记 primitive 重上传
```

- 第 3654-3658 行的“**次帧强制重上传**”是关键：因为 `PreviousLocalToWorld` 正是上一帧的 `LocalToWorld`，本轮上传时 GPU 端拿到的 prev 矩阵必须等下一帧才变成“真正的上一帧”，所以 UE 在移动后**多推一次** GPU 数据。移植时若省掉这一步，移动物体会有一帧的速度为 0（表现为一帧拖影/滞后）。
- 空闲条目 10 帧后回收，避免 map 无限增长（`:3660-3668`）。

**(c) 首帧/新加入：用组件传入的 PreviousTransform。** `UpdateTransform` 在条目首次建立时写入调用方给的 `PreviousLocalToWorld`（`ScenePrivate.h:2798-2814`，`:2808-2813`）。新 primitive 的这份初值来自 `FMotionVectorSimulation::Get().GetPreviousTransform(...)` 或 Add/Update 命令里的 `TOptional<FTransform> PreviousTransform`（`RendererScene.cpp:1054-1056`、`:1472`、`:1569-1571`、`:1629`）。也就是说 **首帧不是“假定上一帧=当前帧”**，而是尽量拿真实的组件上一帧变换；拿不到时才回落到当前变换。

**(d) 判定“这一帧是否真的写了速度”。** `GetPrimitiveUniformShaderParameters_RenderThread`（`RendererScene.cpp:3672-3689`）：`PreviousLocalToWorld` 默认取当前值；如果能查到 velocity 状态，`bOutputVelocity = !LocalToWorld.Equals(PreviousLocalToWorld, 0.0001f)`（`:3679-3683`）。所以“移动过”这一事实由矩阵差判定，阈值 1e-4。之后 `FPrimitiveSceneProxy::BuildUniformShaderParameters` 再 `bOutputVelocity |= AlwaysHasVelocity()`，并对 Nanite 蒙皮网格强行置 1（`Engine/Source/Runtime/Engine/Private/PrimitiveSceneProxy.cpp:1046-1047`）。`AlwaysHasVelocity` 的构成见 `PrimitiveSceneProxy.h:1036`（`bAlwaysHasVelocity || AnyMaterialHasPixelAnimation() || (bHasWorldPositionOffsetVelocity && EvaluateWPO())`）。

**(e) 强制/实例特例。** `r.Velocity.ForceOutput`（默认 0）可强制所有 primitive 输出速度，用于排查（`PrimitiveSceneProxy.cpp:85-97`，落地 `:877/:1201/:1211`）。含“逐实例前一帧变换”的 ISM 会置 `bAlwaysHasVelocity`（`PrimitiveSceneProxy.cpp:1201`）；而 `bHasPerInstanceDynamicData` 只在每个实例都给了 `PerInstancePrevTransform` 时成立（`Engine/Source/Runtime/Engine/Private/InstancedStaticMesh.cpp:5535-5536`）。

**(f) 逐帧“这一帧注册/注销”。** `FScene::UpdatePrimitiveVelocityState_RenderThread`（`RendererScene.cpp:5005-5025`）在 `bIsBeingMoved` 时登记并把初始 `LocalToWorld` 同时写成 prev（首帧速度为 0），`!bIsBeingMoved` 时移除。真正的逐帧变换更新在 `:6778-6782`：`VelocityData.UpdateTransform(PrimitiveSceneInfo, LocalToWorld, PrimitiveSceneProxy->GetLocalToWorld())`。注意第三个参数传的是 **proxy 上仍然保留的旧 LocalToWorld**——即 UpdateTransform 时 `VelocityData.PreviousLocalToWorld` 是旧值，等价于“prev = 更新前的 Now”，而 `StartFrame` 又负责跨帧滚动；两者配合保证“首帧有真实 prev，之后每帧 prev 是上一帧”。

**(g) 覆盖接口。** `OverridePreviousTransform` 允许本帧临时改写 prev（`ScenePrivate.h:2836-2844`，应用点 `RendererScene.cpp:6809-6813`），用于 `PreviousTransform` 覆盖、暂停/回放、MotionVectorSimulation。`ApplyOffset` 会同时平移 Now 与 Prev（`:2846-2853`），避免大世界原点移动被误判为物体运动。

### 3.2 GpuScene 侧的存储与 shader 解码

- Primitive 档：`FPrimitiveSceneData` 同时有 `PreviousLocalToWorld`、`PreviousWorldToLocal`、`WorldToPreviousWorld`（`Engine/Shaders/Private/SceneData.ush:102-104`）。在 uniform buffer 分支 `MakeDFMatrix4x3(Primitive.PositionHigh, Primitive.PreviousLocalToRelativeWorld)`（`:175`）；在 structured buffer 分支逐 3x4 读 offsets 8..10 后转置（`:397-402, 440`）。`WorldToPreviousWorld` 读 offsets 14..16（`:418-423`）。C++ 侧构造：`WorldToPreviousWorld = RelativeWorldToLocal * PrevLocalToRelativeWorld`，并用 double 算以避免远处精度损失；**若没有上一个变换，就直接把 Prev 设成 Now**（`Engine/Source/Runtime/Engine/Public/PrimitiveUniformShaderParametersBuilder.h:334-356`，字段语义见 `Engine/Source/Runtime/Engine/Public/PrimitiveUniformShaderParameters.h:29`）。
- Instance 档：`FInstanceSceneData` 有 `PrevLocalToWorld`（`:248`）与 `LastUpdateSceneFrameNumber`（`:260`）。
  - `LastUpdateSceneFrameNumber` 来自 instance scene data 元素 0 的 `.z`（`SceneData.ush:1151`），CPU 写入处 `GPUScene.cpp:543` + `BuildInternal(...)` 参数（`:1356/:1372/:1387`）。默认值 `~uint32(0)` 表示“从未上传”（`GPUScene.cpp:335`）。
  - **动态实例**（`bHasPerInstanceDynamicData`）：CPU 把 `PrevInstanceToPrimitiveRelative` 写进 payload（压缩变换 2×float4 或 3×float4，`GPUScene.cpp:1441-1461`），shader 从 `Offsets.DynamicData` 解码（`SceneData.ush:1226-1244`）。
  - **静态实例**（无 DynamicData）：不存 prev，而是用 primitive 的 `WorldToPreviousWorld` 变换当前实例矩阵：
    `PrevLocalToWorld = MakeDFMatrix(PositionHigh, mul(LocalToRelativeWorld, PrimitiveData.WorldToPreviousWorld))`（`SceneData.ush:1245-1251`）。这样“primitive 整体移动、实例相对不变”时仍能得到正确 prev，且零额外带宽。
  - `bHasMoved` 的语义是“**这一帧刚被上传**”，不是“位移非零”：`DynamicData.bHasMoved = GetSceneData().FrameNumber == InstanceData.LastUpdateSceneFrameNumber`（`NaniteSceneCommon.ush:39`）。它用于 Nanite 剔除/超时逻辑，**不能拿来当速度有效性判据**；速度有效性始终是矩阵差（CPU）或 speed 编码（GPU）。

### 3.3 速度 pass 的开关、格式与写入条件

- CVar `r.VelocityOutputPass`（默认 0 = 深度 pass 内输出；1 = base pass；2 = base pass 之后），`ECVF_ReadOnly`（`VelocityRendering.cpp:30-37`）。旧 `r.BasePassOutputsVelocity` / `r.VertexDeformationOutputsVelocity` 已废弃并会告警（`:39-49, 89-113`）。`r.ParallelVelocity` 默认 1（`:51-56`）。
- 需要速度的消费者：TemporalAABased、MotionBlur、DFAO、SSR temporal、RayTracing denoise、SSGI、Lumen、Distortion（`VelocityRendering.cpp:244`）。若深度 pass 能直接出速度则是“无条件渲染”，因为避免把速度 primitive 从深度 pass 剔除造成漏画（`:206-219`）。
- **格式与 clear**：`PF_G16R16`（不需要速度深度时）或 `PF_A16B16G16R16`（Lumen/RT 需要 z），OpenGL 平台用 UINT 变体；创建 desc 时 clear 为 `FClearValueBinding::Transparent` 即 (0,0,0,0)（`VelocityRendering.cpp:417-433, 446`）。**这个 0 值就是 sentinel**。
- **逐视图跳过**：`PrimitiveHasVelocityForView` 在 `View.bCameraCut && !View.PreviousViewTransform.IsSet()` 时返回 false（切镜帧不写速度，靠相机重投影/reset 兜底）；debug view 跳过；屏幕半径小于 `MotionBlurPerObjectSize` 的物体跳过（`VelocityRendering.cpp:475-502`）。
- **逐帧跳过**：`PrimitiveHasVelocityForFrame` 在非 `AlwaysHasVelocity` 且 `LocalToWorld.Equals(PreviousLocalToWorld, 0.0001f)` 时返回 false——“没动就按背景处理，不写速度”（`VelocityRendering.cpp:524-543`）。这是“静止物体不写速度、由相机重投影正确得到 0”的设计。
- **顶点侧**：普通网格用 `PrevTranslatedWorldToClip` 投影上一帧世界位置（`VelocityShader.usf:73-89`），当前像素位置用 `TranslatedWorldToClip`（`:81`）；WPO 两帧分别用 `GetMaterialWorldPositionOffset` / `GetMaterialPreviousWorldPositionOffset`（`:67, 75`）。`GDepthBias=0.001` 只在 MSAA 颜色采样时把几何沿 z 往相机推，避免与同一网格的深度 pass z-fighting（`:12-17, 92-96`）。
- **像素侧**：`Velocity = Calculate3DVelocity(ScreenPosition, PackedVelocityC)`，`EncodeVelocityToTexture(..., Primitive Flags HAS_PIXEL_ANIMATION)`（`VelocityShader.usf:176-180`）。`TRANSLUCENCY_VELOCITY_FROM_DEPTH` 分支显式写 0（`:181-184`）——**只靠深度+相机就能重投影的几何，速度纹理写 0 表示“不要用我”**。
- **Nanite**：`CalculateNaniteVelocity` 先判 `!bWPOEnabled && (Flags & OUTPUT_VELOCITY) != 0`，否则直接返回 0（`NaniteVertexDeformation.ush:393-397`）；静态路径 `WorldPos=SvPositionToWorld(SvPosition)`（jittered 逆矩阵）→ `LocalPos` → `PrevLocalToTranslatedWorld` → `PrevTranslatedWorldToClip`（`:525-528`）；蒙皮/簇内路径用 bone 两帧矩阵和 barycentrics（`:399-520`）。

### 3.4 速度编码/解码的精确数学

源：`Engine/Shaders/Private/Common.ush:2099-2167`；定义：`VELOCITY_ENCODE_DEPTH` 默认 1（`:253-255`），`VELOCITY_ENCODE_GAMMA` 在 SM5+ 为 1（`:257-261`），`ENCODED_VELOCITY_TYPE` 非 OpenGL 为 `float4`（`:263-267`），`VELOCITY_ENCODE_HAS_PIXEL_ANIMATION = VELOCITY_ENCODE_DEPTH`（`:2099`）。

**编码（输入 V 为 NDC 速度，期望范围 x,y ∈ [-2, 2]）**

```
if (SM5+):
    V.xy = sign(V.xy) * sqrt(|V.xy|) * (2 / sqrt(2))        // 有符号平方根压缩
E.xy = V.xy * (0.499 * 0.5) + 32767/65535                   // 0.2495*V + 0.499992…
Vz = asuint(V.z)
E.z = saturate(float((Vz >> 16) & 0xFFFF)/65535 + 0.1/65535)
E.w = saturate(float(((Vz >> 0) & 0xFFFE) | bHasPixelAnimation)/65535 + 0.1/65535)
// +0.1/65535 是为了让“全 0 的编码”永远不会是合法值
```
（`Common.ush:2104-2128`）

**解码**

```
InvDiv = 1 / (0.499 * 0.5)                                  // = 1/0.2495
V.xy = E.xy * InvDiv - (32767/65535) * InvDiv
V.z  = asfloat((uint(round(E.z*65535)) << 16) | (uint(round(E.w*65535)) & 0xFFFE))
if (SM5+) V.xy = (V.xy * |V.xy|) * 0.5                      // 反压缩
bHasPixelAnimation = (round(E.w*65535) & 1) != 0
```
（`Common.ush:2137-2167`）

**必须记住的契约性质**

1. **0 = sentinel，不是零速度。** 合法零速度编码为 `E.xy = 0.499992…`，因此判定必须是 `Encoded.x > 0.0`（TAA `TemporalAA.usf:2106-2107`，TSR `TSRDepthVelocityAnalysis.ush:127, 155, 185`）。若误把 0 当 0 速度解码，会得到约 `-2.004` 的假位移。
2. **范围是 ±2 个屏幕（NDC）**，不是 ±1：偏移 0.499 而非 0.5，正是为了腾出 clear 值（源码注释 `Common.ush:2110-2111`）。超出 ±2 的运动会饱和到 0 或 1，表现为拖影。
3. **gamma 是“符号平方根”**，不是 gamma 2.2；解码是 `V*|V|*0.5`。它让大量小速度获得更高相对精度。
4. **z 是 16-bit 浮点位模式拆半存储**，低位最低 bit 被 `&0xFFFE` 征用为“像素动画”标志（`Common.ush:2119, 2150, 2166`）。深度速度仅存 15 位有效位，且**无法区分“未写速度”与“深度速度为 0”**（未写速度时整个 texel 为 0，`E.z=0` 也不能解释成 0 深度差）。
5. **GPU 端只在 `VELOCITY_ENCODE_DEPTH` 编译期开启时才写 z**；关闭时 `E.zw = 0`（`:2120-2121`）。

### 3.5 背景/天空的纯相机速度

- TAA 与 TSR 共用同一个相机重投影结构：
  ```
  PosN = (ScreenPos.x, ScreenPos.y, DeviceZ)                // ScreenPos 是固定输出像素中心 NDC，无 jitter
  PrevClip = mul(float4(PosN, 1), View.ClipToPrevClip)
  PrevScreen = PrevClip.xyz / PrevClip.w
  BackN = PosN.xy - PrevScreen.xy                           // y-up NDC，curr - prev
  ```
  （TAA：`TemporalAA.usf:2097-2100`；TSR：`TSRDepthVelocityAnalysis.ush:29-37`；矩阵：`SceneView.cpp:2812-2818`。）
- **`ClipToPrevClip` 两端都是 NoAA**：`InvViewProj = ComputeInvProjectionNoAAMatrix() * TranslatedViewMatrix^T`；`PrevViewProj = Translation(ΔPreViewTranslation) * PrevTranslatedView * ComputeProjectionNoAAMatrix()`；最终 `ClipToPrevClip = InvViewProj * PrevViewProj`（`SceneView.cpp:2812-2818`）。它的输入/输出都是“固定输出像素网格的 clip”，因此**不需要也不允许再加减 jitter**。
- **depth==0 的含义**：UE 反向 Z 投影是 clip z=1 近平面、z=0 无限远（`Engine/Source/Runtime/Engine/Public/SceneView.h:366-370`）；无限远投影矩阵 `TReversedZPerspectiveMatrix(HalfFOV, W, H, MinZ)` 的 z 行为 `z_clip = MinZ`、`w = view.z`，所以 `z_ndc = MinZ/view.z`，随深度 →∞ 归 0（`Engine/Source/Runtime/Core/Public/Math/PerspectiveMatrix.h:146-153`）。把 `DeviceZ=0` 代入 `ClipToPrevClip` 等于对“无限远方向”做重投影：**相机纯平移对无限远点没有影响，结果只剩旋转项**；这正是天空只需“相机旋转”速度的物理含义。
- 因此：**背景像素的相机速度与“速度为 0”不是两回事**——对平移相机，天空速度为 0；对旋转相机，天空速度非 0 且必须由 `ClipToPrevClip` 算出来，否则天空会抖/拖。
- 消费端一旦拿到合法 velocity（`E.x>0`）就**完全覆盖**这条相机重投影（TAA `:2106-2112` 的 `if (DynamicN) BackN = Decode…`；TSR `:125-136` 的 `if (EncodedVelocity.x > 0) ScreenVelocity = Decode… else ComputeStaticVelocity`）。
- TSR 还会把深度速度用到“最近遮挡体”的视差检测：`PrevClosestDeviceZ = ClosestDeviceZ - DilatedScreenVelocity.z`（`TSRDilateVelocity.usf:259-261`），因此 z 分量的符号约定（Reverse-Z 下 cur - prev）必须一致。

### 3.6 Reverse-Z + Vulkan 与 UE 的符号/单位对照（Maho 用）

Maho 现状（作为对照的已存在约定）：`Engine` 侧约定为 Reverse-Z near=1/far=0；投影 `clip.xy = p.xy*Scale + p.z*jitterNdc`，`jitterNdc = 2*JitterPixels/Size`；TAA 存的速度契约是 **`PrevUv - CurrUv`（未抖动 UV，y-down）**，消费端 `HistoryUv = Uv + VelocityUv`（见 `Plugins/WorldFX/PostProcess/Private/Shaders/KTaaComputeBody.glsl:102-112`、`KTsrComputeBody.glsl:122-136`、`KTaaMathGlsl.glsl:75-102`）。

| 语义 | UE 5.6 | Maho（Vulkan，y-down NDC） |
|---|---|---|
| UV 原点 | 左上，v 向下 | 左上，v 向下（同） |
| NDC | x∈[-1,1]，y 向上（+1 屏幕顶） | x∈[-1,1]，y 向下（-1 屏幕顶） |
| 像素中心 → NDC | `ScreenPos = ((PixelPos*InvSize - 0.5) * (2,-2))`，即 `(2u-1, 1-2v)`（`Common.ush:1601-1613`） | `(2u-1, 2v-1)`（`KTaaMathGlsl.glsl:75-102` 注释同） |
| Jitter 的 NDC 偏移 | `(+2Jx/W, -2Jy/H)`（SceneVisibility 的 `Jndc`，`SceneVisibility.cpp:5240-5243`） | `(+2Jx/W, +2Jy/H)`（`KDepthCommonGlsl.glsl:43-52` 的 `drJitterNdc`） |
| 去抖动 | `N_unj = Clip.xy/w - Jitter`（当前用 `.xy`，上一帧用 `.zw`，`VelocityCommon.ush:9-15`） | `Ndj = NDC - JitterNdc`，y 符号已含在 JitterNdc 定义 |
| 深度 | Reverse-Z，近 1 远 0；`DeviceZ=0` 常表示无限远 | 同（`KDepthCommonGlsl.glsl:63-64` 的 `DepthA/DepthB`） |
| “更近” | `max(DeviceZ)`（`TemporalAA.usf:2055-2082` 的 `HAS_INVERTED_Z_BUFFER` 分支；TSR `TSRDepthVelocityAnalysis.ush:270-322` 对打包值取 `max`） | `max(DeviceZ)`（同） |
| 速度存盘定义 | `V = NDC_cur_unj - NDC_prev_unj`，**NDC 单位、y-up** | `V_uv = UV_prev_unj - UV_cur_unj`，**UV 单位、y-down** |
| 换算 | — | `V_uv = (-0.5*V_ue.x, +0.5*V_ue.y)`；反之 `V_ue = (-2*V_uv.x, +2*V_uv.y)` |
| 历史 UV | `HistoryUv = m(ScreenPos - BackN) = uv - V_ue_uv`，其中 `m` 为 NDC→UV 的 y 翻转（`TemporalAA.usf:2125` + `SampleHistory:1840-1856`） | `HistoryUv = uv + V_uv`（与上式完全等价） |
| 深度速度 | `V.z = DeviceZ_cur - DeviceZ_prev`（`VelocityCommon.ush:14-18`） | 同（两边都是 Reverse-Z） |

**结论与可移植做法**：UE 的 `Encode/DecodeVelocityToTexture` 是**方向无关**的，只需把 Maho 自己的 `V_uv` 先乘 `(2,-2)` 变成“y-down NDC 的 Prev-Curr”，再走 UE 的编码常量即可；若希望复用 UE 消费者的字面代码（`BackN = Decode().xy` 再 `uv - BackN`），则必须在消费端按上表做 `(-0.5, +0.5)` 与符号翻转。**最省心的做法是保留 Maho 现有 `PrevUv-CurrUv` 契约，仅移植编码常量与 z 打包方式，不要整体照抄 UE 的消费者表达式**——只差一个 x 符号，写错就是整屏速度反向、边缘全拉丝。

另：`ScreenPosition` 在 UE 里是**齐次预乘**的（`SvPositionToScreenPosition` 返回 `float4(NDC,1)*w`，`Common.ush:1601-1613`），`Calculate3DVelocity` 用 `PackedVelocityA.xy / .w` 还原；移植时不要把它当成已经除以 w 的 NDC。

---

## 4. 可复用复杂数学工具与算法清单

### 4.1 邻域最近深度 + 速度膨胀（3x3 / 蝶形）

**a) 邻域布局与取值（TSR）**

- 3x3 索引常量 `kOffsets3x3[9]`、`kSquareIndexes3x3`、`kPlusIndexes3x3`、`kPairOffsets[4]`、`kOffsets2x2` 均在 `Engine/Shaders/Private/TemporalSuperResolution/TSRKernels.ush:29-84`。
- 蝶形核：当平台支持 wave broadcast 时 `CONFIG_BUTTERFLY_KERNEL=1`，每 lane 只装 2x2 四个样本，通过 `WaveBroadcast` 借相邻 lane 的样本模拟 3x3；否则 9 样本（`TSRKernels.ush:89-95, 245-350`）。**直接移植建议**：先实现 9 样本分支（语义一致、可验证），把蝶形当作性能优化后置。
- 边界保护：`ClampPixelOffset` 只对“已知方向”的偏移做 min/max（避免两次 clamp），`GetNeighborhoodPixelPos` 用它把样本压进 `[InputPixelPosMin, InputPixelPosMax]`（`TSRKernels.ush:101-180, 259-282`）。这是一种零分支的 AABB 钳制，适合移植到 GLSL 的 `clamp`。

**b) 打包深度+偏移：用一次整数 `max` 同时选“最近深度”和它的偏移**（这是本算法最值得直接搬的技巧）

```
pack(Offset, DeviceZ) = ((asuint(DeviceZ) << 2) & ~0xF)
                      | (uint(1+Offset.x) << 0)
                      | (uint(1+Offset.y) << 2)          // Offset∈[-1,1] → 2bit
unpack(P) -> DeviceZ=asfloat((P & ~0xF) >> 2); Offset=((P>>0)&3)-1, ((P>>2)&3)-1
```
（`TSRDepthVelocityAnalysis.ush:256-268`）

选最近：初始化 `P = pack((0,0), Z_center)`，对每对邻点 `P = max(P, pack(+o, Z0)); P = max(P, pack(-o, Z1))`（`:276-316`）。Reverse-Z 下更大的 DeviceZ 更近；因为深度占高位、偏移占低位，`max` 自动“深度优先、偏移破平”。**边界**：`asuint(<<2)` 丢掉浮点最高 2 位（对 [0,1] 内的正深度安全，符号位与最高指数位均为 0），`&~0xF` 丢掉最低 4 位尾数；因此比较精度约 2⁻¹² 相对量级，且只能用于非负 [0,1] 的 depth（W 方向/负值会错序）。

**c) 纯深度路径的“边缘才膨胀”准则**（`CONFIG_DEPTH_EDGE_DETECTION`，`:296-307`）：

```
DepthDiff      = |Z(+p) - Z(-p)|
DepthVariation = (Z(+p)+Z(-p))*0.5 - Z_center
if (DepthVariation > max(DepthDiff*0.25, DeviceZError))
    P = max(P, pack(+p, Z(+p))); P = max(P, pack(-p, Z(-p)))
```
`DeviceZError = ComputePixelDeviceZError(Z)` 是“一个像素世界宽度在该深度上造成的 DeviceZ 变化”：`|ConvertToDeviceZ(GetDepthPixelRadiusForProjectionType(Depth)*2 + Depth) - Z|`（`:39-47`）。**意义**：平坦面上即便中心与邻居深度不同（斜面），只要变化没超过“邻居波动的一半/一个像素误差”，就不膨胀，从而保住平面上的纹理重投影精度；只有真正的前景边缘才把速度传播出去。

**d) 用法**：以 `DilatedScreenVelocity = FetchAndComputeScreenVelocity(..., ClosestDeviceZ, ReprojectionOffset)` 取“最近深度那个像素”的速度；`ReprojectionEdge` 衡量膨胀前后速度差（`TSRDepthVelocityAnalysis.ush:541-550` 的 `saturate(1.1 - dot(|Δv|, 1.1))`；邻域版本 `:552-600`）。深度误差用 8-bit 相对编码：`EncodedDeviceZError = ceil(saturate(ParallaxDepthError / (64*PixelDeviceZError))*255)`（`:49-68`）。

**e) 自动复用级别**：`direct-port`（纯数学，零 UE 运行时依赖）；但要同时移植 `CONFIG_DEPTH_EDGE_DETECTION` 与 `DeviceZError` 门槛，否则会在斜面上错误膨胀。

**f) TAA 的同类简化版**（可作低成本版本）：取四角 `(±AA_CROSS, ±AA_CROSS)` 深度，在 `HAS_INVERTED_Z_BUFFER` 下用 `max` 选最近；若比中心更近则令 `PosN.z = 该深度` 且 `VelocityOffset = DepthOffset * InputSceneColorSize.zw`，速度采样时偏移（`TemporalAA.usf:2042-2087`）。注意它**不改 `PosN.xy`**，只用邻居深度和偏移去买速度（`:2078-2081`）。

### 4.2 5-tap Catmull-Rom 历史重投影

**a) 公式（通用版）**（`Engine/Shaders/Private/TextureSampling.ush:101-186`）

```
UVpix = UV * Size
tc    = floor(UVpix - 0.5) + 0.5      // nearest texel center
f     = UVpix - tc                    // ∈ [-0.5, 0.5]
w0 = f² - 0.5*(f³ + f)
w1 = 1.5*f³ - 2.5*f² + 1
w3 = 0.5*(f³ - f²)
w2 = 1 - w0 - w1 - w3
轴样本：S0 = tc-1, S1 = tc + w2/(w1+w2), S2 = tc+2
轴权重：W0 = w0, W1 = w1+w2, W3 = w3
```
再取 5 个 bilinear 交叉点（省掉四角），权重为轴权重之积：

```
UV[0]=(S1.x,S0.y) W0=W1.x*W0.y    UV[1]=(S0.x,S1.y) W1=W0.x*W1.y
UV[2]=(S1.x,S1.y) W2=W1.x*W1.y    UV[3]=(S2.x,S1.y) W3=W2.x*W1.y
UV[4]=(S1.x,S2.y) W4=W1.x*W2.y
FinalMultiplier = 1 / ΣW
```
（`TextureSampling.ush:148-186`，常量 `BICUBIC_CATMULL_ROM_SAMPLES=5` `:128`）

**b) TSR 的省寄存器变体**（`TSRKernels.ush:355-395`，同权重不同写法，`FinalMultiplier=1`）
`iuv = floor(px-0.5)+1`，`f = px - iuv`；`uv = (1.25 - f²)*f + 0.5`；`t0 = (0.25f² - 0.0625)*(1.125 - 0.5*f².yx)`；`w0=t0 - 2f*t0`、`w3=t0 + 2f*t0`；中心权重 `1 - w0.x - w3.x - w0.y - w3.y`。5 个 UV 相对 `cuv=(iuv-0.5)*InvSize` 排布，权重为 `(w0.x, w3.x, center, w0.y, w3.y)`。在整数对齐时退化为中心 tap（`f=0` → `w0=w3=0`, center=1）——**这就是“静止时不因重采样变糊”的数学保证**。

**c) 使用与保护**

- TAA：`HistoryBufferUV = HistoryScreenPosition * ScreenPosToHistoryBufferUV.xy + zw`，先整体 clamp 到 `HistoryBufferUVMinMax`，再按每个 tap 的 `Samples.UVDir` 只 clamp 需要的方向（`TemporalAA.usf:1840-1881`）。用不到 `FinalMultiplier` 的 TAA 会乘 `Samples.FinalMultiplier`（`:1880`）。
- TSR：每个 tap `fastClamp(SampleUV, PrevHistoryInfo_UVViewportBilinearMin/Max)`（`TSRUpdateHistory.usf:962-975`）；**亮点负值保护**：5 tap 加权和若任一通道 <0（强高亮 ringing），整像素回退到中心 tap(2) 的值，并再把结果 clamp 到 ≥0（`:1029-1055`）。这是移植时必须在 GLSL 保留的鲁棒性分支。
- TSR 的输入当前帧滤波不是 9-tap：质量档默认 `DIM_UPDATE_QUALITY=3`（Epic），`CONFIG_SAMPLES=PLUS_MOVE_FAR` → `CONFIG_SAMPLES_COUNT=5`（`TSRUpdateHistory.usf:38-56, 73-82`），权重也是 `ComputeSampleWeigth`（`TSRKernels.ush:436-454`）：`w = saturate((0.9x² - 1.9)x² + 1.0)`, `x² = saturate(UpscaleFactor² * |Δp|²)`。历史权重与当前权重按 `HistoryHisteresis` 归一（见 4.5）。

**d) 复用级别**：`direct-port`。Maho 已有等价 TaaCatmullRom5（`Plugins/WorldFX/PostProcess/Private/Shaders/KTaaMathGlsl.glsl:51-73`），建议补上 TSR 的“负值回退中心 tap”和“逐 tap 方向 clamp”。

### 4.3 颜色空间、邻域统计与 Clipping

**a) RGB ↔ YCoCg（TAA，系数为 ×4 的整数版）**（`TemporalAA.usf:597-619`）

```
Y  =  1*R + 2*G +  1*B        // 即 4*luma
Co =  2*R + 0*G -  2*B
Cg = -1*R + 2*G -  1*B
逆：Y'=Y/4, Co'=Co/4, Cg'=Cg/4
    R = Y' + Co' - Cg';  G = Y' + Cg';  B = Y' - Co' - Cg'
```
无除法、无损，HDR 也能保持可逆。`AA_YCOCG=1` 时整个 TAA 工作色域都在这套坐标中，`GetSceneColorLuma4` 直接取 `.x`（`TemporalAA.usf:866-912`）。

**b) TAA 邻域方差裁剪**（`TemporalAA.usf:1714-1743`，宏 `HISTORY_CLAMPING_BOX_VARIANCE`）

```
m1 = mean(样本), m2 = mean(样本²)          // 样本数 = AA_SAMPLES（9 或 5）
sigma = sqrt(|m2 - m1²|)                   // 注意 abs，防数值负值
NeighborMin = min(m1 - 1.25*sigma, Filtered)
NeighborMax = max(m1 + 1.25*sigma, Filtered)
```
**1.25σ** 是源码常量；并用当前帧滤波值扩张，避免“当前帧已经被裁掉”。

**c) TAA 的两条默认邻域策略**（避免把“方差裁剪”写成默认行为）

- 默认 `MainUpsampling` High：`AA_HISTORY_CLAMPING_BOX = SAMPLE_DISTANCE`（`TemporalAA.usf:169-173`）。做法：以 `dPP = neighborOffset - dKO`，只有 `dot(dPP,dPP) < DistThreshold²` 的邻居才进 min/max；`DistThreshold = lerp(1.51, 1.3, UpscaleFactor-1)`（`:1744-1781`）。中心始终入选。
- 关闭时间上采样的 Main：默认 `HISTORY_CLAMPING_BOX_MIN_MAX`（`TemporalAA.usf:332-334`），High 用中心 + 上下左右（`:1782-1822`）；`AA_CLIP` 默认 0 → 逐通道 clamp（`:266-269, 1933-1961`）。

**d) AABB 射线裁剪 `HistoryClip`（AA_CLIP=1 时）**（`TemporalAA.usf:644-682, 1938-1955`）

```
BoxMin/BoxMax  = NeighborMin/NeighborMax（目标色=Filtered）
RayOrigin = History
RayDir    = Filtered - History
RayDir    = select(|RayDir| < 1/65536, 1/65536, RayDir)     // 防 0 除/极小方向
InvRayDir = rcp(RayDir)
MinIntersect = (BoxMin - Origin) * InvRayDir
MaxIntersect = (BoxMax - Origin) * InvRayDir
Enter = min(MinIntersect, MaxIntersect)     // 逐个分量取进盒的 t
ClipBlend = max3(Enter.x, Enter.y, Enter.z) // 进入 AABB 的 t（负 = 已在盒内）
History = lerp(History, Filtered, saturate(ClipBlend))
```
这是“沿 History→Filtered 的线段，找它第一次进入 AABB 的参数”，比逐通道 clamp 更紧、方向更一致；`saturate` 把它变成 0..1 的混合因子。`IntersectAABB` 是同一思路的旧版（`:639-654`）。**注意**：`rcp` 对 0 方向做 1/65536 替换是唯一的除零保护；移植到 GLSL 时需确保 1/65536 的符号选择与 UE 一致（`select` 保留 RayDir 的符号，即小于阈值时取负方向也会取 +1/65536 还是原符号？UE 这里直接替换成 +1/65536，丢失方向符号，是其已知近似）。

**e) TSR 的邻域“拒绝”不是方差而是包围盒 + 误差扩张**（`TSRShadingAnalysis.ush:458-590`）

```
FilteredHistory = Blur3x3(HistoryC2)
FilteredInput   = Blur3x3(InputC2)
Min/Max3x3(FilteredInput) -> FilteredBox
ClampError = max( BackbufferQuantizationError,                 // 0.5/1024 ≈ 4.9e-4
                  Blur3x3(min(TotalVariation3x3(|Input0-Input2|), TotalVariation3x3(Input2))),
                  (MaxMin3x3(Input2)) * (FilteringWeight*0.25) )
ClampError += BackbufferQuantizationError
BoxMin = FilteredBoxMin - ClampError; BoxMax = FilteredBoxMax + ClampError
Clamped = fastClamp(FilteredHistory, BoxMin, BoxMax)
BoxSize = MaxMin3x3(Input2)*FilteringWeight + BackbufferQuantizationError*2*FilteringWeight
Delta   = max(|FilteredInput - FilteredHistory|, BoxSize)
RawClampedEnergy = |Clamped - FilteredHistory|
RawFactor        = saturate(1 - RawClampedEnergy * rcp(Delta))
RawRejection     = min3(RawFactor.r,g,b)                        // 三通道取最小 = 最严厉
OutRejectionClampBlend = Min3x3(Median3x3(RawRejection))
FilteredClampedEnergy  = Max3x3(Median3x3(RawClampedEnergy))
OutRejectionBlendFinal = min3( saturate(1 - FilteredClampedEnergy*rcp(Delta)) )
```
其中 `FilteringWeight = 1/(1 + 4*0.5 + 4*0.25) = 1/4`（`TSRShadingAnalysis.ush:22`），`BackbufferQuantizationError = 0.5/1024`（`TSRColorSpace.ush:243-248`）。**核心思想**：裁剪误差必须包含“局部 3x3 方差 + 量化噪声”，否则会把真实细节当噪声裁掉；`Delta` 用 BoxSize 托底避免除以 0 或过度敏感；`min3` 表示“只要一个通道完全被裁就整体拒绝”。

**f) Karis HDR 权重（两者共有，实现不同）**

- TAA：`Luma4(C) = 2G+R+B`，`HdrWeight4 = 1/(Luma4*Exposure + 4)`，`HdrWeightY = 1/(Y*Exposure+4)`（`TemporalAA.usf:623-637`）；用于逐样本权重与最终 history/current 权重（`:2286-2292, :2294-2300` + `WeightedLerpFactors:684-692`）。
- TSR：`HdrWeightY(Luma) = max(1e-4, rcp(Luma*1 + 4))`（`TSRColorSpace.ush:190-238`，`HDR_WEIGHT_SAFE_MIN_VALUE=1e-4` `:53`，`Luma4` `:166-188`）。注意 TSR 用的是 **Luma4 未除以 4 的 4× 亮度**，所以分母常数也是 4；换算到真实 luma 时要同步除以 4，否则权重形状会变。
- TSR 额外有 `LinearToGCS(C)=C/(C+0.17)`（`TSRColorSpace.ush:58-63`）与可逆关系 `GCSToLinear`（`:71-78`）、`GCSToSMCS(G)=G²`（`:101-113`）。这是 TSR 的“感知感知”域：在线性域 `C/(C+0.17)`，在 SMCS 域再平方，即 `(C/(C+0.17))²`（`:135-159`）。**若移植 TSR 的拒绝逻辑，必须连同这套域一起移植**，否则 Delta/RawFactor 的阈值含义全变。

**g) 复用级别**：YCoCg `direct-port`；方差裁剪 `direct-port`（自选是否默认开）；`HistoryClip` `direct-port`；TSR 包围盒拒绝 `adapt-interface`（强依赖 GCS/SMCS、3x3 中值、量化误差与 HDR 域）；Karis 权重 `direct-port`。

### 4.4 Disocclusion / Rejection / 历史置信度衰减

**a) TAA 的判定链（简单、可直接移植）**

```
OffScreen  = max(|HistoryScreenPosition.x|, |HistoryScreenPosition.y|) >= 1.0   // 未乘 w 的 NDC
IgnoreHistory = OffScreen || bCameraCut
// dynamic anti-ghost: 5-tap plus 读 velocity.x>0，历史 alpha 记录“这个像素上帧是动态的”
Dynamic = any(Dynamic_{1,3,4,5,7})
IgnoreHistory |= (!Dynamic && History.Color.a > 0)
…
if (IgnoreHistory) History = Filtered; (alpha=0)
if (bCameraCut) BlendFinal = 1.0
```
（`TemporalAA.usf:2127-2128, 2154-2175, 2282-2289, 2276-2279`；历史 alpha 写回 `:2319-2326`。）

**b) TSR 的判定链（工业级完整版）**

1. **屏幕越界**：`IsOffScreenOrDisoccluded` 用 `max(|ScreenPos.x|,|ScreenPos.y|) >= 1` 判“出屏”，`bIsOffScreen = bCameraCut || outOfBounds`，`bIsDisoccluded = !offScreen && parallaxRejected`（`TSRCommon.ush:428-436`）。
2. **视差遮挡（重投影深度对比）**：历史帧保存每个像素的“最近遮挡体 DeviceZ/hole-filling velocity”打包值，当前帧按速度把当前像素反投到上一帧位置，做 4 个 bilinear 采样；对每个样本：

   ```
   WorldDepth = ConvertFromDeviceZ(PrevDeviceZ)
   WorldDepthError = |WorldDepth - ConvertFromDeviceZ(PrevDeviceZ+DeviceZError)|
   eps = GetDepthPixelRadiusForProjectionType(HistoryClosestWorldDepth)*3.0*2.0 + WorldDepthError
   DepthRejection = saturate(2 - |HistoryClosestWorldDepth - WorldDepth| / eps)
   ParallaxRejectionMask = Σ BilinearWeight * DepthRejection
   bIsParallaxDisocclusion = !offScreen && ParallaxRejectionMask < 0.5
   ```
   （`TSRClosestOccluder.ush:259-289, 330`）。`*3.0` 是“像素深度误差乘子”，`*2.0` 是“半径→直径”。空洞速度匹配时还会把 mask 往上抬（`:300-328`），即“如果上一帧前进的那个速度与当前速度一致，说明只是被遮挡物移开/填充，不算失效”。
3. **着色拒绝（见 4.3e）**，输出 `RejectionBlendFinal` / `RejectionClampBlend`，并写入 `HistoryRejectionTexture` 的 4 通道：
   `(RejectionBlendFinal, DisableHistoryClamp, 255.5/256 - IncreaseValidityMultiplier, BitMask)`（`TSRRejectShading.usf:871-875`），`BitMask` 的 bit0 表示“非视差遮挡”，bit1 表示“历史复活”（`:852-854`）。
4. **历史有效性（validity）与衰减**：
   - 历史 meta 里存 validity，`UpdateHistory` 里按
     `MaxValidity = 1 - WeightClampingRejection * DecreaseValidityMultiplier` 限制上一帧有效性（`TSRUpdateHistory.usf:1128-1132`）；
   - `WeightClampingRejection = 1 - (HistoryRejectionSampleCount / OutputToHistoryFraction²) * HistoryHisteresis`（`TemporalSuperResolution.cpp:3069`，`HistoryRejectionSampleCount` 默认 2.0，`:121-127`）；
   - 被遮挡像素 `DecreaseValidityMultiplier = 255.5/256 - IncreaseValidityMultiplier`，视差遮挡时 `IncreaseValidityMultiplier=0`，即**最大衰减**（`TSRRejectShading.usf:831-833`）；
   - 最终 `OutputValidity = CurrentWeight + PrevWeight`，并量化到 8 bit：`ceil(255*OutputValidity)/255`（`TSRUpdateHistory.usf:1282-1297`）。
5. **camera cut**：CPU 侧直接换成黑 dummy 历史且 `PrevFrameIndex=0`（`TemporalSuperResolution.cpp:3083-3090`），shader 侧 `bIsOffScreen` 为真 → 拒绝/权重全失效（`TSRUpdateHistory.usf:1093, 1115-1116, 1160`）。

**c) TSR 的当前帧“当前样本数”机制**：`HistoryHisteresis = 1/HistorySampleCount`、`HistorySampleCount = MaxHistorySampleCount / OutputToHistoryFraction²`（`TemporalSuperResolution.cpp:3067-3068`）。要复现“16 样本上限”的语义，**必须同时复现“hysteresis 归一化”**：`CurrentWeight = pixelAlignment * histeresis`，`PrevWeight = min(... * (1-blend)/blend, validity)`（`TSRUpdateHistory.usf:1166-1168`）。不这样归一，静止时权重不会收敛到 1/N。

**d) 复用级别**：TAA 的 `IgnoreHistory` 简单组合 `direct-port`；TSR 的视差遮挡（含最近遮挡体纹理、8-bit/16-bit 打包、hole-filling velocity）`adapt-interface`；validity/hysteresis `direct-port`；camera cut 重置 `direct-port`。

### 4.5 静止收敛 vs 运动防拖影：精确权重公式

**a) TAA（指数历史）**

```
BlendFinal = FilteredTemporalWeight * CurrentFrameWeight       // 默认 0.04
BlendFinal = lerp(BlendFinal, 0.2, saturate(Velocity/40))      // 速度补偿：越快越新
BlendFinal = max(BlendFinal, saturate(0.01*LumaHistory / max(|LumaFiltered-LumaHistory|, ~0)))
BlendFinal = bIsResponsiveAAPixel ? 1/4 : BlendFinal
if (bCameraCut) BlendFinal = 1
Weights = WeightedLerpFactors(HistoryWeight, FilterWeight, BlendFinal)
Output = History*W.x + Filtered*W.y
```
（`TemporalAA.usf:2235-2301`；`CurrentFrameWeight` 默认 `.04`，`r.TemporalAACurrentFrameWeight`，`TemporalAA.cpp:40-44`。）

要点：**0.04 不是“8 帧平均”，而是 1/e≈25 帧的指数时间常数**；速度项把它线性推到 0.2；`0.01*Luma/ΔLuma` 只保底“任何像素每帧至少贡献一点”，否则强对比边缘会永久保留旧值；responsive 像素强制 1/4。`WeightedLerpFactors` 是把两个 Karis 权重做归一（`TemporalAA.usf:684-692`，TSR 有同构版本 `TSRCommon.ush:397-415`）。**不要另写 `lerp`**，否则高亮像素会压过正常像素。

**b) TSR（有限样本上限 + hysteresis）**

```
CurrentWeight = InputPixelAlignment * HistoryHisteresis
PrevWeight    = min( CurrentWeight * (1-BlendFactor)/BlendFactor, ClampedPrevHistoryValidity )
PrevWeight    = min( PrevWeight, 1 - CurrentWeight )           // 总权重不超过 1
MaxValidity   = 1 - WeightClampingPixelSpeedAmplitude * saturate(OutputPixelVelocity * InvWeightClampingPixelSpeed)
MaxValidity   = max(MaxValidity, |FilteredLuma - PrevHistoryLuma| / max(FilteredLuma, PrevHistoryLuma))
PrevWeight    = min( PrevWeight, MaxValidity )
```
（`TSRUpdateHistory.usf:1115-1168`；最终混合 `:1256-1294` 用 Karis 权重与 `CommonWeight = SafeRcp(...)`。）

其中运动权重钳制参数由 CPU 算出（`TemporalSuperResolution.cpp:3070-3071`）：

```
WeightClampingPixelSpeedAmplitude = clamp(1 - VelocityWeightClampingSampleCount * HistoryHisteresis, 0, 1)
InvWeightClampingPixelSpeed       = 1 / (VelocityWeightClampingPixelSpeed * OutputToHistoryFraction)
```
默认 `r.TSR.Velocity.WeightClampingSampleCount=4.0`、`...PixelSpeed=1.0`（`TemporalSuperResolution.cpp:285-305`）。含义：**速度达到 1 个 output pixel 时，历史最多再计 4 个样本**，即从 16 样本收敛态被压到 4 样本——这就是“移动时自动变灵、静止时自动变稳”的旋钮。`MinValidityForStability` 是“高对比边缘在运动时哪怕速度钳掉了也至少保留这个比例”的稳定托底（`:1267-1276`）。

**c) 静止/移动的完整分工（可直接照搬的策略）**

| 状态 | TAA | TSR |
|---|---|---|
| 静止、非 cut、历史有效 | 0.04 指数；邻域 clamp 收紧；jitter 8 循环 | 16 样本/hysteresis 1/16；velocity clamp 不触发；validity 满 |
| 慢速相机 | `Velocity/40` 线性提到 0.2 | `MaxValidity` 随速度线性下降 |
| 快速移动物体 | velocity 覆盖相机重投影；`BlendFinal` 直达 0.2 | `PrevWeight` 被 `MaxValidity` 压低；`ReprojectionUpscaleCorrection` 再乘 |
| 出屏 | `IgnoreHistory=true`，BlendFinal 逻辑短接 | `bIsOffScreen`→`SpatialAntiAliasingLerp=1`, `MinRejectionBlendFactor=1`, `KernelInputToHistoryLerp=0` |
| 视差遮挡 | 无（仅动态 anti-ghost） | validity 最大衰减 + 禁止 clamp + 关闭细化核 |
| camera cut | `BlendFinal=1` | 上帧全黑 + off-screen 短路 |

---

## 5. 工业避坑与边界条件

1. **去抖动只能减一次，且只减在“NDC 速度”上。** `Calculate3DVelocity` 减 `TemporalAAJitter.xy/.zw`（`VelocityCommon.ush:11-12`）；TAA/TSR 拿到 velocity 后**不再**减 jitter（`TemporalAA.usf:2106-2112`）。若在 TAA 里对已经去抖动的 NDC 再减一次 jitter，等于制造每帧半像素漂移；若对 `ClipToPrevClip` 的输出再减 jitter（它两端本来就是 NoAA），同理。Vulkan 换算时注意 jitter 的 y 符号与 NDC y 方向绑定（见 3.6）。
2. **`ClipToPrevClip` 与 `ClipToPrevClipWithAA` 不可互换。** TAA/TSR 用 `ClipToPrevClip`（`SceneView.cpp:2812-2818`）；VSM 半透明旧历史才用 WithAA（`SceneView.cpp:2820-2826`，其用途见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:558-566`）。用 WithAA 会把上一帧 jitter 叠进历史 UV。
3. **速度纹理的 0 不是 0 速度。** clear=0（`VelocityRendering.cpp:446`），合法零速度 ≈ 0.5（`Common.ush:2113`）；消费端必须先判 `x>0` 再解码（TAA `:2106-2107`，TSR `:127`）。若初始化纹理为 0.5 作为“0 速度”，会破坏这个 sentinel，导致背景/未覆盖像素被当成“有速度”而错过相机重投影。
4. **静止物体不写速度是正确设计，不是漏渲染。** `PrimitiveHasVelocityForFrame` 在未移动时返回 false（`VelocityRendering.cpp:524-543`）；它的 `bOutputVelocity=false` 只影响“写不写”，相机重投影始终可用。反过来，**移动物体必须有速度**，否则 TAA 的 `VelocityOffset` 会拿起点邻居的速度（前景拉丝）；`AA_CROSS` 的深度膨胀和 TSR 的最近深度膨胀都是为了“边缘取前景速度”，但前提是前景确实写了速度。
5. **首帧/Teleport/CameraCut 三条不同处理，别混。**
   - 首帧：`bPreviousLocalToWorldValid=false` 时用组件传入的 `PreviousTransform`；没有则 prev=now（速度为 0，不会炸出假速度）。`StartFrame` 的“移动后次帧强制重上传”（`RendererScene.cpp:3654-3658`）保证速度在第二帧才真正体现，**跳过这一步会晚一帧**。
   - Teleport：矩阵差巨大，`bOutputVelocity=true` 且速度超出 ±2 会饱和到编码边界；TAA 的 `saturate(Velocity/40)` 只把权重推到 0.2 而不是 1.0（`TemporalAA.usf:2241`），可能留下一帧拖影。若要彻底干净，需要上层显式发 camera cut / 重置历史，不要指望速度本身。
   - CameraCut：`PrimitiveHasVelocityForView` 直接不写速度（`VelocityRendering.cpp:477-481`）；TAA `BlendFinal=1` 且 `IgnoreHistory`（`:2276-2289`）；TSR 用黑 dummy 历史并走 off-screen 短路（`TemporalSuperResolution.cpp:3083-3090`）。**切镜帧不要把它当连续运动帧算速度**。
6. **天空速度靠相机旋转，不靠速度纹理。** `DeviceZ=0` 在无限远投影下是无限远点（`PerspectiveMatrix.h:146-153`），`ClipToPrevClip` 对它只保留旋转；纯平移相机天空速度恰为 0。若为背景“手写 0 速度”会在旋转相机时错误地冻结天空；若给天空写 `(0,0)` 但消费端不判 sentinel，则会解码出 ±2 的假位移。
7. **3x3 深度膨胀的“平面对斜面的误膨胀”。** 只按 `max depth` 选最近会在斜面上把远处邻居速度带过来；UE 用 `DepthVariation > max(DepthDiff*0.25, DeviceZError)` 才膨胀（`TSRDepthVelocityAnalysis.ush:296-307`）。移植时若省掉 `DeviceZError`，在掠射面会看到纹理横向漂移。
8. **打包深度丢失精度。** `PackDepthAndOffset` 的 `asuint(DeviceZ)<<2 & ~0xF` 只保留 [0,1] 正深度、低位 4 bit 被偏移占据（`TSRDepthVelocityAnalysis.ush:256-268`）；不要拿它去比较负值/超远平面或需要亚像素级精度的深度；也不要把它当作通用深度比较器。
9. **YCoCg/方差裁剪“过紧”导致闪烁。** 方差裁剪的 1.25σ 是经验值；若历史被裁得比当前帧空间方差更紧，会持续把历史推向当前帧，表现是高频抖动/闪烁。UE 的缓解是“用当前帧 Filtered 扩张 min/max”（`TemporalAA.usf:1741-1742`）以及默认根本不用方差裁剪（默认 sample-distance/min-max）。**移植时先把方差裁剪做成可选项**，并用静态/移动两套场景量化闪烁率，再决定是否默认开。
10. **AABB 裁剪的射线退化。** `HistoryClip` 对 `|RayDir|<1/65536` 用常数替换，且用 `rcp`；`rcp(0)` 在 GPU 上得到 inf/NaN。GLSL 移植要用 `abs(d)<eps ? copysign(eps,d)` 或等价保护，且最终 `saturate` 必须保留，否则混合因子会越界。
11. **TSR 强高亮负值。** Catmull-Rom 是带负瓣的滤波器，HDR 下 5 tap 加权和可能为负；UE 明确整像素回退中心 tap 并 clamp 到 0（`TSRUpdateHistory.usf:1029-1055`）。省掉这一步在高光边缘会见到黑边/闪点。
12. **权重不要手写 lerp。** TAA/TSR 都用 `WeightedLerpFactors` 做 HDR 权重归一（`TemporalAA.usf:684-692`，`TSRCommon.ush:397-415`）；直接 `lerp(history, current, blend)` 会让 Karis 权重失效、高亮闪烁。
13. **`LastUpdateSceneFrameNumber` 不是“位移标志”。** 它等于当前 `FrameNumber` 只说明“这帧上传过”（`NaniteSceneCommon.ush:39`）；用来判“是否移动”会把长时间未更新的静止实例误判成静止（或反之）。是否移动必须用 `PreviousLocalToWorld` 与 `LocalToWorld` 的矩阵差（CPU：`RendererScene.cpp:3682`；GPU：encoded speed）。
14. **静态实例的 prev 走 `WorldToPreviousWorld` 的近似。** 它假设“实例相对 primitive 不动”；一旦实例自身有位移但没标 `bHasPerInstanceDynamicData`，速度就是错的（`SceneData.ush:1245-1251`）。`bHasPerInstanceDynamicData` 只在 `PerInstancePrevTransform` 数量与实例数一致时成立（`InstancedStaticMesh.cpp:5535-5536`）。
15. **TSR 的 5-tap 当前滤波与 TAA 的 9-tap 不是一回事。** TSR 默认 `UpdateQuality=3` 是 `PLUS_MOVE_FAR`、5 样本（`TSRUpdateHistory.usf:46-56, 73-82`）；TAA 默认 `MainUpsampling` High 是 9 样本（`TemporalAA.usf:169-173`）。对照移植时按目标抗锯齿链路选一个，不要两边各抄一半。
16. **`ScreenVelocityToInputPixelVelocity` 单位换算。** 内部统一用 input pixel 速度（`TSRDepthVelocityAnalysis.ush:190` 等），屏幕 NDC 速度乘该系数得到像素位移；混淆两者会让 `saturate(Velocity/40)` 之类的阈值语义错 1 个分辨率倍数。

---

## 6. 对 MahoEngine2 的落地裁剪建议

前提：Maho 已存在 `Plugins/WorldFX/PostProcess/Private/Shaders/KTaaComputeBody.glsl` / `KTsrComputeBody.glsl` / `KTaaMathGlsl.glsl` / `KPostProcessTsrGlsl.glsl`，约定为 Reverse-Z、Vulkan y-down NDC、速度纹理存 **`PrevUv - CurrUv`（未抖动 UV）**、TAA/TSR 消费端 `HistoryUv = Uv + VelocityUv`；GpuScene 用 `drProject`/`drProjectNoJitter` 并已有 `PackedJitter`。

### 6.1 保留现有约定，只移植 UE 的“数学内核”

1. **速度 ABI**：继续用 `PrevUv - CurrUv` + y-down UV。不要为了“对齐 UE”改成 `Curr - Prev`（会改动所有消费端与已通过的测试）。若要复用 UE 的编码常量，输入先取 `V_ndc = (2*V_uv.x, 2*V_uv.y)`（y-down）即可；`EncodeVelocityToTexture` 的 `0.499*0.5` 偏置、`32767/65535` 中值、符号平方根、`z` 的 16-bit 拆半与 `bHasPixelAnimation` 低位，全部可直接搬 **`Engine/Shaders/Private/Common.ush:2104-2167`**（这是本报告里最值得原样复用的一段）。
2. **sentinel**：速度纹理 clear 必须是 0，且消费端统一 `encoded.x > 0` 判有效（`TemporalAA.usf:2106`）。Maho 的 `KTsr` 已有 `uTsrVelocity` 读入；确认 fallback（1x1 纹理/未写像素）走的是 0，而不是 0.5。
3. **jitter 去抖**：保持 `MotionUv = Prev(WorldClosest) - (Uv - Jitter)` 的现有写法（`KTaaComputeBody.glsl:76-103`），与 UE 的“jittered 重建 + 去 jitter 速度”完全一致；不要在新代码里再减一次。检查每一处 `- Jitter` 只出现一次。
4. **GPU Scene 实例 prev**：如果 Maho 目前只有“primitive 级 previous”，建议补齐与 UE 等价的三种状态：
   - 动态实例：存 payload `PrevLocalToWorld`；
   - 静态实例：`PrevLocalToWorld = LocalToWorld * WorldToPreviousWorld`（`SceneData.ush:1245-1251`）；
   - 未提供 prev 时：prev = next（速度 0），并保留“移动后次帧强制重传”的规则（`RendererScene.cpp:3654-3658`）——否则移动物体晚一帧。
   这属于 `adapt-interface`：`WorldToPreviousWorld` 需要 double 精度计算（`PrimitiveUniformShaderParametersBuilder.h:334-356`），与 Maho 的 DF 矩阵管线一致。

### 6.2 建议按“UE 数学内核”补齐的最小项（按性价比排序）

| 顺序 | 能力 | UE 出处 | 为什么必须 |
|---|---|---|---|
| P0 | `FindClosestDepthOffset` 的打包 max（或等价 5-tap 中心+四邻） | `TSRDepthVelocityAnalysis.ush:256-322` | 当前 KDilate 若只取 3x3 最大深度而没有 `DeviceZError` 门槛，会在斜面过膨胀；补 `DepthVariation > max(DepthDiff*0.25, DeviceZError)` |
| P0 | 深度/速度双线性的“前沿速度”与 `ReprojectionEdge` 衰减 | `TSRDepthVelocityAnalysis.ush:541-600` | 关掉边缘高频抖动 |
| P0 | 5-tap Catmull-Rom 的“负值回退中心 tap” | `TSRUpdateHistory.usf:1029-1055` | HDR 高光黑边/闪点 |
| P0 | `WeightedLerpFactors`（Karis 归一） | `TemporalAA.usf:684-692`；`TSRCommon.ush:397-415` | 现有若用裸 lerp，高亮闪烁 |
| P1 | 视差遮挡的深度对比（`saturate(2 - Δ/eps)`，eps = 像素世界深度半径*3*2 + 深度误差） | `TSRClosestOccluder.ush:259-289, 330` | 现有若只做屏幕越界，几何边缘会有残影 |
| P1 | validity/hysteresis 权重（`CurrentWeight = align*h`, `PrevWeight = min(cur*(1-b)/b, validity)`，`MaxValidity` 随速度线性） | `TSRUpdateHistory.usf:1115-1168`；C++ `TemporalSuperResolution.cpp:3067-3071` | 这是“静止收敛 vs 运动防拖影”的唯一正确旋钮；与 UE 的 16 样本语义等价 |
| P1 | 方差裁剪 1.25σ + 用当前帧扩张；AABB 射线裁剪 | `TemporalAA.usf:1714-1743, 644-682, 1933-1961` | 可选配置；可显著抑制动态场景拖影，但需实测 |
| P2 | 3x3 中值 + 误差扩张的包围盒拒绝（含 `FilteringWeight=1/4`、量化误差 0.5/1024） | `TSRShadingAnalysis.ush:458-590` | 完整 TSR 才有；Maho 若不做 shading rejection 可跳过 |
| P2 | GCS/SMCS、Moire/flickering、thin geometry、resurrection、reprojection field、wave butterfly、LDS spill | `TSRColorSpace.ush`、`TSRShadingAnalysis.ush`、`TSRDetectThinGeometry.usf`、`TSRRejectShading.usf`、`TSRKernels.ush:89-350` | **明确不移植**：依赖多 pass 场（guide/rejection/atomic texture）与 RP 级数据流，收益/成本比在 Maho 当前规模不成立 |
| P2 | TSR 的 history 200% 分辨率、R11G11B10、异步计算 | `TemporalSuperResolution.cpp:52-76, 256-263` | 不移植，Maho 当前目标分辨率/带宽不同 |

### 6.3 不建议照搬的重度耦合

- **UE 的多 Pass TSR 场**（`TSRDecimateHistory`/`TSRRejectShading` 的 `HistoryGuide`/`HistoryRejection`/`ReprojectionField`/`ClosestDepth` 纹理数组、`PrevAtomicTextureArray`、`FScreenTransform` 参数组）——Maho 的 TSR 是单 pass GLSL，若强行对齐需要引入整套中间资源与 tile 调度。按 6.2 的 P0/P1 做**单 pass 等价**即可。
- **`DIM_UPDATE_QUALITY` 的多档编译**、**16-bit VALU 成对向量化（`dpv_*`）**、**wave butterfly 广播**——性能优化层，等机制正确后再做。
- **YCoCg 的 `×4` 整数版** 与 Maho 现有 `TaaYCoCgFromRgb`（已除以 4 的标准版）不同；Maho 保持标准版即可，但**阈值（1.25σ）不受影响**。若移植 TSR 的 Karis（Luma4 未除 4），必须记住 4× 缩放。

### 6.4 验收建议（独立实测，不轻信自述）

1. **编码往返单测**：对 `V ∈ {0, ±1e-4, ±0.01, ±1, ±1.9, ±2, ±3}` 断言 encode→decode 误差在编码分辨率内；断言 `E.x==0` 的 sentinel 不被 decode 成功消费；断言 `z` 的位模式经 16-bit 拆半后与原 float 的 bit 一致（除最低位被 pixel-animation 占用外）。
2. **符号单测**：给固定相机与 +1px 平移的物体，断言存储速度与 `PrevUv - CurrUv` 一致、历史 UV 恰好落回上帧位置（误差 < 1e-4 像素）。这是抓“x 符号翻转”的最有效测试。
3. **膨胀单测**：构造“前景 0.9 / 背景 0.1”的 3x3 深度块，断言边缘像素取到前景速度；构造线性斜面（中心 0.5，邻居 0.49/0.51），断言**不**膨胀（`DeviceZError` 门槛生效）。两个断言必须同时通过，否则门槛写错。
4. **Clipping 单测**：历史 = 10，邻域 max = 4，断言 clamp 后 ≤4；历史 = 2、min=3，断言 clamp 到 3；`HistoryClip` 的 t 对 |RayDir|≈0 返回可预期的 0/1 而不是 NaN。
5. **收敛/防拖影双测**：静止 8/11 相位 jitter 下统计残差随帧衰减，与解析 `(1 - 0.04·F)^N`（TAA）或 `1/N` hysteresis（TSR）对齐；移动 1 像素/帧的单色方块上断言无拖影（背景残差 < 1 LSB）；相机旋转时天空区域速度非 0 且与 `ClipToPrevClip` 解析值一致。
6. **Teleport/CameraCut**：断言 cut 帧历史被忽略/清空；断言 teleport 后一帧内物体无残留。

---

### 附：本报告涉及的关键文件（均相对 `Engine/`）

| 主题 | 文件 |
|---|---|
| 上一帧变换 CPU 追踪 | `Source/Runtime/Renderer/Private/ScenePrivate.h`（:2752-2859）、`Source/Runtime/Renderer/Private/RendererScene.cpp`（:3642-3689, 4996-5025, 6778-6782）、`Source/Runtime/Renderer/Private/GPUScene.cpp`（:335, 543, 1356-1387, 1441-1461, 1663） |
| GpuScene 解码 | `Shaders/Private/SceneData.ush`（:90-147, 244-279, 397-402, 1124-1266）、`Shaders/Private/Nanite/NaniteSceneCommon.ush`（:31-42） |
| 速度 pass | `Source/Runtime/Renderer/Private/VelocityRendering.cpp`、`Shaders/Private/VelocityShader.usf`、`Shaders/Private/VelocityCommon.ush`、`Shaders/Private/Common.ush`（:253-267, 2099-2167） |
| Nanite/BasePass 速度 | `Shaders/Private/Nanite/NaniteVertexDeformation.ush`、`NaniteDepthExport.usf`、`NaniteExportGBuffer.usf`、`Shaders/Private/BasePassPixelShader.usf`（:1289-1308） |
| 相机重投影 | `Source/Runtime/Engine/Private/SceneView.cpp`（:2812-2834）、`Source/Runtime/Engine/Public/SceneView.h`（:366-370） |
| TAA | `Shaders/Private/TemporalAA.usf`、`Shaders/Private/TextureSampling.ush`、`Source/Runtime/Renderer/Private/PostProcess/TemporalAA.cpp` |
| TSR 深度/速度 | `Shaders/Private/TemporalSuperResolution/TSRDepthVelocityAnalysis.ush`、`TSRDilateVelocity.usf`、`TSRKernels.ush`、`TSRClosestOccluder.ush` |
| TSR 拒绝/更新 | `TSRShadingAnalysis.ush`、`TSRRejectShading.usf`、`TSRUpdateHistory.usf`、`TSRColorSpace.ush`、`TSRCommon.ush`、`Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp` |
