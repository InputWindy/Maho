# GPU Skinning & Foliage Wind WPO → Visibility / Depth / MotionVector / VSM Dynamic Slice（UE 5.6 工业实践蒸馏）

> 目标工程：MahoEngine2。本文只读研究 UE 5.6 的三个源码根，所有 UE 出处均写作 `Engine/...:行号`；不含本机绝对路径、用户名、仓库目录名或本机工作区信息。行号对应研究时的语料版本。

## 1. 工业实践总览与 UE 5.6 模块入口索引

### 1.0 先校正五个容易“凭记忆写错”的名字

1. **`SimpleGrassWind` 在本次三个源码根中不是一段可读 HLSL。** 在 `Engine/Source`、`Engine/Plugins`、`Engine/Shaders` 的文本检索里没有它的实现；它是材质函数资产，核心公式不在代码文本中。本文不会为它编造“多频正弦 + Gust”公式。可以严格追溯的工业实现是：SpeedTree 风场（多相位 `Oscillate`、`Turbulence`、CPU Gust、`GlobalWind`、`BranchWind`、`LeafWind`）以及材质 WPO 的当前帧/上一帧骨架（`MaterialTemplate.ush`）。
2. **不存在名为 `bCacheAsStatic` 的成员。** 实际状态是 CPU 侧 `TArray<bool> CachePrimitiveAsDynamic`（按 PersistentPrimitiveIndex 索引）与 shader 侧逐视图/逐实例动态位；判断函数是 `ShouldCacheInstanceAsStatic`。`bShouldCacheAsStatic` 只是 `VirtualShadowMapCacheInvalidation.ush` 内的局部变量。见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:46-101`、`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.h:505-513`。
3. **不存在名为 `bHasDeformation` 的 VSM 字段。** 实际机制是 `PrimitiveSceneProxy::HasDeformableMesh()` 触发失效，加上材质 WPO 标志 `PRIMITIVE_SCENE_DATA_FLAG_EVALUATE_WORLD_POSITION_OFFSET` 与 `bAllowWPO` 决定实例必须走动态页。见 `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:1150-1181`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:11-43`、`:79-101`。
4. **任务里写的 `VirtualShadowMapCacheInvalidation.usf` 不存在；实际文件是 `VirtualShadowMapCacheInvalidation.ush`。** GPU 侧另有 `VirtualShadowMapCacheGPUInvalidation.usf`，其作用是对 GPU 上报的实例范围强制失效动态页。见 `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush:41-155`、`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheGPUInvalidation.usf:168-192`。
5. **GPU 蒙皮不是“每个 pass 在 VS 里重新蒙皮”，而是选项 A（inline VS）与选项 B（compute 缓存）并存。** compute 路径把位置、前帧位置、切线写进 GPU buffer，后续深度、速度、阴影、BasePass 共同复用；inline 路径直接由 `GpuSkinVertexFactory.ush` 的 `SkinPosition`/`SkinTangents` 完成。见 `Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:13-21`、`Engine/Shaders/Private/GpuSkinVertexFactory.ush:571-620`、`Engine/Shaders/Private/GpuSkinVertexFactory.ush:622-751`。

### 1.1 GPU 蒙皮缓存入口

| 职责 | UE 文件与关键行 |
|---|---|
| 公共契约、4/8 influence、256 bones、内存控制 | `Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:8-21`、`:110-120`、`:136-164` |
| 双位置 buffer、切线 buffer、内存大小 | `Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:208-216`；`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:391-424`、`:426-532` |
| 当前/前帧骨矩阵双缓冲与 revision 保护 | `Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:246-318`；`Engine/Source/Runtime/Engine/Private/GPUSkinVertexFactory.cpp:357-428` |
| 3x4 压缩矩阵布局 | `Engine/Source/Runtime/Engine/Public/Matrix3x4.h:8-15`；`Engine/Source/Runtime/Engine/Private/Matrix3x4.cpp:5-24` |
| compute skinning 主 shader | `Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:177-200`、`:220-262`、`:344-365` |
| 权重/索引解包、4/8 influence 矩阵融合、无限 influence | `Engine/Shaders/Private/GpuSkinCommon.ush:137-166`、`:171-241`、`:243-288` |
| 前帧位置计算与复用 | `Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:1867-1907`、`:2097-2138`；`Engine/Shaders/Private/LocalVertexFactory.ush:184-203`、`:1231-1270` |
| CPU 侧每帧骨矩阵、前一帧骨矩阵、缺失 fallback | `Engine/Source/Runtime/Engine/Private/SkeletalRenderGPUSkin.cpp:829-875`、`:887-1000` |
| compute 切线重建（可选） | `Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:1461-1508`、`:1518-1615`；`Engine/Shaders/Private/RecomputeTangentsPerTrianglePass.usf:100-179`、`Engine/Shaders/Private/RecomputeTangentsPerVertexPass.usf:127-186` |

### 1.2 材质 WPO 与风场入口

| 职责 | UE 文件与关键行 |
|---|---|
| WPO 当前帧/上一帧 wrapper、clamp | `Engine/Shaders/Private/MaterialTemplate.ush:3990-4048` |
| 材质当前/上一帧参数重新求值（共享位置字段） | `Engine/Shaders/Private/MaterialTemplate.ush:1060-1104` |
| 上一帧 WPO 也是在材质编译期生成的 | `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:1936-1947`、`:5708-5762`、`:17016-17017` |
| `PreviousFrameSwitch` 节点语义 | `Engine/Source/Runtime/Engine/Private/Materials/MaterialExpressions.cpp:9119-9126` |
| 材质世界/实例空间变换的上一帧版本 | `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:11262-11278` |
| SpeedTree 当前/上一帧风参数结构 | `Engine/Shaders/Private/SpeedTreeCommon.ush:12-85`、`Engine/Source/Runtime/Engine/Public/SpeedTreeWind.h:334-374` |
| SpeedTree 波形、相位、Gust、分支/叶片 | `Engine/Shaders/Private/SpeedTreeCommon.ush:143-164`、`:223-253`、`:263-334`、`:344-400`、`:406-435`、`:560-584`、`:590-655`、`:661-728`、`:767-804` |
| CPU Gust 与上一帧风参数历史 | `Engine/Source/Runtime/Engine/Private/SpeedTreeWind.cpp:157-174`、`:544-584`；`Engine/Source/Runtime/Engine/Public/SpeedTreeWind.h:79-138`、`:325-326` |
| `GetSpeedTreeVertexOffset` 当前/前帧选择 | `Engine/Shaders/Private/MaterialTemplate.ush:2823-2998` |
| SpeedTree 节点只在上一帧求值且用户显式要求 “Accurate Wind Velocities” 时计算上一帧 | `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:16305-16325` |

### 1.3 可见性 / 深度 / MotionVector 消费入口

| 职责 | UE 文件与关键行 |
|---|---|
| 深度 pass 只消费当前 WPO | `Engine/Shaders/Private/DepthOnlyVertexShader.usf:44-61` |
| 阴影深度 pass 只消费当前 WPO | `Engine/Shaders/Private/ShadowDepthVertexShader.usf:193-204` |
| BasePass 当前 WPO 与独立与写入的 velocity 前帧位置 | `Engine/Shaders/Private/BasePassVertexShader.usf:43-57`、`:229-246` |
| 专用 Velocity pass 的当前/前帧 WPO | `Engine/Shaders/Private/VelocityShader.usf:55-93` |
| 3D velocity 的 jitter 消去与深度差 | `Engine/Shaders/Private/VelocityCommon.ush:9-22` |
| BasePass 里由 `PrevScreenPosition` 写入 velocity | `Engine/Shaders/Private/BasePassPixelShader.usf:1289-1308` |
| 蒙皮 VF 的当前/前帧世界位置 | `Engine/Shaders/Private/GpuSkinVertexFactory.ush:821-824`、`:917-921` |
| Nanite 当前/前帧 WPO 与局部变形 | `Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:405-433`、`:517-538`、`:687-716` |
| Nanite WPO 的 velocity 必须由 BasePass 重算 | `Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:121-134`；`Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:393-397` |
| Nanite 屏幕空间重心插值前帧局部位置 | `Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:456-519`；`Engine/Shaders/Private/Nanite/NaniteVertexFactory.ush:704-716` |

### 1.4 VSM 动态/静态切片入口

| 职责 | UE 文件与关键行 |
|---|---|
| 静态/动态分类、WPO 是否允许 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:11-43`、`:79-101` |
| 逐实例失效与动态/静态 flag 选择 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush:41-155` |
| 物理页的 10 位扩展状态与四通道 dirty | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:12-51`、`:59-67`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageOverlap.ush:379-434` |
| 静态切片 1、合并目标切片 0、Pool 大小 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:680-748` |
| 新页、动态页/静态页清页与重建 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:782-821`、`:868-892`、`:897-930` |
| 静态 + 动态深度合并 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:740-747` |
| 变形网格强制失效 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:1150-1181` |
| 图元动态化与 100 帧后回归静态 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:97-101`、`:1589-1669` |
| WPO 的 AABB 扩张 | `Engine/Source/Runtime/Engine/Private/InstanceData/InstanceDataManager.cpp:31-56`、`:609-633`；`Engine/Source/Runtime/Engine/Private/InstanceData/InstanceDataUpdateUtils.h:256-268` |
| WPO 位移上限 clamp | `Engine/Shaders/Private/MaterialTemplate.ush:4003-4010`；`Engine/Source/Runtime/Engine/Private/StaticMeshSceneProxy.cpp:398-431` |
| WPO 距离阈值失效 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:230-239`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:390-410` |

### 1.5 一句话总架构

CPU 先维护两帧骨矩阵（按 revision 选 buffer）、两帧实例变换和两帧风场参数；GPU 蒙皮把当前/前帧顶点位置与切线写入缓存，材质 WPO 再在顶点阶段分别用 current/previous 参数求值；**可见性/阴影/深度只写当前帧 WPO，MotionVector 必须同时使用当前变形位置与上一帧变形位置；VSM 把所有 WPO/蒙皮实例强制归入动态页，静态页只承担真正不产生形变的背景，动态背景页在每帧从静态切片复制后叠加动态绘制并按 `max` 合并。**

## 2. 核心架构、管线阶段与数据流图（ASCII）

```text
┌──────────────────────────── CPU / Render Thread ────────────────────────────┐
│  Animation / DCC runtime                                                   │
│    BoneBuffer[0..1]  (FMatrix3x4, 3 rows × 4 floats)                       │
│      CurrentRevision / PreviousRevision / CurrentBuffer                   │
│    Instance: LocalToWorld, PrevLocalToWorld                               │
│    Wind: current 19×float4, previous 19×float4 (SpeedTreeData)            │
└────────────────────────────────────────────────────────────────────────────┘
                                    │
                    ┌───────────────┴────────────────┐
                    ▼                                ▼
      ┌──────────────────────────┐      ┌──────────────────────────────┐
      │ Inline GPU Skin VF       │      │ GPUSkinCache Compute         │
      │ GpuSkinVertexFactory.ush │      │ [numthreads(64,1,1)]         │
      │ current/prev bone matrix │      │ 4/8 influences + extra       │
      │ vertex fetch + skin      │      │ posCurrent + posPrev + tang  │
      └──────────────┬───────────┘      └──────────────┬───────────────┘
                     │                                 │
                     └───────────────┬─────────────────┘
                                     ▼
                       ┌────────────────────────────────┐
                       │ LocalDeformedVertexPair        │
                       │  P_cur  = skin/static + WPO(t) │
                       │  P_prev = skin/static + WPO(t-1)│
                       │  T_cur  = basis(current)       │
                       └───────┬───────────────┬────────┘
                               │               │
             ┌─────────────────▼──────┐   ┌────▼─────────────────────────┐
             │ Depth / Shadow / VSM   │   │ BasePass / Velocity          │
             │ current WPO only       │   │ current WPO + previous WPO   │
             │ current tangent basis  │   │ CurrClip / PrevClip          │
             └─────────────┬──────────┘   └────┬─────────────────────────┘
                           │                    │
                           ▼                    ▼
                 ┌──────────────────┐   ┌──────────────────────────────┐
                 │ VSM demand/page  │   │ SceneVelocity (jitter-free)  │
                 │ classification   │   │ UE: CurrUv - PrevUv          │
                 │ WPO/skin -> dyn  │   │ Maho: PrevUv - CurrUv        │
                 └────────┬─────────┘   └──────────────┬───────────────┘
                          │                            │
                          ▼                            ▼
             ┌───────────────────────────┐   ┌────────────────────────────┐
             │ Slice1: static background │   │ TAA/TSR history reproject  │
             │ Slice0: dynamic + merge   │   │ (PrevUv = Uv + VelocityUv) │
             │ merge: max(slice0,slice1) │   └────────────────────────────┘
             └───────────────────────────┘
```

数据流中的三个“二选一”必须区分清楚：

1. **骨骼有两套双缓冲**：CPU 骨矩阵双缓冲 `BoneBuffer[2]`；GPU skin cache 的输出位置双缓冲 `PositionBuffers[2]`。两者不是同一个缓冲。
2. **任意 WPO 不保存“变形后位置历史”**。UE 在上一帧参数下**重新求值**材质 WPO，而不是把上一帧 WPO 后的顶点位置缓存下来；需要持久化的是骨矩阵、实例变换、风参数等输入。见 `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:1936-1947` 与 `:5708-5762`。
3. **阴影只看当前帧 WPO**。`DepthOnlyVertexShader.usf` 与 `ShadowDepthVertexShader.usf` 没有调用上一帧 WPO；因此 VSM 不需要上一帧 WPO，但必须知道当前 WPO 实例不能进静态缓存。见 `Engine/Shaders/Private/DepthOnlyVertexShader.usf:44-61`、`Engine/Shaders/Private/ShadowDepthVertexShader.usf:193-204`。

## 3. 数据结构、GPU Buffer 布局与同步

### 3.1 骨矩阵：48 B 的 3x4 `float3x4`

CPU 侧：

```cpp
// FMatrix3x4: 16-byte aligned, 48 bytes
struct FMatrix3x4 { float M[3][4]; };
```

- `FMatrix3x4` 只有 3 行，每行 4 个 float，整体 48 B，16 字节对齐。`Engine/Source/Runtime/Engine/Public/Matrix3x4.h:8-15`。
- 上传前把 UE 的 `FMatrix44f` 转置成 `FMatrix3x4`，SIMD 路径按列交错存储；标量路径调用 `To3x4MatrixTranspose`。`Engine/Source/Runtime/Engine/Private/GPUSkinVertexFactory.cpp:403-425`、`Engine/Source/Runtime/Engine/Private/Matrix3x4.cpp:5-24`。
- **不要把它按“普通 row-major FMatrix”理解**。对 CPU 的 row-vector `FMatrix44f` 而言，写进 GPU 的 3x4 是转置形式：shader 中每一行对应输出 x/y/z，平移位于每行第 4 个 float；shader 用 `mul(Matrix, float4(Position, 1))`。见 `Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:177-185`、`Engine/Shaders/Private/GpuSkinCommon.ush:216-241`。
- 每个 bone 读取 3 个 `float4`：`BoneMatrices[In*3 + 0..2]`，再构造 `FBoneMatrix`。`Engine/Shaders/Private/GpuSkinCommon.ush:216-221`。
- 256 bones 上限来自“用 8-bit 索引”这一代设计；现代路径还可走 16-bit bone index 与 unlimited influence。`Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:110-120`、`Engine/Shaders/Private/GpuSkinCommon.ush:137-166`、`:243-288`。

### 3.2 GPU Skin Cache 输入与输出布局

输入：

- **Position**：`Buffer<float>` 中每顶点 3 个 float，`PositionInputBuffer[InputOffset*3 + 0..2]`。`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:233-235`。
- **Tangent**：`Buffer<SNORM float4>`，每顶点 2 个 float4（`TangentX`、`TangentZ`），`TangentInputBuffer[2*VertexIndex + GPUSKIN_VB_OFFSET_TANGENT_X/Z]`；`TangentZ.w` 是切线基行列式符号。`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:160-161`、`Engine/Shaders/Private/GpuSkinCommon.ush:23-24`。
- **Weight/Index stream**：`InputWeightStream` 是 `Buffer<uint>`；索引是 4×U8 或 2×U16，权重是 4×U8N 或 2×U16N；额外影响可再读第二组。`Engine/Shaders/Private/GpuSkinCommon.ush:137-214`。
- **Unlimited influence**：`InputWeightIndexSize` 低 8 位是索引字节宽，高 8 位是权重字节宽；`InputWeightLookupStream[InputOffset]` 的低 8 位是影响数、 高位是流偏移。`Engine/Shaders/Private/GpuSkinCommon.ush:243-288`。

输出：

- **Position**：`PositionStride = 4`，每个顶点 3 个 float（12 B）；声明 `PositionStride * NumVertices * 3 * (bPositionPrevious ? 2 : 1)`，即前帧存在时两个位置 buffer。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:391-424`、`:443-450`。
- **Tangent**：每顶点 2 个 packed float4，X 在 offset 0、Z 在 offset 1；Z.w 保留符号。`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:360-365`；`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:452-466`。
- **输入/输出顶点映射**：`InputOffset = InputStreamStart + VertexIndex`；`OutputOffset = SkinCacheStart + VertexIndex`；权重偏移为 `InputWeightStart + VertexIndex * (InputWeightStride/4)`。`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:198-203`。
- **线程组**：`[numthreads(64,1,1)]`；CPU 用 `ceil(NumVertices/64)`，并对最后一个 group 做 `VertexIndex >= NumVertices` 早退。`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:187-200`；`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:2097-2136`。

### 3.3 当前/前帧位置的状态机

CPU 侧每个 section 有：

- `FSkinCacheRWBuffer* PositionBuffer` 与 `PreviousPositionBuffer`；指针为空时上一帧位置 SRV 退回当前 SRV。
- 两个位置槽的内容键不是“帧号”，而是 **`(BoneBuffer pointer, RevisionNumber)`**；`FRWBufferTracker::Find` 只在该 bone buffer 指针与 revision 同时匹配时复用。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:558-569`。
- 新 skeleton 数据到来时，先找当前，再找前帧；若当前槽与前帧槽相同或缺失，用 `AllocateUnused` 分配另一个槽，并设置 `Position`/`PositionPrevious` dispatch flag。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:1867-1907`。
- 两个槽实际上是 2 个独立 `FSkinCacheRWBuffer`，对应 `PositionBuffers[NUM_BUFFERS]`，编译期常量 `NUM_BUFFERS = 2`。`Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:208-216`、`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:523-531`。
- 这不是简单“每帧盲 ping-pong”：它是**按 revision 内容寻址的双槽复用**。如果当前 revision 与前帧 revision 相同，可以避免重复蒙皮；但若两者必须同时存在，必须保证指针不同。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:1907` 有 `check(PreviousPositionBuffer != PositionBuffer)`。

CPU 骨矩阵双缓冲：

- `BoneBuffer[2]`、`CurrentBuffer`、`CurrentRevisionNumber`、`PreviousRevisionNumber`。
- `SetRevisionNumbers` 翻转 `CurrentBuffer`，并把上帧 revision 保存；写入时当前/前帧各写一个 slot。`Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:280-290`；`Engine/Source/Runtime/Engine/Private/SkeletalRenderGPUSkin.cpp:859-868`。
- `GetBoneBufferForReading(true)` 在上一帧 buffer 未分配时**退回当前帧**；这正是首帧“无历史”时的安全行为。`Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:257-273`。
- `GetPreviousForRead` 还保护 revision 跳变：只有 `CurrentRevisionNumber - PreviousRevisionNumber <= 1` 才相信前帧，否则退回当前。`Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:308-318`。
- 初始化/重建 entry 重建时，上一帧 revision 与 bone buffer 指针要对齐，否则 Find 会误判过期。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:596-609`、`:2514-2517`。

首帧与暂停：

- CPU 在无上一帧骨矩阵时，把 `PreviousRevisionNumber` 设成当前 revision，并只分配当前 bone buffer；读取上一帧时自动返回当前骨架。`Engine/Source/Runtime/Engine/Private/SkeletalRenderGPUSkin.cpp:905-912`、`Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:246-273`。
- 顶点端只有 `ResolvedView.FrameCounter == BoneUpdatedFrameNumber` 且 `WorldIsPaused == 0` 时才拿 prev bone matrix，否则当前/前帧位置相同，首帧与暂停帧速度为 0。`Engine/Shaders/Private/GpuSkinVertexFactory.ush:607-617`。
- GPU 缓存 pass-through 路径也用 `FrameCounter == GPUSkinPassThroughVFLooseParameters.FrameNumber` 做同样的陈旧数据保护；不满足时 `PrevLocalPosition = Input.Position`。`Engine/Shaders/Private/LocalVertexFactory.ush:1236-1247`；`Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:748-753`。

### 3.4 材质 WPO 的当前/上一帧参数

- 材质编译对每个 WPO 属性只生成一次；**若存在当前 WPO，才会额外编译一份 `CompiledMP_PrevWorldPositionOffset`**，并把 `SF_Vertex`、`bUsePreviousFrameTime=true` 传下去。`Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:1943-1947`。
- 上一帧求值时，`Time` 用 `View.PrevFrameGameTime`；`RealTime` 用 `View.PrevFrameRealTime`；而 **`DeltaTime` 明确仍返回当前帧的 DeltaTime**，因为它的设计用途是“在 `PreviousFrameSwitch` 里手写上一帧位置，同时用当前 dt 构造向量”。`Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:5708-5762`。
- 上一帧 `WorldPositionOffset` 的变换使用 `PrevPreViewTranslation` 与上一帧矩阵的 `DFFastToTranslatedWorld` 版本；当前帧使用当前矩阵。`Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:11262-11278`。
- `PreviousFrameSwitch` 是编译期开关：当前帧编译 `CurrentFrame`，上一帧编译 `PreviousFrame`。它的说明直接写明用途是“为 WPO 帧间变化生成 motion vector”。`Engine/Source/Runtime/Engine/Private/Materials/MaterialExpressions.cpp:9119-9126`。
- `GetPrevPositionPrimitiveSpace`/`GetPrevPositionInstanceSpace` 并不是从“上一帧位置属性”单独读取：在上一帧编译时，`Parameters.PositionPrimitiveSpace` 已经由上一帧 `VertexFactoryGetPreviousWorldPosition` 注入。`Engine/Shaders/Private/MaterialTemplate.ush:1067-1104`。
- 材质 shader 的上一帧 wrapper `GetMaterialPreviousWorldPositionOffset` 与当前 wrapper 走同一个 `ShouldEnableWorldPositionOffset` 判定和同一个 `ClampWorldPositionOffset`。`Engine/Shaders/Private/MaterialTemplate.ush:4003-4048`。

**因此 WPO 的工业数据布局是“输入历史”，不是“输出位置历史”**：骨矩阵、实例前后矩阵、风场前后参数、时间/DeltaTime 被双份保存；WPO 输入可重新求值。

### 3.5 风场参数

- `FSpeedTreeData` 有 19 个 `float4`：WindVector、WindGlobal、WindBranch、Twitch、Whip、BranchAnchor、Adherences、Turbulences、两组 Leaf 的 Ripple/Tumble/Twitch、FrondRipple、RollingBranch、RollingLeafAndDirection、RollingNoise、WindAnimation。`Engine/Shaders/Private/SpeedTreeCommon.ush:12-33`。
- `GetCurrentSpeedTreeData` 与 `GetPreviousSpeedTreeData` 逐字段拷贝 current/`Prev` 两套值。`Engine/Shaders/Private/SpeedTreeCommon.ush:35-85`。
- UBO 侧同样有 current 19 个与 `PrevWind*` 19 个；其结构声明见 `Engine/Source/Runtime/Engine/Public/SpeedTreeWind.h:334-374`。
- CPU 每帧把 `m_afShaderTable` 当前区复制到 previous 区，再 Advance 当前风场；因此上一帧风参数不是 shader 自行反推的。`Engine/Source/Runtime/Engine/Private/SpeedTreeWind.cpp:157-174`。
- SpeedTree 节点只在 `bCompilingPreviousFrame && bAccurateWindVelocities` 时才把“上一帧版本”送进 shader；否则上一帧直接使用当前风场。`Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:16322-16325`。

### 3.6 同步与资源转换

- `FSkinCacheRWBuffer` 记录 `AccessState` 与 `LastTransitionFence`；同一 fence 只做一次 transition。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:363-388`。
- `DispatchPassSetup` 收集 current/previous position、tangent、intermediate tangent 的 `Skinning.Write`/`FinalRead` 过渡，以及 recompute tangent 的 read/write。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:1839-1843`、`:1885-1905`、`:1919-1932`。
- `DispatchPassExecute` 在 `BeginUAVOverlap`/`EndUAVOverlap` 内执行 skinning；按 shader index 排序，尽量少切换 pipeline state。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:2013-2020`、`:2032-2033`、`:2054-2070`、`:2097-2147`。
- 同一 dispatch 内先执行上一帧位置 pass，再执行当前帧 pass；两者都写 tangent，当前 pass 的 tangent 最后覆盖。必须保持这个顺序。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:2102-2138`。
- VSM 的 CPU 失效是延迟到 GPU 页请求表：`InvalidateInstancePages` 用 `InterlockedOr` 往 `OutPageRequestFlags` 写 `INVALIDATE_DYNAMIC/STATIC`，下一次物理页更新才消费，因为“未在本帧 requested 的页不在 page table 里但仍必须失效”。`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush:137-141`。
- VSM 清页/合并只对 requested + dirty 的页执行；未引用页保留 flags；`VSM_EXTENDED_FLAG_UNREFERENCED` 时跳过渲染相关任务。`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:282-304`、`:791-821`。

## 4. 可复用数学与算法清单

> 标签含义：`direct-port` = 剥离 UE 运行时接口后可逐字复用数学/判定；`adapt-interface` = 数学正确但需要接本项目的 VertexFactory/Material/GpuScene/VSM 数据结构；`reference-only` = 只作结构参考，不建议搬整套实现。

| # | 机制 | 精确出处 | 公式/保护 | 复用标签 |
|---|---|---|---|---|
| 1 | 4/8-influence 线性混合蒙皮 | `Engine/Shaders/Private/GpuSkinCommon.ush:224-241` | `M = Σ w_i M_i`（含平移行），`p' = M · [p,1]ᵀ`；`GPUSKIN_USE_EXTRA_INFLUENCES` 再叠加第二组 4 个影响。无运行时权重重归一化。 | `direct-port` |
| 2 | 位置/切线统一变换 | `Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:177-185`、`:344-365`；`Engine/Shaders/Private/GpuSkinVertexFactory.ush:736-743` | `p' = M·[p,1]`；`tX'=n(M3×3·tX)`，`tZ'=n(M3×3·tZ)`，`tY'=n(cross(tZ',tX')·sign)`。 | `direct-port` |
| 3 | Morph 后 Gram-Schmidt | `Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:240-249`；`Engine/Shaders/Private/GpuSkinVertexFactory.ush:723-731` | `n'=n(n+Δn)`；`t'=n(t - (t·n')n')`。先重建法线，再把切线对法线去投影。 | `direct-port` |
| 4 | 重度变形下切线重建与退化保护 | `Engine/Shaders/Private/RecomputeTangentsPerTrianglePass.usf:111-153`；`Engine/Shaders/Private/RecomputeTangentsPerVertexPass.usf:127-186` | `N=cross(EdgeB,EdgeA)`；`length²(N) < 1e-6` 判退化；UV `cp = uvA.y*uvB.x - uvA.x*uvB.y`，`abs(cp)<1e-6` 时用 `FindPerpendicularTo(N)`；三角贡献按角加权、整数 atomic 累加；per-vertex 归一化后可选 `tX = n(tX - (tX·tZ)tZ)`。 | `adapt-interface` |
| 5 | 当前/前帧速度 | `Engine/Shaders/Private/VelocityCommon.ush:9-22`；`Engine/Shaders/Private/VelocityShader.usf:73-93`；`Engine/Shaders/Private/BasePassPixelShader.usf:1289-1308` | UE：`S = clip.xy/w - jitterCurr`，`Sprev = prevClip.xy/w - jitterPrev`，`V = S - Sprev`，并带 `DeviceZ - PrevDeviceZ`。当前/前帧 clip 分别用 `TranslatedWorldToClip` 与 `PrevTranslatedWorldToClip`。 | `adapt-interface`（Maho 符号相反） |
| 6 | 速度纹理编码（可选） | `Engine/Shaders/Private/Common.ush:2104-2154` | xy 用 `0.499*0.5` 压到 -2..2 以避免 clear=0；z 拆成高 16 位与低 15 位，最低位留 `bHasPixelAnimation`；解码按 1/0.2495 与 32767/65535 反算。 | `reference-only`（Maho 用 rg16f） |
| 7 | 上一帧材质求值 | `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:1943-1947`、`:5708-5762`、`:11262-11278`；`Engine/Source/Runtime/Engine/Private/Materials/MaterialExpressions.cpp:9119-9126` | 同一 WPO 表达式在 `bCompilingPreviousFrame=true` 下重编译；时间用 Prev，变换用 Prev，DeltaTime 故意保留当前；`PreviousFrameSwitch` 在编译期二选一。 | `direct-port`（语义）/`adapt-interface`（实现） |
| 8 | 上一帧版本保护 | `Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:243-318`；`Engine/Shaders/Private/LocalVertexFactory.ush:1236-1247`；`Engine/Shaders/Private/GpuSkinVertexFactory.ush:607-617` | revision 差 >1 时不使用 prev；上一帧 buffer 缺失时回退当前；`FrameCounter != UpdatedFrameNumber` 或暂停时 prev=current。 | `direct-port` |
| 9 | 近似三角波与多频摆动 | `Engine/Shaders/Private/SpeedTreeCommon.ush:143-164`、`:263-334` | `Tw(x)=abs(frac(x+0.5)*2-1)`；`Cs(x)=x²(3-2x)`；`Trig(x)=(Cs(Tw(x))-0.5)*2`。`Oscillate` complex 用 `t+offset`、`t*scale+offset`、`0.5*scale*(t+offset)`、`t+offset+(1-w)` 四相位；`fine=o.x`，`broad=o.y*o.z`；按 `broad<0` 反号并 lerp 两次；`osc = broad*twitch*(1-WindVector.w)+fine*(1-twitch)`；simple 为 `x + y*x` 且第二频 0.689。`Turbulence` 为 `1 - x²y²*turb`。 | `direct-port` |
| 10 | 风场全局高度衰减与实例相位 | `Engine/Shaders/Private/SpeedTreeCommon.ush:344-400`；`Engine/Shaders/Private/MaterialTemplate.ush:2856` | `fLength=length(vPos)`（保留形状时）；`fAdjust=pow(max(z-0.25/H,0)*H, E)`；`osc=Trig(inst.x+global.x)+Trig(inst.y+global.x*0.8)²`；`move=(global.y*osc + Adherence/H)*fAdjust`；`vPos.xy += WindVector.xy*move`；最后 `vPos=n(vPos)*fLength`。实例位置先 `/1024` 再喂三角，规避大坐标相位精度。 | `direct-port` |
| 11 | 分支/叶片权重与锚点 | `Engine/Shaders/Private/SpeedTreeCommon.ush:406-435`、`:458-484`；`Engine/Shaders/Private/MaterialTemplate.ush:2913-2964` | 分支：`vWind = UnpackNormal(offset)*weight`，`vPos += vWind*osc*distance`，再叠加 `WindVector*adherence*weight`；`weight=0` 不动。叶片：`FinalPosition -= Anchor`，风摆，再 `+= Anchor`；底底锚点不随叶片摆动，权重为 0 时保持基部固定。 | `direct-port` |
| 12 | 叶片/树枝法线扰动 | `Engine/Shaders/Private/SpeedTreeCommon.ush:661-728` | `t'=n(t + offset*lightingScale)`；`n'=n(cross(binormal,t'))`；若 `dot(n', oldNormal)<0` 则翻面。 | `direct-port` |
| 13 | CPU Gust 脉冲 | `Engine/Source/Runtime/Engine/Private/SpeedTreeWind.cpp:544-584`；`Engine/Source/Runtime/Engine/Private/SpeedTreeWind.cpp:615-619` | 随机选择 gust target 与升/降时间，`S` 曲线上升/回落；`LinearSigmoid(x,l) = lerp(1/(1+exp(-lerp(-6,6,x))), x, l)`；结果 clamp 0..1，再乘 strength。 | `adapt-interface` |
| 14 | VSM 静态/动态分类 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:11-43`、`:79-101`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush:80-89` | `ShouldCacheInstanceAsStatic = !uncached && !bAllowWPO && !CachePrimitiveAsDynamic && !CacheInstanceAsDynamic`；WPO 被允许时无条件 false；失效 flag 取 `STATIC` 或 `DYNAMIC`。 | `adapt-interface` |
| 15 | VSM 双切片重建与合并 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:687-699`、`:741`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:740-747`、`:868-930` | 静态缓存索引 1；静态已缓存时把 slice1 复制到 slice0，否则清零；只对 dynamic 请求页绘制；最后 `slice0 = max(slice0, slice1)`。 | `adapt-interface` |
| 16 | VSM 逐 bounds 失效与 HZB 早退 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush:41-148` | 用实例局部 bounds 变换到 shadow view，FrustumCull，估计屏幕半径；对每个 mip 求 page rect；`Rect.Depth += 1e-8f` 防近平面自遮挡；先做过 `OverlapsAnyValidPage` 与 HZB 可见性，再逐页 `InterlockedOr` 失效位。 | `adapt-interface` |
| 17 | WPO AABB 扩张 | `Engine/Source/Runtime/Engine/Private/InstanceData/InstanceDataManager.cpp:31-56`、`:609-633`；`Engine/Source/Runtime/Engine/Private/InstanceData/InstanceDataUpdateUtils.h:256-268` | `PadWorld = max(-MinMaterialDisp.X, MinMaxMaterialDisp.Y) + MaxWPODisplacement`；局部 pad = `PadWorld / scale`，按每轴非零缩放除；`|Pad|<UE_SMALL_NUMBER` 时取零。 | `adapt-interface` |
| 18 | VSM WPO 距离开关 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:26-44`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:390-410`；`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:230-239` | `bAllowWPO = hasAlwaysEvalWPO || (evalWPO && (!wpoDisableDist || threshold² <= instanceWPOdist²))`；阈值按 clipmap level 和 LOD bias 计算 `pow(2,2*(AbsoluteLevel-LodBias-ResolutionLodBias))`；阈值变化需 invalidate。 | `adapt-interface` |

### 4.1 4-bone LBS 的精确数学

设每个影响有骨矩阵 `M_i`（3x4，包含平移），权重 `w_i`：

```text
M_blend = w0*M0 + w1*M1 + w2*M2 + w3*M3
p'      = (M_blend * [p.x, p.y, p.z, 1]).xyz
tX'     = normalize((M_blend3x3 * tX))
tZ'     = normalize((M_blend3x3 * tZ))
tY'     = normalize(cross(tZ', tX') * sign)
```

- `M_blend` 是整个 3x4 矩阵的加权和，所以平移也参与混合；不是“先旋转位置再加平均平移”。`Engine/Shaders/Private/GpuSkinCommon.ush:224-241`。
- 默认路径是 4 influence；`GPUSKIN_USE_EXTRA_INFLUENCES` 再融合第二组 4 个（最多 8 个）；`GPUSKIN_UNLIMITED_BONE_INFLUENCE` 用动态循环。`Engine/Shaders/Private/GpuSkinCommon.ush:224-288`。
- 默认权重是 UNORM（`UnpackRGBA8` 或 `UnpackUnorm2x16`），shader **不做 `w_i /= Σw`**；如果资产权重和不为 1，位置/切线会被缩放。`Engine/Shaders/Private/GpuSkinCommon.ush:152-166`、`:224-241`。
- 本路径没有“所有影响权重为 0 时绑定 root/identity”的分支。全部权重为 0 时 `M_blend=0`，位置会塌到原点；这也是位移/阴影/速度一起坏的根因。应在资产导入或上传时保证权重和，而不是在每帧 shader 里补救。该结论直接来自上述无 guard 的融合代码。
- LBS 后只对切线 X/Z 分别归一化，由 cross 生成 Y；没有在 `GpuSkinVertexFactory.ush` 的普通路径再做一次 X-Z 去投影。强扭曲/非均匀缩放混合下 X、Z 可能不完全正交。需要严格正交时，应在材质/VF 边界做 Gram-Schmidt（Morph 路径与 RecomputeTangents 的 `ORTHOGONALIZE` 分支已有实现）。`Engine/Shaders/Private/GpuSkinVertexFactory.ush:736-743`、`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:240-249`、`Engine/Shaders/Private/RecomputeTangentsPerVertexPass.usf:144-149`。

### 4.2 上一帧的重新求值，而不是缓存

对任意材质 WPO，UE 的选择是：

```text
current:  WPO = ClampWPODisplacement(MaterialWPO(CurrentPosition, CurrentTransform, Time, CurrentParams))
previous: WPO = ClampWPODisplacement(MaterialWPO(PrevPosition,    PrevTransform,    PrevTime, PrevParams))
```

- 当前/前帧材质图由同一份编译结果提供，只是 `bCompilingPreviousFrame` 不同；WPO 被编译两次。`Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:1943-1947`。
- 上一帧材质时间取 `PrevFrameGameTime`/`PrevFrameRealTime`；`DeltaTime` 是明确例外，保持当前值。`Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:5708-5762`。
- 顶点上先由 `VertexFactoryGetPreviousWorldPosition` 得到“上一帧的未 WPO 世界位置”，再对上一帧材质参数加 `GetMaterialPreviousWorldPositionOffset`；见 `Engine/Shaders/Private/VelocityShader.usf:73-75`、`:80-89`。
- 这就是 WPO 的工业边界：**不需要保存每个顶点的 WPO 结果，只需保真保存上一帧的输入。** Maho 若只保存上一帧矩阵，而没有上一帧时间/风场/材质参数，就无法正确重建 WPO 速度。

### 4.3 速度的精确公式与符号

UE（`VelocityCommon.ush`）的语义是“当前屏幕位置减前一帧屏幕位置”，并依赖一个 jitter 约定：

```text
ScreenPos_curr = clip_curr.xy / clip_curr.w - jitter.xy
ScreenPos_prev = clip_prev.xy / clip_prev.w - jitter.zw
V2D            = ScreenPos_curr - ScreenPos_prev
V3D            = (V2D, DeviceZ_curr - DeviceZ_prev)
```

`Engine/Shaders/Private/VelocityCommon.ush:9-22`。`VelocityShader.usf` 用 `ResolvedView.TranslatedWorldToClip` 与 `PrevTranslatedWorldToClip`；当前和前帧各自的 WPO 都在此之前加入。`Engine/Shaders/Private/VelocityShader.usf:73-93`。

Maho 现有约定相反：`PrevUv - UnjitteredUv`，y-down，`HistoryUv = Uv + VelocityUv`。因此**不能直接搬 UE 的 `Calculate3DVelocity` 返回值**；要按项目 ABI 调整符号。现有 `Engine/Shaders/Private/Common.ush:2104-2154` 的编码常量可以只作参考，因为 Maho 的速度目标已经是 `rg16f`，不是 UE 的编码纹理。Maho 相关约定见 `Plugins/Rendering/GpuScene/Public/GpuScene/IMotionVectorExport.h:7-14`、`:28-40`，实现见 `Plugins/Rendering/GpuScene/Private/Shaders/KMotionVectorGlsl.glsl:46-115`。

### 4.4 为什么当前 depth-reconstruct 方式不能支持蒙皮/WPO

UE 的普通网格 `VelocityShader` 不是从深度反推局部位置；它在 VS 里同时取：

```text
WorldPosition   = VertexFactoryGetWorldPosition(...)       // 当前骨/当前实例 + 当前 WPO
PrevWorldPosition = VertexFactoryGetPreviousWorldPosition(...) // 前帧骨/前帧实例 + 前帧 WPO
```

`Engine/Shaders/Private/VelocityShader.usf:55-90`；蒙皮 VF 的前帧位置在 `Engine/Shaders/Private/GpuSkinVertexFactory.ush:593-620`、`:900-921`。

反过来，Maho 当前 `KMotionVectorGlsl` 只用当前像素深度经 `CurrInvViewProj` 重建世界点，再以当前实例矩阵逆回到当前局部，然后用**当前局部点**乘前一帧实例矩阵。这个推导成立的前提是“局部几何在前后帧未变形”；一旦有骨蒙皮或 WPO，上一帧的局部几何点不是当前局部点，重建会得到错误的速度。代码见 `Plugins/Rendering/GpuScene/Private/Shaders/KMotionVectorGlsl.glsl:48-95`。Maho 的顶点历史路径同样只做“上一帧实例矩阵 × 同一个原始局部点”，见 `Plugins/Rendering/GpuScene/Private/Shaders/KVertexFactoryGlsl.glsl:56-80`。

## 5. 工业边界条件、精度保护与性能陷阱

### 5.1 蒙皮正确性

1. **权重和与零权重**：UE LBS 不做归一化，也没有全零 fallback；`M_blend` 的每个分量直接加权相加。零权重会塌缩，权重和不为 1 会缩放。必须在资产导入/CPU 上传时修正：`sum < ε` 时显式绑定 root/identity 或拒绝顶点；否则每帧 shader 分支不值得。依据：`Engine/Shaders/Private/GpuSkinCommon.ush:224-241`。
2. **骨索引越界与影响数**：shader 按 `BlendIndices` 直接索引 `BoneMatrices`，不检查索引 < max bones；`GetBlendIndicesAndWeights` 也不检查 8-bit 索引是否落入权重表范围。资产必须保证每个影响的索引与权重对应。依据：`Engine/Shaders/Private/GpuSkinCommon.ush:137-214`、`:218-241`；`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:227-231`。
3. **零切线/WPO 后切线**：普通路径使用 `normalize`，不是 `SafeNormalize`；输入切线合法时没有问题，退化三角形/全零影响会产生 NaN。RecomputeTangents 路径专门用 `1e-6` 判退化，并回退垂直向量，这才是工业级的保护写法。依据：`Engine/Shaders/Private/GpuSkinVertexFactory.ush:736-743`、`Engine/Shaders/Private/RecomputeTangentsPerTrianglePass.usf:111-153`。
4. **3x4 方向**：GPU 侧是转置后的 3x4，使用 `mul(M, v4)`；若错误地用 `mul(v4, M)` 或按 FMatrix 行向量存储，会把平移/旋转方向转错。依据：`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:177-185`、`Engine/Source/Runtime/Engine/Private/GPUSkinVertexFactory.cpp:403-425`。
5. **陈旧的前帧**：revision 差 >1 或 `FrameCounter` 不匹配时必须退回当前，否则跳跃后 TAA 会拖影。依据：`Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:308-318`、`Engine/Shaders/Private/GpuSkinVertexFactory.ush:607-617`、`Engine/Shaders/Private/LocalVertexFactory.ush:1236-1247`。
6. **首帧/暂停**：上一帧 bone buffer 缺失时返回当前；`WorldIsPaused != 0` 时也用当前。这保证首帧与暂停帧 motion vector 为 0。依据：`Engine/Source/Runtime/Engine/Public/GPUSkinVertexFactory.h:257-273`、`Engine/Shaders/Private/GpuSkinVertexFactory.ush:607-617`。
7. **性能开销**：位置双缓冲每顶点至少 `12B × 2 = 24B`（之前 buffer），切线 `2 × 8B`（16-bit SNORM）或 `2 × 4B`（8-bit）；再加 3x4 骨矩阵 48B/bone、中间切线缓冲。UE 用 `r.SkinCache.SceneMemoryLimitInMB` 类全局预算控制，预算不足时回退到 inline VS。见 `Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:19-20`、`:112-119`；`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:2354-2390`。
8. **移动平台/大网格**：64K element 限制会让大网格无法分配 skin cache entry，必须保留 inline VS fallback。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:308-315`、`:2373-2390`。
9. **Dispatch 批处理**：UE 按 shader permutation 排序，但每个 section 仍是独立 dispatch（当前/前帧可各一次）；header 也把“合批减少 dispatch stall”列为 TODO。不能把“排序”误认为“合并成单个 draw/dispatch”。`Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:2013-2020`、`:2050-2070`；`Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:28`。

### 5.2 WPO 与风场

1. **WPO 不会自动重算法线/切线**。DepthOnly、ShadowDepth、BasePass 与 Velocity 都是把 WPO 加到位置上；它们没有由 WPO 导数重算法线的通用步骤。要让 WPO 后的法线正确，必须像 SpeedTree 的 frond lighting 那样显式扰动切线/法线，或使用 skin cache 的 RecomputeTangents 路径。见 `Engine/Shaders/Private/DepthOnlyVertexShader.usf:44-61`、`Engine/Shaders/Private/BasePassVertexShader.usf:43-57`、`Engine/Shaders/Private/SpeedTreeCommon.ush:683-689`、`Engine/Source/Runtime/Engine/Public/GPUSkinCache.h:17-18`。
2. **上一帧 WPO 必须用上一帧时间**。如果材质里用当前 `Time` 计算上一帧 WPO，风速会按当前相位重算，结果是“零或错误速度”。`Time`/`RealTime` 的 Prev 分支见 `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:5708-5755`。
3. **`DeltaTime` 例外**：在上一帧编译中仍使用当前 DeltaTime，是为了支持 `PreviousFrameSwitch` 手动构造上一帧 WPO；若把它误改为 `PrevDeltaTime`，手写的上一帧位置会变成两帧前。见 `Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:5757-5762`。
4. **风场实例相位精度**：SpeedTree 先把树对象位置 `/1024` 再传入 `TrigApproximate`，避免世界坐标大数导致周期/相位精度崩坏。`Engine/Shaders/Private/MaterialTemplate.ush:2856`。Maho 若用世界坐标座 `sin/time`，应改成相机相对或周期折叠位置。
5. **高度为负/为零**：`max(vPos.z - 0.25/H, 0)` 已把负高度截断；CPU 侧在 `H == 0` 时把 inverse height 设为 1，而不是除以 0。`Engine/Shaders/Private/SpeedTreeCommon.ush:353-360`；`Engine/Source/Runtime/Engine/Private/SpeedTreeWind.cpp:253-254`。
6. **`fAdjust` 的 pow 定义域**：只有 `fAdjust != 0` 才 `pow`，避免 0 的负指数/NaN，且 max 保证底数非负。`Engine/Shaders/Private/SpeedTreeCommon.ush:355-360`。
7. **锚点**：叶片摆动前先减 Anchor，再重新加回，保证 base 固定；如果直接对整片叶子施加世界位移，基部会与枝干脱离。`Engine/Shaders/Private/MaterialTemplate.ush:2917-2964`。
8. **WPO 的 clamp 与 bounds**：`MaxWPOExtent <= 0` 时不做 clamp，且 AABB pad 也为 0；材质作者忘记填写 `MaxWorldPositionOffsetDisplacement` 时，VSM/剔除会低估范围，导致页外漏绘或阴影跳变。见 `Engine/Shaders/Private/MaterialTemplate.ush:4003-4010`、`Engine/Source/Runtime/Engine/Private/InstanceData/InstanceDataManager.cpp:609-610`。
9. **WPO 与速度输出必须解耦变换变化**：UE 的 `AlwaysHasVelocity()` 包含 `bHasWorldPositionOffsetVelocity && EvaluateWPO()`；即使实例矩阵前后完全相同，WPO 仍要写速度。若 Maho 沿用“矩阵不等才写 velocity”，风场在静止实例上会没有速度。依据：`Engine/Source/Runtime/Engine/Public/PrimitiveSceneProxy.h:1033-1036` 的 `AlwaysHasVelocity` 逻辑，以及 `Engine/Source/Runtime/Engine/Private/PrimitiveSceneProxy.cpp:1038-1049` 与 `Engine/Source/Runtime/Engine/Private/SkeletalRenderGPUSkin.cpp:905-912` 的 prev buffer 分配。
10. **Nanite 专门分支**：Nanite depth/GBuffer 出口对 WPO 簇明确不写 velocity（`bWPOEnabled` 时 `CalculateNaniteVelocity` 返回 0），改由 BasePass 重算。Maho 没有 Nanite，但如果有“只从深度/可见性 pass 导出速度”的架构，必须保留这个“WPO 在着色 pass 重算”的边界。见 `Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:121-134`、`Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:393-397`、`Engine/Shaders/Private/BasePassPixelShader.usf:1294-1300`。
11. **`SimpleGrassWind` 不可凭记忆搬运**：该资产的具体节点图没有落在源码文本里，不能从本报告声称其频率、权重、Gust 参数。可复用的是 SpeedTree 的 `TrigApproximate`/`Oscillate`/`GlobalWind`/叶片锚点等已读代码。

### 5.3 VSM 动态/静态切片

1. **WPO/蒙皮必须永远走动态页**：`ShouldCacheInstanceAsStatic` 只要 `bAllowWPO` 为真就返回 false；蒙皮网格通过 `HasDeformableMesh()` 每帧触发失效，即使实例矩阵没动。依据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageCacheCommon.ush:79-101`、`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:1150-1181`。
2. **不要用 `bCacheAsStatic` 或 `bHasDeformation` 这两个不存在的名字实现**：前者应改为图元/实例动态位数组与局部判断，后者应改为 `HasDeformableMesh()` 和材质 WPO flag。否则会写出“看起来像 UE”但无法和现有失效通道对齐的旁路。
3. **静态页 0 重绘的条件**：只有 `FullyCached`（没有 `ANY_UNCACHED`）的页才会在 `SelectPagesToInitialize` 被跳过；静态页仍保留在 slice1。动态页在需要时从 slice1 复制，静态页本身不重画。依据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:782-821`、`:868-892`。
4. **合并方向**：`MergePhysicalPixel` 是 `max(slice0, slice1)`，不做格式转换。Maho 是 Reverse-Z，必须确认最大值确实对应更近的深度编码；如果项目改了深度方向，此合并方向也要跟着改。依据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:740-747`。
5. **动态+静态的不可维护状态**：源码明确注释“dynamic cached / static uncached 当前不维护”，因为合并是把 static 覆盖到 dynamic；只要不是完全缓存，就会连动态页一起重建。因此“只重画静态页、保留动态缓存”不能作为优化目标。`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:804-820`。
6. **变形网格的强制失效**：`r.Shadow.Virtual.Cache.DeformableMeshesInvalidate` 默认开启；skinned mesh 即使不动也要失效。`EShadowCacheInvalidationBehavior::Static` 会压过这条逻辑，因此 WPO/skin 实例不能声明为 Static 缓存失效策略。`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:65-69`、`:1155-1161`、`:533-540`。
7. **WPO 距离阈值**：`WPODisableDistance` 把远处 WPO 阴影切静态以省重绘，但阈值变化时用了 `InvalidateOnScaleChange` 才清缓存；如果动态切换不失效，旧页会留下相位错误的影子。`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:230-239`、`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:390-410`。
8. **bounds 必须含变形余量**：VSM 失效用 `InstanceSceneData.LocalBoundsCenter/Extent`；WPO 余量在上游 `InstanceDataManager` 加到 `InstanceLocalBounds`，pad 是 `max(-MinDisp.X, MaxDisp.Y)+MaxWPOExtent`，并按缩放折算到本地空间。阴影只看 bounds 的话，没有余量就会漏掉跨页的 WPO 页。依据：`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush:71-80`、`Engine/Source/Runtime/Engine/Private/InstanceData/InstanceDataManager.cpp:31-56`。
9. **按 bounds 页失效的精度**：`Rect.Depth += 1e-8` 是为近平面/点光源平行面自遮挡留的 epsilon；HZB 早退可以跳过完全没有 flag 的区域，但“页表未 requested 的旧页”仍然需要失效，所以失效写的是 request flags 而不是仅当前 page table。`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush:99-141`。
10. **静态/动态切换不是纯优化**：从静态切动态/反向时，CPU 失效语义会同时标记两层（代码中 `Toggle` 时把 flags 变成 3）以防旧层残留。这不是“只重画新层”这么简单。`Plugins/Rendering/GpuScene/Private/ScenePublication.h:450-464`（Maho 已有同类逻辑）。

## 6. 对 MahoEngine2 的落地裁剪建议

### 6.0 当前基础与必须补的断点（按已读代码）

- Maho 的顶点契约已经预留 `BoneIndices=6`、`BoneWeights=7`、`PreviousPosition=9`，并规划 `Velocity` pass；注释明确 `FGpuSkinnedVertex` 计划让 Position 在 offset 0、PreviousPosition 在 offset 16，单 record 同时带两帧位置。`Plugins/Rendering/Render/Public/Render/VertexFactory.h:67-83`、`:353-360`。
- Maho 的材质管线已经区分 `bUsesWPO`：Opaque 且无 WPO 用共享 depth/shadow PSO；`Masked || bUsesWPO` 必须编译自己的 depth/shadow/VisBuffer 变体。`Plugins/Rendering/Material/Public/Material/MaterialShaderABI.h:381-384`、`:425-449`。
- Maho 的 `FChange` 已有 `Dynamic` 位用于 VSM 静态/动态分类；`ScenePublication` 会在真实内容变化时把旧/新 caster 分别 invalidate，并把动态/静态切换同时标记两层。`Plugins/Rendering/GpuScene/Public/GpuScene/IGpuScene.h:79-88`；`Plugins/Rendering/GpuScene/Private/ScenePublication.h:450-464`。
- Maho 的 `FMaterial`/`FChange` 里目前还没有 WPO/蒙皮变形字段；`IGpuScene.h:46-57` 只列材质 blend/alpha/tint 等。**需要在材质/绑定或场景行中新增“会产生阴影位移”的语义位，而不是在 VSM 内部猜。**
- Maho 当前 motion vector 是后置深度重建：它从 `CurrInvViewProj` + 深度得到当前世界点，再用当前实例矩阵逆到“当前局部”，最后乘上一帧实例矩阵。见 `Plugins/Rendering/GpuScene/Private/Shaders/KMotionVectorGlsl.glsl:48-95`。这条路径**数学上无法恢复**蒙皮/WPO 造成的上一帧局部几何点。Maho 现有的顶点当前/前帧位置也只由“原始局部点 × 前后实例矩阵”得到，见 `Plugins/Rendering/GpuScene/Private/Shaders/KVertexFactoryGlsl.glsl:64-80`。
- Maho 的 VSM 逐 bounds 失效已经按 `Dynamic` 传 1/2/3 flag，并且已有静态/动态切片合并（`Plugins/Rendering/GpuScene/Private/Shaders/KVsmInvalidateGlsl.glsl:64-98`、`Plugins/Rendering/GpuScene/Private/Shaders/KVsmCullGlsl.glsl:66-69`）。因此本任务的 VSM 改动重点不是“重写 VSM”，而是把 WPO/蒙皮正确接入 `Dynamic` 与 bounds。

### 6.1 P0：先把三处数据契约补对，否则后面都会返工

1. **把“当前/前帧双位置”作为 VertexFactory 的第一等输出。**
   - 保持 `Position@0`/`PreviousPosition@16` 的现有契约（`Plugins/Rendering/Render/Public/Render/VertexFactory.h:76-83`），但必须保证两帧都经过同一处 skin/WPO 求值，而不是在 Velocity pass 里另写一套。
   - GPU 蒙皮方案：为每个顶点输出 `P_curr_skinned` 与 `P_prev_skinned`；切线只输出当前帧（速度不需要前帧切线）。这与 UE 的 `PositionBuffers[2]` + 单 TangentBuffer 布局等价，见 `Engine/Source/Runtime/Engine/Private/GPUSkinCache.cpp:443-457`、`:739-747`。
   - 任意 WPO：在顶点参数阶段同时生成 `P_curr = P_unWPO + WPO(current)` 与 `P_prev = P_prev_unWPO + WPO(previous)`；不要把“上一帧 WPO 后的世界位置”存成 per-vertex 历史。UE 的 `GetMaterialPreviousWorldPositionOffset` 语义就是重算，见 `Engine/Shaders/Private/VelocityShader.usf:73-75`。
2. **给 Maho 的材质编译增加“上一帧 WPO 版本”。**
   - 当前 `bUsesWPO` 只决定是否有 WPO variant；需要再编译一份上一帧 WPO，求值上下文包含 `PrevTime`、`PrevLocalToWorld`、`PrevWindData` 等。不要只把 `Time` 减 `dt` 作为全局近似，因为 UE 的 `DeltaTime` 是有意保留当前帧的，且手写 `PreviousFrameSwitch` 依赖这个语义。依据：`Engine/Source/Runtime/Engine/Private/Materials/HLSLMaterialTranslator.cpp:5757-5762`。
   - 若 Maho 的第一版只做风场，可把 WPO 限制为 `AnalyticWind(currentParams)` 与 `AnalyticWind(prevParams)`，不做任意材质图；但接口仍应保留“上一帧求值”能力，否则以后接材质 WPO 时会把 `P_prev` 写死。
3. **修正 MotionVector 主路径，不能只靠深度重建。**
   - 推荐与 UE 等价：在顶点阶段同时投 `CurrClip = CurrViewProj * P_curr_world` 与 `PrevClip = PrevViewProj * P_prev_world`，写入一个 `PrevScreenPosition` 插值（或独立 velocity target），再在 pixel 端按 Maho 的 ABI 做 `PrevUv - CurrUv`、jitter 只减一次。依据：`Engine/Shaders/Private/VelocityShader.usf:55-95`、`Engine/Shaders/Private/VelocityCommon.ush:9-22`。
   - 若 Maho 暂时不能新增独立 velocity pass，退而求其次：在 visibility payload 中额外携带 `P_curr_local` 与 `P_prev_local`（或 `PrevClip`），由更下方 pass 读。**不能**继续用当前深度重建的“当前局部点 × 前帧实例”来近似，因为该近似在 WPO/蒙皮上必然错误（见 4.4）。
   - 相机 cut 帧必须写 0 速度，而不是把 jitter/上一帧矩阵继续用于无意义重投影。`Plugins/Rendering/GpuScene/Private/Shaders/KMotionVectorGlsl.glsl:35-40` 已有该协议；接入变形时保留。
4. **在场景行显式表达“会动”而不是靠矩阵比较。**
   - 蒙皮/WPO 实例必须让 `FChange.Dynamic=true`，并且速度输出必须与 `Dynamic`/矩阵是否变化解耦。UE 的 `HasDeformableMesh()` 与 WPO flag 分别承担这两条；Maho 可以在 scene row 增加类似 `bDeforming`/`bHasWPO` 的语义位，但绝不能只按矩阵差判断。
   - VSM 只需要 `Dynamic` 和“WPO 可动态阴影”的组合；不要把 VSM 分类写死成 `mobility == static`。现有 `ShouldCacheInstanceAsStatic` 的等价条件应变成：`!uncached && !WPO && !Skinned && !Dynamic`。
5. **VSM 接入点用现有失效通道。**
   - 在 `PushInvalidation` 的 flags 上，蒙皮/WPO 始终走动态（值为 2；从静态切过去时值为 3，需保留现有 toggle 语义）；`KVsmInvalidateGlsl` 已有 static/dynamic 两路，不需要新写页表。`Plugins/Rendering/GpuScene/Private/ScenePublication.h:450-464`、`Plugins/Rendering/GpuScene/Private/Shaders/KVsmInvalidateGlsl.glsl:64-98`。
   - WPO 的 bounds 余量：为每个材质绑定增加 `MaxWorldPositionOffsetDisplacement`，并把它加到 `ScenePublication`/`KVsmInvalidateGlsl` 的 bounds pad；当前 Maho 的 bounds 是 GPAG 根 bounds，见 `Plugins/Rendering/GpuScene/Private/Shaders/KVsmInvalidateGlsl.glsl:28-61`。没有余量时，**不要把 WPO 实例伪装成静态**；应保守走动态并在测试里暴露漏页。
   - 不要一开始就实现 UE 的 `WPODisableDistance` 动态切静态。第一版让所有 WPO 阴影始终动态，先保正确；以后加距离开关时必须同时接阈值变化失效（UE 的 `:230-239`）。

### 6.2 P1：GPU 蒙皮缓存与风场数学的落地顺序

1. **先做 4 influence、3x4、双位置；不要一开始做 8 influence/Unlimited/Cloth/Morph。**
   - 数据布局直接按 UE：`FMatrix3x4` 48B，当前/前帧各一，shader 里 `mul(M, float4(p,1))`。`Engine/Source/Runtime/Engine/Private/GPUSkinVertexFactory.cpp:357-428`。
   - 首版只需 4×U8 索引 + 4×U8N 权重（或 Maho 已有 Float4 权重），上限 256 bones；后续再加 16-bit 与 8 influence。
   - 位置缓存 `2×float3`、切线 `2×float4`；内存预算要有回退到 inline VS 的路径。不要在没有 fallback 时强上 compute cache。
2. **线程组与 dispatch。**
   - `numthreads(64,1,1)`，dispatch `ceil(verts/64)`；一个 section 一次 dispatch。Maho 已有 64-thread 计算惯例，可直接搬。`Engine/Shaders/Private/GpuSkinCacheComputeShader.usf:187-200`。
   - 蒙皮缓存的重用点是“同一个顶点被 depth / shadow / velocity / base pass 读多次”；若 Maho 只有单一 forward pass，先测 inline VS 是否已足够，不要为小型网格强加 compute 成本。
3. **风场数学优先搬可验证的 SpeedTree 核。**
   - 直接搬 `TrigApproximate`、`CubicSmooth`、`TriangleWave`、`Oscillate`、`Turbulence`、`GlobalWind`、`BranchWind`、`LeafWind` 的 4 influence 子集；它们是纯 GLSL 可写的无依赖数学。`Engine/Shaders/Private/SpeedTreeCommon.ush:143-164`、`:223-334`、`:344-435`、`:661-804`。
   - 对每实例相位，先做 `objectPos/1024`（或相机相对位置），再加 `instance.x+instance.y` 到时间；不要直接把世界坐标塞进 `sin`。`Engine/Shaders/Private/MaterialTemplate.ush:2856`、`Engine/Shaders/Private/SpeedTreeCommon.ush:425-426`。
   - 高度权重采用 `pow(max(z-0.25/H,0)*H, exponent)`；基部固定用 `weight=0`/Anchor 减加；不要用“把整个顶点乘以 weight”替代锚点变换（会改变形状而不是绕基部摆）。`Engine/Shaders/Private/SpeedTreeCommon.ush:353-360`、`Engine/Shaders/Private/MaterialTemplate.ush:2917-2964`。
   - 法线扰动若做，直接照 frond 的 `normalize(cross(binormal,tangent))` + 朝向翻转，不要从 WPO 位置差分猜。`Engine/Shaders/Private/SpeedTreeCommon.ush:683-689`。
4. **WPO 法线/切线策略。**
   - Maho 第一版 WPO 只改位置；视觉上若出现法线错误，用材质显式法线扰动或顶点阶段解析重建，不要偷偷在 VSM/velocity 里改。UE 的通用路径也不自动重算。蒙皮/WPO 的切线重建需要时再启用 per-triangle/per-vertex 的 recompute tangent 路径，并移植 `1e-6` 退化保护。`Engine/Shaders/Private/RecomputeTangentsPerTrianglePass.usf:111-153`。
5. **性能分层。**
   - 小顶点数/单 pass：inline VS。
   - 高复用/大顶点数：compute cache + 双位置 + 单切线。
   - 可选 async compute：UE 用 Setup/Execute task 与异步管线，Maho 现有 RHI 若有计算队列再接；不要为了“像 UE”先引入多队列依赖。
   - 8 influence/Unlimited、Morph、Cloth、RayTracing skin cache、多 GPU 逻辑不进入首版。

### 6.3 P2：明确不要照搬的重型耦合

- **不搬 UE 的 UObject/Material Graph/ShaderMap/RDG 框架**；只移植 `bCompilingPreviousFrame`、`PrevTime`、`PreviousFrameSwitch`、`GetPrevPosition*` 这些语义，并落到 Maho 自己的材质编译器。
- **不搬 Nanite WPO/velocity 双路径**：Maho 没有 Nanite 可见性/簇层级。可保留“如果未来新增 late/visibility pass，WPO velocity 必须在着色 pass 重算”的接口约束，但不要为它先建整套 Nanite 数据结构。参考：`Engine/Shaders/Private/Nanite/NaniteExportGBuffer.usf:121-134`。
- **不搬 APEX Cloth、Morph 的完整布料分支、Unlimited bone influence**。这些路径依赖额外的 `ClothBuffer`、Morph buffer、RayTracing 或 64K/16-bit 数据约定；Maho 首版无对应资产消费者。
- **不照搬 19×2 个 SpeedTree float4 全部参数**。Maho 的风场可以只保留 `windDirection/strength/time/height/exponent/turbulence/leaf/phase` 等实际使用的字段；但要保留 current/previous 双份，以及 per-instance 相位输入。
- **不照搬 VSM 的 32 level/多光源/跨视图/单页 mip tail/接收掩码**。Maho 已有自己的 2-slice VSM；本任务只需让 WPO/蒙皮走动态 slice，并把 WPO 距离开关留到后续。
- **不把 `MaxWPOExtent` 和 `MaxWorldPositionOffsetDisplacement` 当成同一个东西**：前者是 shader 对单顶点 offset 的 clamp 上限，后者是材质给 CPU/VSM/剔除用的位移边界；两者都要有，但不能只填一个。依据：`Engine/Shaders/Private/MaterialTemplate.ush:4003-4010`、`Engine/Source/Runtime/Engine/Private/InstanceData/InstanceDataManager.cpp:609-610`。

### 6.4 建议的验收矩阵（独立实测，不接受截图代替）

1. **首帧/暂停**：骨架首帧无历史，断言 velocity=0；暂停（`WorldIsPaused`）期间断言 velocity=0。
2. **权重/索引**：全零权重、权重和 0.5/2.0、越界骨索引、越界影响数，应在 CPU 上传/资产检查阶段被拒绝或修正；shader 不得产生 NaN。
3. **3x4 方向**：单位矩阵、单轴平移、90° 旋转、非均匀缩放四组，与独立 CPU 双精度参考逐顶点比对位置/切线；平移和旋转必须分别验证。
4. **前帧复用**：同一骨 revision 连续两帧不重复蒙皮；revision 跳变 >1 时前帧回退当前，速度 0。
5. **WPO 相位**：同一风场下，逐实例相位不同但同一实例连续帧相位连续；`objectPos/1024` 折叠后世界坐标变化不跳相。
6. **WPO 法线**：与参考法线/切线做数值对比；退化 UV/退化三角形必须走保护分支且无 NaN。
7. **速度符号/jitter**：固定相机 + 单像素位移，断言 Maho 存储 `PrevUv - CurrUv`，消费端 `HistoryUv = Uv + VelocityUv` 回投到上一帧位置；检查 jitter 只减一次。
8. **VSM**：静止静态背景页在多帧后“已映射但未绘制”的比例保持不变；WPO/蒙皮所在页每帧进入动态绘制；仅动态投射物移动时静态 slice 不失效；WPO 物体移动/风相位变化引起跨页失效；`WPO` 实例的阴影不能命中静态页。
9. **VSM bounds**：把 WPO 实例的 `MaxWorldPositionOffsetDisplacement` 从 0 改为目标值时，跨页失效窗口必须相应扩大；0 值不应被误判为“安全静态”。
10. **C++/构建**：遵循项目的三套运行时构建与 CTest；报告是只读研究产物，不修改任何代码或 UE 语料。

### 6.5 最后一句架构裁决

Maho 不应把“GPU 蒙皮”和“风场 WPO”做成两套各写一遍的 vertex 变形，而应只定义一个统一的“当前/前帧 deformed vertex pair + 当前切线”的输出契约：

```text
P_curr = Deform(current pose, current WPO inputs)
P_prev = Deform(previous pose, previous WPO inputs)
```

GPU 蒙皮缓存负责填充 bone pose 历史；风场/材质负责填充 WPO 输入历史；MotionVector 只消费 `P_curr/P_prev` 的两帧投影；深度/阴影/VSM 只消费当前 `P_curr`，并在 VSM 分类上把任何会产生形变的实例归入动态页。这样从根上避免 `SimpleGrassWind`、蒙皮、动态 WPO 各写一套近似速度，也避免后续为了消除 TAA/TSR 拖影反复打补丁。
