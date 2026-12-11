# VSM 与 GTAO UE 5.6 工业蒸馏报告

> **定位**：面向 Maho Engine（Vulkan 1.3、右手系、Reverse-Z、GLSL 450、零跨插件 `.lib`）的虚拟阴影贴图（VSM）与地面真环境光遮蔽（GTAO）落盘参考。本文只做源码事实蒸馏、数学复核与移植映射，**不修改 Maho 任何源码，不修改 UE 目录任何文件**。
>
> **证据基线**：两名只读侦察员分别覆盖 ① UE 5.6 VSM 全链路（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps`、`Engine/Shaders/Private/VirtualShadowMaps`、`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h` 及调用方/被调方）与 ② UE 5.6 GTAO 全链路（`Engine/Shaders/Private/PostProcessAmbientOcclusion.usf`、`PostProcessAmbientOcclusionCommon.ush`、`Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.{h,cpp}` 及 AO 消费端）。本文对两份侦察记录做去重、交叉校对与公式复核；**所有行号按侦察实读原样保留**，未做推测性补行。汇总师另外直接复核了 `VirtualShadowMapClipmap.cpp:71-76, 383, 445-447`、`OrthoMatrix.h:65-72` 以及 Maho `VsmTypes.h:1113-1114`/`VirtualShadowMapModule.cpp:140-151` 的关键事实。
>
> **路径规范**：UE 源码统一写作 `Engine/Source/...`、`Engine/Shaders/...` 相对路径；Maho 统一写作 `<repo-root>/Plugins/...`。本文**不含任何盘符绝对路径**。
>
> **证据标记**：
> - `[S1]` = VSM 侦察员实读记录；
> - `[S2]` = GTAO 侦察员实读记录；
> - `[推导]` = 由已核验原语组合出的工程结论，**不是 UE 原文**；
> - `[Maho]` = 侦察员对 Maho 现有实现的只读观察；
> - `[校正]` = 两名侦察员记录之间、或侦察记录与数学恒等式之间的冲突，经汇总复核后的裁决。
>
> **结论强度**：本文对“UE 5.6 源码里有什么”只陈述侦察实读到的符号与行号；对“Maho 应该怎么改”只给映射与验收条件，不把工程推导伪装成 UE 事实。

---

## 〇、先校正 9 个会直接导致移植失败的符号/路径

> 这一节必须先读。按错误名字去 grep 或改代码，会得到“UE 没有这个功能”的假结论。

| 课题/侦察记录里的写法 | UE 5.6 真实符号或路径 | 证据 |
|---|---|---|
| `VsmLocalLight` | 不存在。局部光入口是 `TraceLocalLight()`、`SampleVirtualShadowMapLocal()`、`ProjectLight()` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:289`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:452`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf:179` `[S1]` |
| `NearLength` | 不存在。等价物是屏幕空间预推 `ScreenRayLength` + 局部光锥射线钳制 `VirtualShadowMapGetClampedRayDistanceScaleLocal()` | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:399-404`；`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush:278-287` `[S1]` |
| `GetNormalBias` | 不存在。真实函数是 `VirtualShadowMapGetNormalBiasLength()` | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:140-145` `[S1]` |
| `ClipmapZRange` / `Pancake` / Depth Clamping | 不存在。真实变量是 `ViewRadiusZ`，由 cvar `r.Shadow.Virtual.Clipmap.ZRangeScale` 控制；**UE 5.6 的 clipmap 不做 pancake / depth clamp** | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:71-76, 339, 383, 445-447` `[S1]` |
| `Engine/Shaders/Private/GTAOCommon.ush` | **不存在**。全 `Engine/Shaders` 对 `*GTAO*` 零命中；GTAO 数学内核全部内联在 `PostProcessAmbientOcclusion.usf` | `[S2]` 全量 glob/grep |
| `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessAmbientOcclusion.cpp` | **不存在**。真实路径是 `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp` | `[S2]` 目录核对 |
| `IntegrateArc_UniformWeight` / `IntegrateArc_CosWeight` | UE 5.6 无这两个符号。CosWeight 等价实现是 `ComputeInnerIntegral()`；没有 UniformWeight 变体 | `Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:771-795` `[S2]` |
| `GTAOMultiBounce` | UE 5.6 无此符号。真实函数是 `AOMultiBounce()` | `Engine/Shaders/Private/DeferredShadingCommon.ush:1288-1294` `[S2]` |
| `GTAO_Noise` | 不存在。真实随机源是 `InterleavedGradientNoise()` + `GetRandomVector()` | `Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:799-836` `[S2]` |

**额外校正（数学层面，必须看）**：`[S1]` 把“地面阴影长度 `100/tan(3.3°) ≈ 1734 m`”当成了“遮挡体在光空间 Z 上的偏移”。这是两个不同的量。定向光的光空间 Z 是沿光传播方向的投影，正确的遮挡体 Z 偏移是 `dot(p - r, L)`，对 300 m 水平距离、100 m 高墙、3.3° 仰角约为 `300·cos3.3° − 100·sin3.3° ≈ 294 m`，不是 1734 m。**结论（`ZRangeScale=1000` 足够）仍然成立，但证明必须用 294 m 这个量**。详见 §5.2。

---

## ① 工业实践总览与模块入口索引

### 1.1 VSM 与 GTAO 在三个时间尺度上的分工

```text
┌─ 帧前/持久状态（跨帧，CPU + GPU 双缓冲）───────────────────────────────────────────────┐
│ VSM：PhysicalPageMetaData + 4 条 PhysicalPageLists（LRU/AVAILABLE/EMPTY/REQUESTED）     │
│      + Clipmap 缓存（ViewCenterZ / ViewRadiusZ / PageSpaceLocation）                    │
│ GTAO：TAA History（FGTAOTAAHistory）、上一帧 AO、上一帧深度/速度                        │
└───────────────────────────────────┬─────────────────────────────────────────────────────┘
                                    ▼
┌─ 帧内 GPU（单 RDG/单命令缓冲，允许 Async Compute 重叠）─────────────────────────────────┐
│ ① DepthPrepass → SceneDepth（+ Velocity；VSM 标页的硬依赖）                             │
│ ② VSM Page Marking（屏幕深度逐像素/逐 froxel）→ PageRequestFlags / PageReceiverMasks     │
│ ③ VSM Physical Page Raster（Nanite 或非 Nanite 间接绘制）→ PhysicalPagePool + 每页 HZB   │
│ ④ GTAO Horizon Search + Integrate（纯深度法线，可 Async）→ 低分 AO                       │
│ ⑤ GTAO Bilateral Spatial Filter（device-Z 平面预测）→ ScreenSpaceAO                     │
│ ⑥ Early-Z / Main Shading：VSM Projection 采样阴影；AO 只乘间接光                         │
└───────────────────────────────────┬─────────────────────────────────────────────────────┘
                                    ▼
┌─ 帧后（下一帧输入）────────────────────────────────────────────────────────────────────┐
│ CacheManager->ExtractFrameData()：本帧页表/物理页列表 → 下一帧 PrevBuffers               │
│ GTAO History 轮转；VSM 页年龄 +1；静态页转缓存                                           │
└───────────────────────────────────────────────────────────────────────────────────────┘
```

**一句话总结**：VSM 是“**虚拟页表 + 物理页池 + 页级光栅 + 页级 HZB**”的四件套；GTAO 是“**纯深度法线 + 双边角搜索 + 解析弧积分 + 平面预测双边滤波**”的四段式。两者都**不依赖 CPU 回读**，都在同帧 GPU 上闭合。

### 1.2 VSM C++ 模块入口索引（UE 5.6 相对路径）

| 模块 | 入口/关键符号 | 职责 | 关键行号 |
|---|---|---|---|
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp` | `FVirtualShadowMapClipmap::Create`、`UpdateClipmapLevel`、`GetLevelRadius`、`GetMaxRadius` | 方向光 clipmap 的级数、半径、原点吸附、正交投影、保守剔除边界 | `199-208`（光向/基矩阵）、`230-239`（LOD 标定）、`305-306`（17 级）、`323-332`（原点整数化）、`342-460`（逐级循环）、`383`（`ViewRadiusZ`）、`425-426`（缓存钉死）、`445-447`（反向 Z 正交矩阵）、`470-482`（空视锥）、`484-487`（最大半径） `[S1]` |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | `BuildPageAllocations`、`RenderVirtualShadowMapsNanite`、`AllocatePageTable`、`ClearPageTable` | 每帧标页、页表重建、物理页分配、Nanite 页池光栅 | `1804-2575`（14 段闭环）、`1872-1884`（投影数据上传）、`1937-1948`（页表分配）、`2006-2017`（请求/掩码清零）、`2032-2051`（页矩形）、`2076-2101`（粗页）、`2103-2155`（灯格剪枝）、`2157-2324`（像素/froxel 标页）、`2328-2333`（页表重建）、`2340-2392`（物理页更新）、`2394-2408`（可用页打包）、`2414-2433`（新页映射）、`2435-2478`（Hmip）、`2488-2527`（页初始化）、`2546-2569`（反馈/UB）、`3231-3377`（Nanite 光栅）、`3253-3267`（页池作 RT）、`3306-3323`（视图压缩）、`829-836`（每页 HZB 1/4） `[S1]` |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp` | `UpdateClipmapLevel`、`ExtractFrameData`、动态分辨率偏置 | 跨帧缓存失效、深度范围钉死、页年龄阈值、全局 LOD 回退 | `82-101`（页/灯年龄、静态阈值）、`103-108`（NV reserved）、`110-123`（动态分辨率）、`186-256`（clipmap 失效 4 判据）、`213-252`（0.9 门限与沿用） `[S1]` |
| `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp` | `RenderVirtualShadowMaps`、`GatherClipmapIds`、局部光预算 | 帧内 VSM pass 编排、clipmap 排序、局部光 `MinMipLevel`/distant 判定 | `793-817`（入口）、`805`（BuildPageAllocations）、`816`（Render）、`672-724`（Nanite/非 Nanite/后处理）、`902-921`（clipmap id 首元素最细）、`210-221`（clip→view 尺度）、`284-290`（每灯 LOD bias）、`335-347`（保守 MinMipLevel）、`372-375`（shadow footprint 尺度）、`380-405`（多 view 取 min）、`407-428`（distant 判定）、`227-267`（最小堆轮转） `[S1]` |
| `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp` | 点光 6 面方向/上方向、屏幕半径 | 单遍点光阴影面表、面矩阵、局部光屏幕半径 | `1112-1130`（`CubeDirections` / `UpVectors`）、`1142-1155`（`FLookFromMatrix * FScaleMatrix`）、`1134`（90° 透视）、`4224-4236`（多 view 最大屏幕半径） `[S1]` |
| `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp` | `GetShadowDepthRenderingViewMatrices`、VSM cube face workaround | 点光 VSM 面矩阵补偿，保证与 shader 面序一致 | `2979-3005`（VSM 分支）、`2990`（`* FScaleMatrix(FVector(1, 1, -1))`） `[S1]` |
| `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp` | 帧内 pass 时间线 | DepthPrepass、BasePass、VSM、GTAO、光照的插入点 | `2100-2134`（prepass/resolve）、`2309`（主视图 prepass）、`2625`（BasePass）、`2763-2767`（水 prepass 必须在 VSM 前）、`2809-2824`（VSM 入口）、`2863-2873`（ExtractFrameData）、`2989`（RenderLights）、`2579`（GTAO before BasePass 仅 SSAO）、`2905`（GTAO after BasePass）、`2346`（GTAO Async 前半段） `[S1][S2]` |
| `Engine/Source/Runtime/Renderer/Private/LightRendering.cpp` | `RenderVirtualShadowMapProjectionMaskBits`、`AddClusteredDeferredShadingPass` | VSM 投影产 packed mask bits，光照立即消费 | `1491`、`1513` `[S1]` |
| `Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp` | `ScreenRadius` 计算 | 用距离而非投影位置，天然缩小相机背后的灯 | `92-99`、`101-109` `[S1]` |
| `Engine/Source/Runtime/Engine/Private/Components/SpotLightComponent.cpp` | 聚光屏幕半径 | 锥末端内切球近似，避免外接球高估 | `147-165` `[S1]` |
| `Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h` | `FReversedZOrthoMatrix` | 反向 Z 正交矩阵行布局 | `65-72` `[S1]` |
| `Engine/Source/Runtime/Core/Public/Math/Matrix.inl` | `FLookFromMatrix` | 把 LookDirection 写入视空间第 3 列 | `958-976` `[S1]` |

### 1.3 VSM Shader 入口索引（UE 5.6 相对路径）

| 文件 | 入口/关键函数 | 职责 | 关键行号 |
|---|---|---|---|
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf` | `GeneratePageFlagsFromPixels`、`GeneratePageFlagsFromFroxelsCS`、`MarkPage`、`MarkPageClipmap`、`MarkPageReceiverMask`、`MarkCoarsePages`、`PruneLightGridCS` | 从屏幕深度逐像素/逐 froxel 标页；方向光选级、局部光选面/选 mip；receiver mask；粗页兜底 | `445-450`（像素入口）、`467`（步进）、`470-473`（越界）、`492`（`LookupDeviceZ`）、`411-422`（位置重建）、`505-506`（unlit/背面）、`144-158`（选级）、`49-53`（求和后 floor）、`87-142`（`MarkPage`）、`76-85`（receiver mask）、`606-612`（膨胀抖动）、`125-141`（对角第二页）、`630-670`（方向光）、`673-744`（局部光）、`734-739`（spot/point 判定）、`741-742`（mip+标页）、`776-922`（froxel 版）、`938-1011`（粗页）、`328-384`（灯格剪枝） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush` | `CalcAbsoluteClipmapLevel`、`VirtualShadowMapCalcPixelFootprintLocal`、`GetMipLevelLocal`、`VirtualShadowMapGetNormalBiasLength`、`VirtualShadowMapGetCubeFace`、`SampleVirtualShadowMapLocal`、`ComputeVirtualShadowMapOptimalSlopeBias`、`ComputeOccluderDistance*` | 选级/选 mip 的公共数学、法线偏置、点光选面、局部光采样 | `15-21`（`log2` 级）、`33-55`（像素 footprint）、`57-72`（receiver 深度 mip）、`140-145`（normal bias）、`266-297`（斜率偏置）、`301-322`（遮挡距离）、`324-333`（`GetCubeFace`）、`452-525`（局部光采样） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush` | `TraceLocalLight`、`VirtualShadowMapGetClampedRayDistanceScaleLocal`、`ShadowRayCastSpotLight`、`ShadowRayCastPointLight`、跨面双面追踪 | 局部光 SMRT 软阴影、射线长度钳制、点光跨面 | `278-287`（射线钳制）、`289-488`（`TraceLocalLight`）、`300-305`（光型/锥轴）、`311-315`（点光选面）、`328-332`（深度函数尺度/偏置）、`343-347`（每射线样本）、`384-424`（射线起止/追踪）、`480-483`（结果）、`149-184`（双面状态）、`208-247`（跨面判定） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush` | 方向光 SMRT、背面剔除 | 方向光射线长度、最小 sinα 容差 | `229`（`RayLength`）、`167-173`（`MinSinAlpha=0.1`） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf` | `ProjectLight`、`VirtualShadowMapScreenRayCast`、normal bias 使用点 | 投影入口、屏幕空间射线预推、SSS 跳过 normal bias | `179`（`ProjectLight`）、`247-250`（SSS）、`249`（normal bias）、`261-266`（屏幕射线）、`806`（`ScreenRayLengthWorld`） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf` | `UpdatePhysicalPages`、`PackAvailablePages`、`AllocateNewPageMappings`、4 链表 | 物理页生命周期、LRU/年龄、页表回填、页池耗尽分支 | `34-43`（链表）、`34-105`（push/pop）、`227-415`（更新）、`272-331`（年龄/失效）、`343-351`（detail 不一致）、`402-414`（空页→AVAILABLE）、`429`（pop）、`439-452`（分配/标志）、`467-474`（页池耗尽） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf` | `CullPerPageDrawCommandsCs`、`VirtualShadowMapGetMarkPageDirtyFlags`、页级剔除 | 非 Nanite 的逐页间接绘制、HZB/页掩码剔除、dirty flags | `150`（入口起始）、`279-316`（页级剔除）、`320`（dirty flags） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush` | `ShadowEncodePageTable`/解码、`ShadowVirtualToPhysicalUV` | 32-bit 页表 ABI、Hmip 回退 | `221-265`（位域）、`242-254`（两种编码）、`314-328`（`LODOffset` 回退） `[S1]` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTCommon.ush` | SMRT 公共模板 | 软阴影射线步进模板 | 由 `[S1]` 索引；Maho 已移植到 `VsmMath.h:819` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush` | `InvalidateInstancePages` | GPU 侧实例失效：盒剔除、页掩码、HZB、写请求标志 | `41-155`（主体）、`71-76`（盒剔除）、`114`（页掩码）、`116-136`（HZB）、`140`（`InterlockedOr`） `[S1]` |
| `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h` | 常量、`GetMipLevelLocal` | C++/HLSL 共享的页大小、最大分辨率、mip 数、mip 模式 | `11-19`（页/分辨率/mip）、`55`（单页 VSM 上限）、`69-76`（统计）、`137-155`（`GetMipLevelLocal`） `[S1]` |

### 1.4 GTAO 模块入口索引（UE 5.6 相对路径）

| 模块 | 入口/关键符号 | 职责 | 关键行号 |
|---|---|---|---|
| `Engine/Shaders/Private/PostProcessAmbientOcclusion.usf` | `GTAOCombinedCS`、`GTAOInnerIntegratePS`、`HorizonSearchCS`、`GTAOSpatialFilterCS`、`GTAOTemporalFilterCS`、`GTAOUpsamplePS`、`GetNormal`、`SearchForLargestAngleDual_HZB`、`ComputeInnerIntegral`、`GetRandomVector` | GTAO 全部 shader 入口与数学内核 | `934-949`（Combined）、`1016-1021`（InnerIntegrate PS）、`1131-1147`（HorizonSearch）、`1421-1580`（SpatialFilter）、`1319-1337`（Temporal）、`1364-1367`（Upsample）、`601-639`（`GetNormal`）、`648-694`（非 HZB 搜索）、`697-768`（HZB 搜索）、`771-795`（弧积分）、`799-802`（IGN）、`812-836`（随机向量）、`845-922`（单像素主循环） `[S2]` |
| `Engine/Shaders/Private/PostProcessAmbientOcclusionCommon.ush` | `TakeSmallerAbsDelta`、`ReconstructNormalFromDepthBuffer` | 深度重建法线的公共工具 | `65-71`（最小深度差）、`75-94`（世界空间法线）、`96`（未归一化注释） `[S2]` |
| `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.h` | `EGTAOType`、`EGTAOPass`、`FGTAOShaderParameters` | GTAO 阶段枚举、位掩码、参数结构 | `28-43`（类型）、`45-54`（pass 位掩码） `[S2]` |
| `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp` | `FSSAOHelper::GetGTAOPassType`、参数填充、各 pass 派发 | GTAO 调度类型、`ScreenSpaceAOParams`/`GTAOParams` 填充、RT 分配、dispatch | `89-155`（cvar 默认）、`284-308`（pass 类型）、`341-406`（`ScreenSpaceAOParams`）、`416-472`（`GTAOParams`）、`422-439`（时间旋转）、`442-444`（厚度）、`465-469`（角度数/sin/cos）、`476-509`（HZB 参数）、`1084-1179`（Combined）、`1183-1271`（InnerIntegrate）、`1275-1403`（HorizonSearch）、`1357-1490`（Temporal）、`1496-1611`（SpatialFilter）、`1615-1680`（Upsample） `[S2]` |
| `Engine/Source/Runtime/Renderer/Private/CompositionLighting/CompositionLighting.cpp` | `ProcessBeforeBasePass`、`ProcessAfterBasePass`、`ProcessAfterOcclusion` | GTAO 在帧内的插入点与 RT 生命周期 | `30-52`（cvar）、`640-687`（after BasePass）、`689-729`（async 前半段）、`713-718`（Horizon RT `PF_R8G8`） `[S2]` |
| `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp` | 帧内调度 | GTAO 插入点 | `2579`（before BasePass，仅 SSAO）、`2905`（after BasePass，GTAO 主链路）、`2346`（after Occlusion，async） `[S2]` |
| `Engine/Source/Runtime/Engine/Classes/Engine/Scene.h` | PPV 字段与钳制 | AO/GTAO 用户参数 | `2082-2135`（AO 字段）、`ClampMin/ClampMax` `[S2]` |
| `Engine/Source/Runtime/Engine/Private/Scene.cpp` | PPV 默认值 | AO/GTAO 默认参数 | `521-535` `[S2]` |

### 1.5 AO 消费端索引（只列与“仅调制间接光”直接相关的）

| 文件 | 关键符号 | 作用 | 行号 |
|---|---|---|---|
| `Engine/Shaders/Private/BasePassCommon.ush` | `ApplyBentNormal` | 材质 AO / bent normal 合成 `DiffOcclusion`、`SpecOcclusion` | `229-264`（核心 `237-263`） `[S2]` |
| `Engine/Shaders/Private/BasePassPixelShader.usf` | `ShadingOcclusion`、间接漫反射/高光、GBufferAO | AO 写入与间接项乘法 | `1338`、`1341`、`1447`、`1520`、`2096`、`2165` `[S2]` |
| `Engine/Shaders/Private/SkyLightingDiffuseShared.ush` | `SkyVisibility`、`SkyDiffuseLookUpMul/Add` | 天光漫反射与 AO 合流 | `32-83`（`64-83` 核心）、`68`、`73`、`79-80`、`135` `[S2]` |
| `Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf` | `SpecularOcclusion`、`GBufferAO * AmbientOcclusion` | 反射捕获镜面遮蔽 | `198-201`、`264`、`429`、`578`、`596` `[S2]` |
| `Engine/Shaders/Private/ReflectionEnvironmentShared.ush` | `GetSpecularOcclusion` | Lagarde 镜面遮蔽公式 | `131-134` `[S2]` |
| `Engine/Shaders/Private/DeferredLightingCommon.ush` | `SurfaceShadow` 初值、`GetShadowTerms`、simple light | 直接光与 AO 的边界 | `361`、`130`、`145`、`149`、`226`、`498-530` `[S2]` |
| `Engine/Shaders/Private/DiffuseIndirectComposite.usf` | `GetShadingOcclusion` | SSGI/Lumen 间接光遮蔽 | `163-190`、`181-182`、`298`、`302`、`593` `[S2]` |
| `Engine/Shaders/Private/Lumen/LumenScreenSpaceBentNormal.ush` | `IrradianceBounce1Rescale`、`SpecularOcclusion` | Lumen 多弹跳与锥-锥镜面遮蔽 | `12-27`、`29-52` `[S2]` |
| `Engine/Shaders/Private/MaterialTemplate.ush` | 材质 AO、Scene Texture AO 节点 | 材质 ORM.r 与屏幕 AO 两条入口 | `4050`、`3295` `[S2]` |
| `Engine/Shaders/Private/SceneTexturesCommon.ush` | `CalcSceneAO` | 材质节点读取屏幕 AO | `171-178` `[S2]` |

### 1.6 Maho 现有 VSM 入口（只读观察，未修改）

| 文件 | 关键符号/位置 | 现状 | 证据 |
|---|---|---|---|
| `<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmTypes.h` | `ZRangeScale = 1.0f` | **与 UE 默认 1000 差 1000 倍**，是低太阳角漏光的头号嫌疑 | `1113-1114` `[Maho]` |
| 同上 | `KVsmClipmapFirstLevel=6`、`LastLevel=22` | 与 UE 一致 | `123-126` `[Maho]` |
| 同上 | `KVsmMaxMipLevels=8`、`Level0DimPagesXY=128` | 与 UE 一致 | `81`、`236` `[Maho]` |
| 同上 | 页表位域编码 | S1 判断与 UE `PageAccessCommon.ush:221-265` 等价 | `181-534` `[Maho]` |
| 同上 | receiver mask | **4 words/page**，每个 2×2 象限一个 word，同时解析 X/Y；UE 是 2 words/page，Maho 为严格超集 | `86-118` `[Maho]` |
| `<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmMath.h` | `SafeZRangeScale=0.05`、`ViewRadiusZ=LevelRadius*Safe`、`VsmMakeReverseZOrtho` | 结构与 UE 同构，但默认值和下限错 | `271-278` `[Maho]` |
| 同上 | `VsmGetMipLevelLocal` | 与 UE `GetMipLevelLocal` 同构 | `741-763` `[Maho]` |
| 同上 | `VsmGetMipLevelLocalFromReceiver` | 与 UE receiver 深度 mip 同构 | `786-795` `[Maho]` |
| 同上 | `VsmMarkPageClipmap`、SMRT 模板、CPU resident map | 已有部分页标记/软阴影/缓存镜像 | `819`、`1041-1145` `[Maho]` |
| `<repo-root>/Plugins/VirtualShadowMap/Private/VirtualShadowMapModule.cpp` | `VsmGetCubeFaceDirection` | 面序已是 `+X,−X,+Y,−Y,+Z,−Z`，与 UE shader 面序兼容 | `140-151` `[Maho]` |

### 1.7 五条贯穿全文的工程原则

1. **GPU 是页表的唯一真相**：CPU 不生成、不回读、不上传页表；CPU 只上传“投影参数”和“失效意图”。任何 CPU page-table upload 都会引入一帧延迟。
2. **方向光的深度范围要按“接收点级半径”放大**：`ViewRadiusZ = LevelRadius × ZRangeScale`，`ZRangeScale=1000` 是 UE 调过的甜点值，不是可选优化。
3. **局部光的预算要花在“屏幕上有面积”的灯上**：用 `ScreenRadius`、保守 `MinMipLevel`、distant 单页轮转和灯格剪枝，而不是按灯数量硬截断。
4. **AO 只调间接光**：天光漫反射、反射捕获/IBL、Lumen/SSGI 间接项、无阴影灯的兜底；绝不乘有阴影的直接光，绝不乘自发光。
5. **所有“漏光/黑边”先查覆盖率，不先改采样**：VSM 的未映射页等价于全亮；GTAO 的黑边多来自深度重建跨前景/背景，而不是积分公式。

---

## ② UE 5.6 标准帧内流水线

### 2.1 UE 5.6 Deferred + VSM 的参考时间线

下表是 `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp` 中与 VSM/GTAO 相关的真实插入点（同一 `FRDGBuilder` 内）：

| 顺序 | 行号 | 动作 | 与 VSM/GTAO 的关系 |
|---:|---|---|---|
| 1 | `2100-2134` | `RenderPrepassAndVelocity` lambda：prepass → Nanite → `AddResolveSceneDepthPass(SceneTextures.Depth)` | 产出 `SceneDepthTexture`，是 VSM 标页和 GTAO 的硬输入 |
| 2 | `2130-2131` | `SceneTextures.SetupMode = ESceneTextureSetupMode::SceneDepth` + `CreateSceneTextureUniformBuffer(...)` | 后续 CS 可通过 `SceneTexturesStruct.SceneDepthTexture` 采样 |
| 3 | `2309` | `RenderPrepassAndVelocity(Views, ...)` 主视图 | 深度落盘 |
| 4 | `2346` | `ProcessAfterOcclusion` | GTAO Async 版本前半段（Horizon/Combined）在此派发；`CompositionLighting.cpp:689-729`，Horizon RT 为 `PF_R8G8` |
| 5 | `2579` | `ProcessBeforeBasePass` | **仅 SSAO**（含 Forward 模式）在 BasePass 前；GTAO 不走这里 |
| 6 | `2625` | `RenderBasePass(...)` | 写 GBuffer；GTAO 在 deferred 下通常在此之后 |
| 7 | `2763-2767` | 注释：单层水深度 prepass **必须在 VSM page allocation 之前** | 水面/半透附加深度的顺序约束 |
| 8 | `2809-2824` | `RenderShadowDepthMaps(..., RenderVirtualShadowMapsFunc)`；lambda 内 `2817` 先 `RenderFrontLayerTranslucency(..., true)`，`2819` 再 `ShadowSceneRenderer.RenderVirtualShadowMaps(...)` | VSM 标页 + 光栅入口 |
| 9 | `2863-2873` | `CacheManager->ExtractFrameData(...)` | 本帧页表/物理页列表 → 下一帧 `PrevBuffers` |
| 10 | `2905` | `ProcessAfterBasePass` | **GTAO 主链路**：BasePass 之后、Deferred Lighting 之前（`CompositionLighting.cpp:640-687`） |
| 11 | `2989` | `RenderLights(GraphBuilder, SceneTextures, LightingChannelsTexture, SortedLightSet)` | 延迟光照在这里读 VSM 投影结果 |

`FShadowSceneRenderer::RenderVirtualShadowMaps` 的内部顺序固定（`Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:793-817`）：

```text
805  VirtualShadowMapArray.BuildPageAllocations(GraphBuilder, SceneRenderer.GetActiveSceneTextures(), ...)
816  RenderVirtualShadowMaps(...)   // 672-724: Nanite(709) → NonNanite(720) → PostRender(723, HZB 构建)
```

### 2.2 面向 Maho 的目标流水线（按图移植的主图）

> 这张图是 Maho 的目标形态：**DepthPrepass → VSM GPU 标页 + 光栅 & GTAO + 空间滤波 → Early-Z 主着色**。UE 的纯深度 GTAO 路径（`r.GTAO.UseNormals=0`，`EAsyncCombinedSpatial`）本来就设计成“EarlyZPass 之后即可跑”，因此这个目标形态有 UE 源码依据；不是在 UE 的 deferred 插入点之外凭空发明。

```text
┌──────────────────────────────── Frame N（单帧、单命令缓冲，允许 Async Compute）────────────────────────────────┐
│                                                                                                              │
│  [1] DepthPrepass                                                                                            │
│      ├─ 写 SceneDepth（Reverse-Z，near=1 / far=0）                                                           │
│      ├─ 可选写 Velocity（GTAO 时域用）                                                                        │
│      └─ Resolve / Barrier：depth → shader read                                                               │
│                                      │                                                                       │
│            ┌─────────────────────────┴──────────────────────────┐                                            │
│            ▼                                                    ▼                                            │
│  [2] VSM Page Marking（GPU CS，8×8）                    [3] GTAO Horizon Search + Integrate（GPU CS，8×8）      │
│      ├─ 读 SceneDepth + 法线/unlit mask                  ├─ 纯深度重建视空间法线（5 点 + 最小深度差）          │
│      ├─ 方向光：clipmap 选级 + MarkPage                  ├─ 世界半径 → 像素跨度                          │
│      ├─ 局部光：视锥/半径/背面剔除 + 选面 + 选 mip        ├─ 双向 horizon 搜索（HZB 可选）                     │
│      ├─ receiver mask 8×8 位打包                         ├─ ComputeInnerIntegral 解析弧积分                │
│      └─ 输出 PageRequestFlags / PageReceiverMasks        └─ 角度平均 + 距离淡出 → 低分 AO                     │
│            │                                                    │                                            │
│            ▼                                                    ▼                                            │
│  [4] VSM Physical Page Raster（间接绘制，可与 [3] 并行）  [5] GTAO Bilateral Spatial Filter（16×8，20×12 LDS）  │
│      ├─ 页池即 Render Target                             ├─ 局部平面预测（左右/上下选更平滑一侧）             │
│      ├─ Nanite：PhysicalPagePoolRDG                      ├─ device-Z 双边权重 1−saturate(|ΔZ|·20000)        │
│      ├─ 非 Nanite：逐页间接 draw                         ├─ 5×5 全 2D（不可分离）                           │
│      └─ 每页 HZB（1/4 页池）→ 下一帧页级剔除             └─ ×(π/2) 补偿 + Power/Intensity 包装 → ScreenSpaceAO │
│            │                                                    │                                            │
│            └─────────────────────────┬──────────────────────────┘                                            │
│                                      ▼                                                                       │
│  [6] Early-Z / Main Shading（Forward 或 Clustered Forward）                                                   │
│      ├─ VSM Projection：每盏灯采样阴影 mask（方向光 clipmap / 点光 6 面 / 聚光单面）                          │
│      ├─ 直接光：shadow mask × N·L × BRDF（AO 不参与有阴影直接光）                                              │
│      ├─ 间接漫反射：AOMultiBounce(BaseColor, ScreenAO) × 天光/SSGI                                            │
│      ├─ 间接镜面：GetSpecularOcclusion(NoV, Roughness², MaterialAO × ScreenAO) × IBL/反射捕获                  │
│      └─ 自发光：直接相加，不乘 AO                                                                             │
│                                                                                                              │
└──────────────────────────────────────────────────────────────────────────────────────────────────────────────┘

关键同步：
  DepthPrepass ──barrier──► VSM Marking / GTAO Horizon
  VSM Marking ──barrier──► VSM Page Raster
  VSM Page Raster ──barrier──► VSM Projection（主着色内）
  GTAO Spatial Filter ──barrier──► 主着色间接光项
  [3] 与 [4] 可并行；[5] 只依赖 [3]，不依赖主着色
```

### 2.3 “页表上传”的工业真相（移植第一红线）

**VSM 的页表从来不由 CPU 上传。** 它是纯 GPU 派生物：

- 页表是 `RWTexture2D<uint>`，格式 `PF_R32_UINT` + `TexCreate_AtomicCompatible`（`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1937-1948`）；
- 每帧 `ClearPageTable` 清零（`2328-2333`），再由 6/8 段 CS 重建；
- 跨帧持久状态只有 `PhysicalPageMetaData` + 4 条 `PhysicalPageLists`（LRU/AVAILABLE/EMPTY/REQUESTED，`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf:34-43`），通过 `CacheManager->GetPrevBuffers()`（`VirtualShadowMapArray.cpp:2356`）双缓冲传递；
- CPU 侧唯一读到的是 `GetPageTableMirror()`（调试/测试用）；
- 全链路唯一的 CPU→GPU 上传是 `FRDGScatterUploadBuffer` 逐 VSM 写 `FVirtualShadowMapProjectionShaderData`（`VirtualShadowMapArray.cpp:1872-1884`）——**上传的是投影参数，不是页表**。

> **移植裁决**：Maho/Vulkan 不要设计 CPU 页表回读、CPU page-table upload、CPU 每帧重建页表。只上传 `VsmProjectionData`（矩阵、级范围、bias、light id），页表用 `VK_FORMAT_R32_UINT` storage image + `atomicOr` 在 GPU 上重建。否则必然引入一帧延迟，并且在多 view/多灯下无法扩展。

### 2.4 `BuildPageAllocations` 的 11 段闭环

`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1804-2575`，按数据依赖可归并为 11 段（与 S1 的 14 段是同一流程的不同切分）：

1. **投影数据上传**：`FRDGScatterUploadBuffer` 写 `FVirtualShadowMapProjectionShaderData`（`1872-1884`）。
2. **请求/接收掩码分配 + 清零**：`PageRequestFlagsRDG`、`PageReceiverMasksRDG`（`2006-2017`）。
3. **页矩形初始化**：`InitPageRectBounds`（`2032-2051`）。
4. **逐 View 标页**：`MarkCoarsePages`（`2076-2101`，注释明确“必须最先跑”）→ `PruneLightGrid`（`2103-2155`）→ `GeneratePageFlagsFromPixels` / `...FromFroxels`（`2157-2324`）。
5. **页表/页标志重建**：`PageTableRDG` / `PageFlagsRDG` 分配 + 清零（`2328-2333`）——**每次重建，不是增量**。
6. **物理页更新**：`UpdatePhysicalPages`（`2340-2392`）：读上一帧 `PrevPhysicalPageLists` + 本帧 `PageRequestFlags`，决定每个物理页的失效/保留。
7. **可用页打包**：`PackAvailablePages`（`2394-2408`）→ `AppendPhysicalPageLists(true)`（`2410-2412`）。
8. **新页映射**：`AllocateNewPageMappings`（`2414-2433`）：给本帧新请求的虚拟页分配物理页并回填页表项。
9. **层级页标志**：`GenerateHierarchicalPageFlags`（`2435-2461`）+ `PropagateMappedMips`（`2463-2478`）→ 建 Hmip 层级页标志/粗糙 mip 回退链。
10. **物理页初始化**：`SelectPagesToInitialize`（`2488-2508`）+ 间接 dispatch `InitializePhysicalMemoryIndirect`（`2509-2527`）。
11. **反馈/统计/UB**：反馈统计（`2546-2563`）→ `AppendPhysicalPageLists(false)`（`2565-2567`）→ `UpdateCachedUniformBuffers`（`2569`）。

### 2.5 为什么 VSM 不会延迟一帧：三条硬理由

1. **依赖同帧深度**：标页 CS 绑定的就是 `BaseParameters.SceneTexturesStruct = SceneTextures.UniformBuffer`（`VirtualShadowMapArray.cpp:2166`），其 `SceneDepthTexture` 由 `DeferredShadingRenderer.cpp:2133` 的 Resolve 产出；RDG 自动插入 barrier，深度→标页是硬依赖。
2. **同帧消费**：投影 pass 在 `RenderLights` 内部（`Engine/Source/Runtime/Renderer/Private/LightRendering.cpp:1491` `RenderVirtualShadowMapProjectionMaskBits`）产出 packed mask bits（4bpp/light，`GetPackedShadowMaskFormat` `LightRendering.cpp:803-821`），紧随其后 `1513` `AddClusteredDeferredShadingPass(..., VirtualShadowMapMaskBits, ...)` 消费。
3. **唯一“跨帧”的是性能，不是正确性**：静态/动态页缓存复用（正确性由失效标记保证）、distant light 轮转（最多 N 帧，见 §3.4.4）、HZB 用上一帧（只是遮挡剔除加速）。

### 2.6 GTAO 的插入点与 Async 形态

- `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp:284-308` `FSSAOHelper::GetGTAOPassType`：
  - `r.AmbientOcclusion.Method == 1` 才走 GTAO，否则 `EOff`；
  - `r.GTAO.UseNormals == 1` → `EAsyncHorizonSearch`（要 GBuffer 法线，搜索在 Async，积分/滤波在 Gfx）；
  - `r.GTAO.UseNormals == 0` → `EAsyncCombinedSpatial`（纯深度法线，**整条链在 Async Compute**）；
  - 无 Async 硬件 → `ENonAsync`。
- `DeferredShadingRenderer.cpp:2905` `ProcessAfterBasePass` 是 deferred 下 GTAO 主链路；`2346` `ProcessAfterOcclusion` 是 Async 前半段。
- `PostProcessAmbientOcclusion.cpp:32-38` 的 cvar 帮助文本明说：`UseNormals=0` “does not use normals which allows it to run right after EarlyZPass (better performance when used with AsyncCompute)”。
- **Maho 目标**：采用 `UseNormals=0` 的纯深度形态，把 GTAO 放在 DepthPrepass 之后、Early-Z 主着色之前；这与 UE 的 Async Combined 路径同构。

**GTAO 各 pass 的输入/输出（精确）**：

| Pass | 入口/派发 | 输入 | 输出 | 线程组 |
|---|---|---|---|---|
| HorizonSearch + Integrate（合并） | `GTAOCombinedCS`（`PostProcessAmbientOcclusion.usf:934-949`；派发 `PostProcessAmbientOcclusion.cpp:1084-1179`） | `FSceneTextureUniformParameters`（SceneDepth + GBufferA）、`FHZBParameters`（`GetHZBParametersForAO`，`PostProcessAmbientOcclusion.cpp:476-509`，`EHZBType::FurthestHZB`）、Substrate、`FSSAOShaderParameters`、`FGTAOShaderParameters` | `PF_G8`（`PostProcessAmbientOcclusion.cpp:1139/1145`），尺寸 = `DownscaleFactor` 降采样视口（`1132`） | 8×8（`1099-1100`） |
| Integrate（分离路径） | `GTAOInnerIntegratePS`（`PostProcessAmbientOcclusion.usf:1016-1021`；派发 `PostProcessAmbientOcclusion.cpp:1183-1271`） | 上一步 `HorizonsTexture`（R8G8，point/clamp，`1254-1255`）+ SceneDepth + GBufferA | `PF_G8` | PS 全屏 |
| HorizonSearch（仅搜索） | `HorizonSearchCS`（`PostProcessAmbientOcclusion.usf:1131-1147`；派发 `PostProcessAmbientOcclusion.cpp:1275-1403`） | SceneDepth + HZB | `PF_R8G8`，存 `Angles/PI`（`PostProcessAmbientOcclusion.usf:1102, 1114, 1117-1118`） | 8×8 |
| SpatialFilter | `GTAOSpatialFilterCS`（`PostProcessAmbientOcclusion.usf:1421-1580`；派发 `PostProcessAmbientOcclusion.cpp:1496-1611`） | AO（`PF_G8`）+ **全分辨率 SceneDepth**（`InputDepth=SceneDepth`，`1597`）+ `FSSAOShaderParameters` | `PF_G8`（`1552`） | `16×8`（usf 写死 `[numthreads(16,8,1)]`，`1421`） |
| TemporalFilter | `GTAOTemporalFilterCS`（`PostProcessAmbientOcclusion.usf:1319-1337`；派发 `PostProcessAmbientOcclusion.cpp:1357-1490`） | AO + `ZCurrTexture` + `SceneVelocityTexture`（`CommonParameters.SceneVelocity` = `GBufferVelocityTexture`，`CompositionLighting.cpp:157`）+ History | `PF_G8` 历史缓冲（`FGTAOTAAHistory`，`Engine/Source/Runtime/Renderer/Private/SceneRendering.h:970-971, 1170-1171`） | 8×8 |
| Upsample | `GTAOUpsamplePS`（`PostProcessAmbientOcclusion.usf:1364-1367`；派发 `PostProcessAmbientOcclusion.cpp:1615-1680`） | 低分 AO；`GTAOUpsamplePixelSize = 1/InputViewport.Extent`（`1661`），bilinear+clamp（`1660`） | 直接写 `FinalTarget`（`SceneTextures.ScreenSpaceAO`） | PS |

### 2.7 帧预算与重叠建议

| 阶段 | 依赖 | 可重叠 | 预算建议 |
|---|---|---|---|
| DepthPrepass | 无 | 否 | 必须最先 |
| VSM Page Marking | SceneDepth | 与 GTAO Horizon 并行 | 8×8 CS；像素步进 2×2 时 1/4 像素 |
| VSM Page Raster | PageTable/Flags | 与 GTAO Horizon/Integrate 并行 | 间接绘制；页池即 RT |
| GTAO Horizon/Integrate | SceneDepth | 与 VSM Raster 并行 | 8×8 CS；2 个角度默认 |
| GTAO Spatial Filter | 低分 AO + 全分辨率深度 | 与 VSM Raster 尾部重叠 | 16×8 CS；20×12 LDS |
| Early-Z 主着色 | VSM projection + AO | 否 | 必须等两者完成 |

---

## ③ VSM 核心数据结构、方向光正交深度范围、点光 6 面选面与视锥优先排序

### 3.1 常量、页表与物理页池

#### 3.1.1 全局常量（`Engine/Shaders/Shared/VirtualShadowMapDefinitions.h:11-19`）

| 常量 | 值 | 含义 |
|---|---:|---|
| `VSM_LOG2_PAGE_SIZE` | `7` | 页边长 `2^7 = 128` texel |
| `VSM_LEVEL0_DIM_PAGES_XY` | `128` | 最细级每轴 128 页 → 16384 texel |
| `VSM_VIRTUAL_MAX_RESOLUTION_XY` | `16384` | 虚拟最大分辨率 |
| `VSM_MAX_MIP_LEVELS` | `8` | mip 0..7 |
| `VSM_MAX_SINGLE_PAGE_SHADOW_MAPS` | `8192` | distant 单页 VSM 上限（`Definitions.h:55`） |

#### 3.1.2 页表 ABI（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush:221-265`）

每个页表项 32 bit：

| 位段 | 字段 | 含义 |
|---|---|---|
| `[0:9]` | `PhysX` | 物理页池 X 坐标（10 bit） |
| `[10:19]` | `PhysY` | 物理页池 Y 坐标（10 bit） |
| `[20:25]` | `LODOffset` | 该虚拟页可回退到的 mip 偏移（6 bit） |
| `[26:29]` | 保留 | — |
| `[30]` | `ValidForRendering` | 本 LOD 是否可直接渲染 |
| `[31]` | `AnyLODValid` | 是否有任何 LOD 可用（Hmip 指针） |

两种编码（`PageAccessCommon.ush:242-254`）：

- “本 LOD 可渲染”：写 `PhysX/PhysY + ValidForRendering`；
- “Hmip 指针”：写 `PhysX/PhysY + LODOffset + AnyLODValid`，由 `PropagateMappedMips` 写入。

`ShadowVirtualToPhysicalUV` 在 `LODOffset` 上回退（`PageAccessCommon.ush:314-328`），这是“细 mip 没页时用粗 mip”的唯一合法路径。

#### 3.1.3 物理页池

- `MaxPhysicalPages` 默认 **2048**（`VirtualShadowMapArray.cpp:91-100`）。
- 池宽 `PhysicalPagesX = GetPhysicalMaxWidth()/128`（POT），高按需（`680-685`）；`PhysicalPageRowShift/Mask` 用移位替代整数除（`709-710`）。
- 可选 NV reserved resource（`VirtualShadowMapCacheManager.cpp:103-108`）；静态/动态分缓存时数组 2 层、可视化 3 层（`741`）。
- 4 条链表：`LRU / AVAILABLE / EMPTY / REQUESTED`，各 `MaxPhysicalPages+1`，末元素充当计数器（`VirtualShadowMapPhysicalPageManagement.usf:34-105`）。

```text
PhysicalPagePool（2048 页，每页 128×128）
┌──────────────┬──────────────┬──────────────┬──────────────┐
│ Page 0       │ Page 1       │ ...          │ Page 2047    │
│ 128×128 R32  │ 128×128 R32  │              │ 128×128 R32  │
└──────────────┴──────────────┴──────────────┴──────────────┘
        ▲                ▲
        │                │
   PageTable[virtual] ──┘   （GPU 唯一真相；每帧重建）

PhysicalPageLists（4 条，GPU 原子 push/pop）
  LRU        ：按最近使用排序，供 bAllocateViaLRU 复用
  AVAILABLE  ：已释放、可立即分配
  EMPTY      ：空页，打包进 AVAILABLE
  REQUESTED  ：本帧被请求、等待分配
```

#### 3.1.4 缓存年龄常量

| 项 | 默认 | 出处 |
|---|---:|---|
| `r.Shadow.Virtual.Cache.MaxPageAgeSinceLastRequest` | `1000` 帧 | `VirtualShadowMapCacheManager.cpp:82-88` |
| `r.Shadow.Virtual.Cache.MaxLightAgeSinceLastRequest` | `10` 帧 | `VirtualShadowMapCacheManager.cpp:90-95` |
| `r.Shadow.Virtual.Cache.FramesStaticThreshold` | `100` 帧 | `VirtualShadowMapCacheManager.cpp:97-101` |
| `r.Shadow.Virtual.DynamicRes.MaxResolutionLodBias` | `2.0` | `VirtualShadowMapCacheManager.cpp:110-123` |
| `r.Shadow.Virtual.DynamicRes.MaxPagePoolLoadFactor` | `0.85` | 同上 |

### 3.2 方向光 clipmap 正交深度范围

#### 3.2.1 光空间约定

`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp`：

```cpp
// 199
LightDirection = Proxy->GetDirection().GetSafeNormal();
// 202-206
FaceMatrix = {
    (0, 0, 1, 0),
    (0, 1, 0, 0),
    (-1, 0, 0, 0),
    (0, 0, 0, 1)
};
// 208
WorldToLightViewRotationMatrix = WorldToLightRotationMatrix * FaceMatrix;
```

净效果：**视空间 +Z = 光传播方向（背离光源）**；near 平面在朝光一侧（负 Z），far 平面在背光侧（正 Z）。

#### 3.2.2 级半径与级数

```cpp
// 160-165
GetLevelRadius(L) = 2^(L+1)          // UE 单位 cm
// 44-55
FirstLevel = 6;  LastLevel = 22;     // 默认
// 305-306
LevelCount = LastLevel - FirstLevel + 1 = 17
```

| 级 | 半径（cm） | 半径（m） | 用途 |
|---:|---:|---:|---|
| 6 | 128 | 1.28 | 最细，近景 |
| 9 | 1,024 | 10.24 | 中近景 |
| 13 | 16,384 | 163.84 | 百米级 |
| 14 | 32,768 | 327.68 | 300 m 级 |
| 22 | 8,388,608 | 83,886.08 | 约 84 km，最粗 |

#### 3.2.3 正交投影公式（核心）

逐级循环（`VirtualShadowMapClipmap.cpp:342-460`）：

```cpp
RawLevelRadius = GetLevelRadius(AbsoluteLevel);          // 347
HalfLevelDim   = 2.0 * RawLevelRadius;                   // 349，正交 XY 半宽
SnapSize       = RawLevelRadius;                         // 350
ViewRadiusZ    = RawLevelRadius * ViewRadiusZScale;      // 383，深度半跨；ZRangeScale 默认 1000

// 缓存命中时改用缓存值，把深度范围“钉死”，不随相机呼吸：
ViewCenterDeltaZ = ViewCenter.Z - Clipmap.ViewCenterZ;  // 425
ViewRadiusZ      = Clipmap.ViewRadiusZ;                  // 426

// 默认路径（444-447）：
ZScale  = 0.5 / ViewRadiusZ;
ZOffset = ViewRadiusZ + ViewCenterDeltaZ;
Level.ViewToClip = FReversedZOrthoMatrix(HalfLevelDim, HalfLevelDim, ZScale, ZOffset);
```

`FReversedZOrthoMatrix` 的真实行布局（`Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h:65-72`）：

```text
row2 = (0, 0, -ZScale, 0)
row3 = (0, 0, 1 - ZOffset*ZScale, 1)
```

因此：

```text
depth = 1 − ZScale · (z + ZOffset)
```

代入 `ZScale = 0.5/ViewRadiusZ`、`ZOffset = ViewRadiusZ + ΔZ`：

```text
depth(z) = 1 − (z + ViewRadiusZ + ΔZ) / (2·ViewRadiusZ)

近平面 depth=1  ⇔  z = −(ViewRadiusZ + ΔZ)      （朝光侧）
远平面 depth=0  ⇔  z = +ViewRadiusZ − ΔZ        （背光侧）
总深度跨度      = 2·ViewRadiusZ = 2·RawLevelRadius·ZRangeScale
```

> **移植关键**：`HalfLevelDim` 是 XY 半宽，矩阵 XY 缩放应为 `1/HalfLevelDim`；不要把 `2*HalfLevelDim` 再乘一次，否则 clipmap 的 XY 覆盖会缩小一半。

#### 3.2.4 强制失效 + 紧致剔除路径

仅在 `ForceInvalidateDirectional=1` 时（`VirtualShadowMapClipmap.cpp:433-441`）：

```cpp
CullingEndDistance = GetLevelRadius(AbsoluteLevel - ResolutionLodBias);
ViewRangeZ = CullingEndDistance + ViewRadiusZ;
ZScale = 1.0 / ViewRangeZ;
ZOffset = ViewRadiusZ;
```

这只把**背光侧**收紧到 `CullingEndDistance`，**朝光侧 near 仍然是 `−ViewRadiusZ`，永不收紧**。这是低太阳角不漏遮挡体的第二道保护。

`DynamicDepthCullRange` 默认 `X=0, Y=FLT_MAX`（`428-429`，即完全不做动态深度剔除）；只有 `bUseReceiverMask && bCullDynamicTightly` 才写 `.X`（`450-456`），且只写**下限**。receiver mask 两个开关默认都关（`VirtualShadowMapClipmap.cpp:145-150` 方向光 false；`VirtualShadowMapArray.cpp:515-520` 局部光 false）。

#### 3.2.5 为什么 100~300 m 遮挡体不会被近平面裁掉（正确证明）

关键几何事实：在正交光视空间里，光源方向就是 Z 轴。任一点 `p` 与其阴影接收点 `r = p + w·L`（L=光向）的**光空间 XY 完全相同，只差 Z**。所以“某接收点全部可能的遮挡体”恰好排列在一条 Z 轴上 → **X/Y 范围管不了漏光，唯一决定遮挡体是否被裁掉的就是 Z 跨度**。

对 300 m 水平距离、100 m 高墙、3.3° 仰角：

```text
p − r = (300, 0, 100) m
L     = (cos3.3°, 0, −sin3.3°) ≈ (0.99834, 0, −0.05756)
Z偏移 = dot(p − r, L) ≈ 300·0.99834 − 100·0.05756
      ≈ 299.50 − 5.76 ≈ 293.74 m
```

> **校正**：`[S1]` 写的 `100/tan(3.3°) ≈ 1734 m` 是**地面阴影长度**，不是光空间 Z 偏移。把 1734 m 当作深度预算需求会高估 5.9 倍。正确的需求是约 **294 m**。

数值表（UE 单位 cm，`ZRangeScale=1000`；`d_cm = d_m × 100`，级别按 `log2(d_cm)` 取）：

| 接收点距离 d | 选中级 `L=floor(log2 d_cm)` | `RawLevelRadius=2^(L+1)` | `ViewRadiusZ=Raw·1000` | 294 m 遮挡体是否在范围内 |
|---:|---:|---:|---:|---|
| 1 m | 6 | 128 cm = 1.28 m | 1,280 m | ✅ 4.3× 余量 |
| 5 m | 8 | 512 cm = 5.12 m | 5,120 m | ✅ 17× 余量 |
| 100 m | 13 | 16,384 cm = 163.84 m | 163,840 m | ✅ 557× 余量 |
| 300 m | 14 | 32,768 cm = 327.68 m | 327,680 m | ✅ 1,114× 余量 |

不变式（更准确地说）：

```text
d_cm = d_m × 100
RawLevelRadius = 2^(floor(log2 d_cm)+1) ∈ (d_cm, 2·d_cm]
从而 1000·d_cm < ViewRadiusZ ≤ 2000·d_cm
```

即 `ViewRadiusZ` 至少是接收点距离（以 cm 计）的 1000 倍，而不是 S1 写的“约 2000 倍”；上界才是 2000 倍。

#### 3.2.6 另外两道“绝不丢遮挡体”的保护

1. **方向光 clipmap 实际上不做视锥剔除**（`VirtualShadowMapClipmap.cpp:470-482`）：
   ```cpp
   ViewFrustumBounds = FConvexVolume();                       // 空，即不裁
   BoundingSphere    = FSphere(ViewOrigin, GetMaxRadius());   // 484-487
   GetMaxRadius()    = GetLevelRadius(last) ≈ 84 km
   ```
   源码注释（`472-479`）明说：*“as soon as the camera looks vaguely towards or away from the light direction, the extruded frustum effectively covers the whole world … we instead just pick an extremely conservative frustum.”*
   → **移植时若给 clipmap 加了“紧凑视锥剔除”，就是 3.3° 漏光的第二个根因。**
2. **深度范围跨帧钉死**（`VirtualShadowMapCacheManager.cpp:186-256`）：仅当 `DeltaZ + LevelRadius > 0.9 * Clipmap.ViewRadiusZ`（`217`）或半径变化（`228`）才失效；否则沿用缓存的 `ViewCenterZ/ViewRadiusZ`（`249`）。避免相机移动导致深度范围“呼吸”进而逐帧失效/闪烁。

#### 3.2.7 Maho `ZRangeScale=1.0` 的根因定位

`<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmTypes.h:1113-1114`：

```cpp
/// @brief The fraction of the level radius used as the Reverse-Z half range (`1.0` = the full radius).
float ZRangeScale = 1.0f;
```

`<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmMath.h:271-278`：

```cpp
SafeZRangeScale = (ZRangeScale > 0.05) ? ZRangeScale : 0.05;
ViewRadiusZ     = Level.LevelRadius * SafeZRangeScale;
Level.ViewToClip = VsmMakeReverseZOrtho(HalfLevelDim, CenterZ - ViewRadiusZ, CenterZ + ViewRadiusZ);
```

结构与 UE 一致，**只有默认值差了 1000 倍**：UE = `1000.0`（`VirtualShadowMapClipmap.cpp:71-76`），Maho = `1.0`。

后果推演（5 m 室内接收点、300 m 外 100 m 高墙、3.3°）：

- Maho 当前 `ViewRadiusZ = LevelRadius = 5.12 m`（5 m 接收点，level 8）；
- 遮挡体光空间 Z 偏移约 `294 m`；
- `294 m ≫ 5.12 m` → **遮挡体落在近平面之外 → 墙不投影 → 室内漏光**。

这与“3.3° 低太阳角 + 百米外外墙 + 室内漏光”完全吻合。修复不是改采样，而是把 `ZRangeScale` 改回 `1000.0f`，并把 `SafeZRangeScale` 下限从 `0.05` 抬到 `10.0`（UE 注释：*“Should generally be at least 10 or it will result in excessive cache invalidations”*）。代价是 float32 反向 Z 的精度下降与潜在闪烁（UE 同注释警告 *“Values that are too large cause depth imprecisions and shadow flickering”*），1000 是 UE 调过的甜点值。

### 3.3 点光 6 面选面与局部光阴影采样

#### 3.3.1 `GetCubeFace` 精确公式（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:324-333`）

```hlsl
uint VirtualShadowMapGetCubeFace( float3 Dir )
{
    // TODO use v_cubeid_f32( Dir )
    if( abs(Dir.x) >= abs(Dir.y) && abs(Dir.x) >= abs(Dir.z) )
        return Dir.x > 0 ? 0 : 1;
    else if( abs(Dir.y) > abs(Dir.z) )
        return Dir.y > 0 ? 2 : 3;
    else
        return Dir.z > 0 ? 4 : 5;
}
```

约定与陷阱：

- **面序：0=+X, 1=−X, 2=+Y, 3=−Y, 4=+Z, 5=−Z**。这与 GL 的 `TEXTURE_CUBE_MAP_POSITIVE_X..NEGATIVE_Z` 次序相同，但符号判定用 `>`，因此 `Dir.x==0` 归到负侧。
- **第一分支三处 `>=`，第二分支严格 `>`**。这是确定性 tie-break；移植时若把第一分支写成 `>`，轴向射线会落到另一面，在轴对齐盒子上表现为单像素跳面/接缝。
- **入参语义：光源→接收者的方向**。`SampleVirtualShadowMapLocal` 传 `ShadowTranslatedWorldPosition`（`ProjectionCommon.ush:466-470`）；`TraceLocalLight` 传 `-ToLight`（`ProjectionSpot.ush:311-315`）。

#### 3.3.2 C++ 侧 6 面朝向与 shader 面序的对齐推导

物理面序表（`Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp:1112-1130`）：

```cpp
const static FVector CubeDirections[6] = {
    (-1,0,0), (1,0,0), (0,-1,0), (0,1,0), (0,0,-1), (0,0,1)
};
const static FVector UpVectors[6] = {
    (0,1,0), (0,1,0), (0,0,-1), (0,0,1), (0,1,0), (0,1,0)
};
```

面矩阵构造（`ShadowSetup.cpp:1142-1155`）：

```cpp
WorldToLightMatrix = FLookFromMatrix(LightPos, CubeDirections[i], UpVectors[i])
                   * FScaleMatrix(FVector(1,-1,1));
```

`OnePassShadowFaceProjectionMatrix = FReversedZPerspectiveMatrix(PI/4, 1, 1, 1, LightRadius)`（`1134`，90° FOV，`tan(45°)=1` 恰好覆盖整面）。

`FLookFromMatrix` 把 `LookDirection` 写入视空间第 3 列（`Engine/Source/Runtime/Core/Public/Math/Matrix.inl:958-976`）→ **面 0 的“看向”是 −X**，与 shader 的 `0 = +X` 表面上矛盾。

VSM 专用的关键补偿：`GetShadowDepthRenderingViewMatrices(CubeFaceIndex, bUseForVSMCubeFaceWorkaround=true)`（`Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp:2979-3005`）在 `2990` 行额外乘：

```cpp
MatricesInitializer.ViewRotationMatrix =
    OnePassShadowViewMatrices[i] * FScaleMatrix(FVector(1, 1, -1));
```

净效果：

```text
LookFrom · diag(1,−1,1) · diag(1,1,−1)
= LookFrom · diag(1,−1,−1)
det = +1（绕视空间 X 轴 180° 旋转）
第 2、3 列同时取反
→ 面 i 的有效朝向 = −CubeDirections[i]
= {+X, −X, +Y, −Y, +Z, −Z}
```

与 §3.3.1 的 shader 面序**逐位一致**。

> **移植结论**：shader 的 `GetCubeFace` 顺序必须与“C++ 侧 6 个面 VSM 槽位顺序”绑定，而该顺序等价于 `+X,−X,+Y,−Y,+Z,−Z`；**不要直接抄 `CubeDirections` 表**——那是非 VSM 单遍点光阴影用的，带相反的看向与 Y 翻转。
>
> **Maho 现状**：`<repo-root>/Plugins/VirtualShadowMap/Private/VirtualShadowMapModule.cpp:140-151` 的 `VsmGetCubeFaceDirection` 正是 `+X,−X,+Y,−Y,+Z,−Z`，与 UE shader 面序已兼容，此项无需改；但务必确认其面投影矩阵同样做了 `diag(1,−1,−1)` 等价变换，否则 UV 会镜像。

#### 3.3.3 局部光采样链（无 SMRT 时）

`SampleVirtualShadowMapLocal`（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:452-525`）：

```hlsl
460  RayStartDistance = max(RayStartDistance, 0.0);
463  ViewToShadowTranslation = DFFastLocalSubtractDemote(
         ProjectionData.PreViewTranslation, PrimaryView.PreViewTranslation);
464  ShadowTranslatedWorldPosition = TranslatedWorldPosition + ViewToShadowTranslation;
466-470 if (LightType != LIGHT_TYPE_SPOT)
         VirtualShadowMapId += VirtualShadowMapGetCubeFace(ShadowTranslatedWorldPosition),
         重取 ProjectionData;
473-474 ShadowUVz = mul(..., TranslatedWorldToShadowUVMatrix); xyz /= w;   // 仅局部光需要透视除
480-484 MipLevel = (SceneDepth >= 0)
         ? VirtualShadowMapGetMipLevelLocalFromReceiver(...)
         : 0;
486  SmSample = SampleVirtualShadowMap(
         VSMId, ShadowUVz.xy, max(MipLevel, ProjectionData.MinMipLevel));
498-503 OptimalSlopeBias = ComputeVirtualShadowMapOptimalSlopeBias(
         VSMId, SmSample, Pos, GeoNormal);   // 2.0*max(0,dot(slopeUV,texelCenterOffsetUV))
505  RayStartBias = -RayStartDistance * ProjectionData.ShadowViewToClipMatrix._33 / ShadowUVz.w;
506  BiasedDepth  = SmSample.Depth - OptimalSlopeBias - RayStartBias;
508  if (BiasedDepth > ShadowUVz.z)
         → ShadowFactor = 0, OccluderDistance = ComputeOccluderDistancePerspective(...)
```

- 斜率偏置上限：`min(OptimalSlopeBias, |100.0 * ShadowViewToClipMatrix._33|)`（`ProjectionCommon.ush:289`）。
- `ComputeOccluderDistancePerspective`（`313-322`）：
  ```hlsl
  OccluderViewZ = _43 / (Depth − _33);
  ReceiverViewZ = _43 / (RecvDepth − _33);
  OccluderDist = (ReceiverDist / ReceiverViewZ) * OccluderViewZ;
  // 结果 max(VIRTUAL_SHADOW_MAP_MIN_OCCLUDER_DISTANCE=1e-6, ·)
  ```
- mip 选择的门（`VirtualShadowMapGetMipLevelLocalFromReceiver`，`57-72`）：**开 receiver mask 时必须用与“标页时一致的 mip”**，即由接收深度算出的 mip，而非贪心取最细可用 mip；否则高分辨率 mip 上可能没有渲染过该接收点的几何 → 漏光。未开 receiver mask 直接返回 0（贪心，走 `ShadowVirtualToPhysicalUV` 的 `LODOffset` 回退，`PageAccessCommon.ush:314-328`）。

#### 3.3.4 SMRT 局部光软阴影（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush`）

`TraceLocalLight`（`289-488`）逐项：

```hlsl
300-305 LightType = SpotAngles.x > -2 ? SPOT : POINT;
        ToLight = LightPos - Pos; ConeAxis = normalize(ToLight);
        DistToLight = length(ToLight); ConeSin = Light.SourceRadius / DistToLight;
311-315 if POINT: OffsetVSMId += VirtualShadowMapGetCubeFace(-ToLight);
328  ShadowDepthFunctionScale = abs(ShadowViewToClipMatrix._43 / length2(ToLight));
        // 径向对称近似，避免跨面跳变
330  DitherScale = (Settings.TexelDitherScale * ProjectionData.TexelDitherScale)
                   * ShadowResolutionScale;
332  MaxDepthBias = SMRTMaxSlopeBiasLocal * ShadowResolutionScale * ShadowDepthFunctionScale;
343-347 SamplesPerRay = (ConeSin == 0) ? 0 : Settings.SamplesPerRay;
        // 点光源无源半径时退化为单点查询
384  ClampedEnd = DistToLight * VirtualShadowMapGetClampedRayDistanceScaleLocal(CosTheta);
385  Start      = min(RayStartOffset, ClampedEnd - 1e-6f);
387-388 RayStart/RayEnd
390-395 DepthBias = min(MaxDepthBias, ComputeOptimalSlopeBiasLocal(...));
399-424 ShadowRayCastSpotLight / ShadowRayCastPointLight
480-483 OccluderDistance = Σ / max(1, RayCount−RayMissCount);
        ShadowFactor = RayMissCount / RayCount;
```

**射线长度钳制（这就是“NearLength”的真身）**，`278-287`：

```hlsl
float VirtualShadowMapGetClampedRayDistanceScaleLocal(float CosTheta)
{
    float SinTheta = sqrt(1.0f - CosTheta * CosTheta);
    return 0.75f * saturate(
        1.5f / (CosTheta + VirtualShadowMap.SMRTCotMaxRayAngleFromLight * SinTheta));
}
```

其中 `SMRTCotMaxRayAngleFromLight = 1/tan(MaxRayAngleFromLight)`（`VirtualShadowMapArray.cpp:649`），`MaxRayAngleFromLight` 默认 **0.03 rad**（`435-442`）。→ 实际射线最长 `0.75·DistToLight`（正对光源时），越偏越短。

**点光跨面双面追踪**（`ProjectionSpot.ush:208-247` + `149-184`）：`WaveActiveAnyTrue(RayStartFaceId != RayEndFaceId)` 时建 `FSMRTTwoCubeFaceRayState`，从 **END 向 START** 采样（先 Face1 后 Face0，`bSampleInFace1` 单向翻转，`167-183`），并 `bResetExtrapolation=true` 重置斜率外推。

### 3.4 局部光视锥优先排序与预算

#### 3.4.1 标页阶段的硬剔除顺序（不能换）

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:673-744`，逐条硬剔除：

| 顺序 | 行为 | 条件 | 行号 |
|---:|---|---|---|
| 1 | 命中 distant（单页）灯即 `break` | `IsSinglePageVirtualShadowMap(VSMId)` | `688-692` |
| 2 | 半径剔除 | `LengthSquared > Square(1 / UnpackLightInvRadius(LightData))` | `696-701` |
| 3 | 聚光锥剔除 | `dot(ToLight, UnpackLightDirection(LightData)) < GetLightSpotAngles(LightData).x` | `703-710` |
| 4 | Rect 背面剔除 | `dot(ToLight, LightDirection) < 0` | `712-723` |
| 5 | 背面剔除 | `IsBackfaceToLocalLight(ToLight, WorldNormal, SourceRadius)` | `727-733` |
| 6 | Spot/Point 判定 | `bool bSpotLight = GetLightSpotAngles(LightData).x > -2.0f;` 否则 `VSMId += VirtualShadowMapGetCubeFace(-ToLight)` | `734-739` |
| 7 | 选 mip | `GetMipLevelLocal(VSMId, Pos, SceneDepth, LocalExtraBias)` | `741` |
| 8 | 标页 | `MarkPage(VSMId, MipLevel, Pos, bUsePageDilation, PageDilationOffset)` | `742` |

> `break` 依赖 `PruneLightGridCS`（`PageMarking.usf:328-384`）把 distant 灯排到每 cell 的末尾；如果 Maho 的灯格不保证这个顺序，`break` 会提前丢掉后面的非 distant 灯。这是移植时最容易忽略的契约。

#### 3.4.2 屏幕半径：为什么相机背后的灯会被自然降权

- 点/矩形光（`Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp:92-99`）：
  ```cpp
  ScreenScale = max(V.x * 0.5 * ProjScale.X, V.y * 0.5 * ProjScale.Y);
  ScreenRadius = ScreenScale * LightRadius / max(LightDistance, 1.0);
  ```
  显式注释（`101-109`）：*“We do not use projected screen position since it causes problems when the light is behind the camera”*——用**距离**而非屏幕位置，天然把相机背后的灯半径算小。
- 聚光（`Engine/Source/Runtime/Engine/Private/Components/SpotLightComponent.cpp:147-165`）：用“锥末端内切球”近似，避免外接球高估：
  ```cpp
  InscribedSpherePosition = Origin + Direction * Radius * CosOuterCone; // 故意不除 CosOuter
  InscribedSphereRadius   = Radius * SinOuterCone;
  ScreenRadius = ScreenScale * InscribedSphereRadius / max(Distance, 1);
  ```
- 取所有 view 的 `MaxScreenRadius`（`ShadowSetup.cpp:4224-4236`）。

#### 3.4.3 保守 `MinMipLevel`（决定“该灯最细能到几级”）

`Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp:335-347`：

```cpp
RadiusWorld  = GetWorldSpacePixelFootprint(
    max(0, ViewSpaceOrigin.Z - LightRadius), ClipToViewSizeScale, ClipToViewSizeBias);
ShadowFootprint = RadiusWorld * WorldToShadowFootprintScale / LightRadius;
MinMipLevel  = UE::HLSL::GetMipLevelLocal(
    ShadowFootprint, MipModeLocal, ResolutionLodBias, GlobalBias);
```

其中：

- `ClipToViewSizeScale = ViewToClip.M[2][3] * MinRadiusXY`；
- `ClipToViewSizeBias  = ViewToClip.M[3][3] * MinRadiusXY`（`ShadowSceneRenderer.cpp:210-221`）；
- `WorldToShadowFootprintScale = ShadowProjScale * 16384`（`372-375`）；
- 多 view 取 `min`（`380-405`）。

> Maho 若没有这个“保守 footprint / LightRadius”公式，局部光的最细 mip 可能高于实际渲染 mip → 局部光漏光/硬边。补 `GetConservativeMipLevelLocal` 等价实现，多 view 取 min。

#### 3.4.4 Distant（单页、时间轮转）判定

`ShadowSceneRenderer.cpp:407-428`：

```cpp
BiasedFootprintThreshold = 128 * exp2(ResolutionLODBiasLocal - lightVSMbias); // 128 = PageSize
bIsDistantLight = (MaxScreenRadius <= BiasedFootprintThreshold);
// 保守模式（可选）：bIsDistantLight = (MinMipLevel == MaxMipLevels-1)
```

`DistantLightMode` 默认 1（`38-44`）。distant 灯 → `Allocate(bSinglePage=true)`（`450`）→ 只占 1 个 VSM 槽 + 1 页 + 最粗 mip。

时间预算：`r.Shadow.Virtual.MaxDistantUpdatePerFrame` 默认 **1**（`31-36`）；用**最小堆按“最久未更新”取前 N**（`FHeapPair::operator<` 按 Age 小根堆，`162-169`；`238-267`），赛跑式替换 top（`253-258`）。

#### 3.4.5 16 槽 VSM 预算设计（1 方向光 + 15 局部光；Maho 工程约束，不是 UE 常量）

> **先校正**：UE 5.6 本次爬取范围内**没有硬编码 16 这个局部光 VSM 上限**。`PackedShadowMaskMaxLightCount` 的 clamp 是 **32**（S1 §6.B 表）。因此“16 局部灯”是 Maho 的工程预算，不是 UE 源码事实。下面给的是**可落地的预算策略**，并明确标注 `[推导]`。

建议的 16 槽分配（每帧）：

| 优先级 | 槽位数 | 入选条件 | 阴影预算 | 更新策略 |
|---|---:|---|---|---|
| P0 方向光 | 1 | 主方向光 | 完整 clipmap | 每帧 |
| P1 近景局部光 | 4 | `ScreenRadius` 最大的 4 盏，且距离 < 10 m | 6 面；`MinMipLevel` 保守 | 每帧 |
| P2 中景局部光 | 6 | 按 `ScreenRadius` 降序，距离 10~50 m | 可见面 3~4 面；mip +1 | 每帧或隔帧 `[推导]` |
| P3 远景/溢出 | 5 | 其余按“最久未更新”轮转 | 单页 + mip 7 | 1 盏/帧（对齐 UE distant） |
| 保留 | 0 | — | — | — |

排序键（`[推导]`，不冒充 UE）：

```text
score = MaxScreenRadius
      * (bDirectional ? 1.0 : 1.0)
      * (bSpot ? 0.9 : 1.0)
      / max(1.0, DistanceToCamera / 10.0)
```

落地规则：

1. **先做视锥/半径/背面硬剔除**（§3.4.1 的顺序），再排序；不要对已剔除的灯占槽。
2. **永远保留至少 1 个 distant 槽**，否则大量小灯会把页池打爆，出现“整片亮”。
3. **至多 15 盏局部点光 × 6 面 = 90 个 face VSM（外加 1 个方向光）是上限，不是常态**；用 `MinMipLevel` 把每面页数压到预算内。
4. **灯格必须把 distant 排末尾**，否则 `break` 会误杀。
5. **页池 2048 页是硬预算**；当 `MaxPagePoolLoadFactor` 超过 0.85 时，动态分辨率偏置会回退（`VirtualShadowMapCacheManager.cpp:110-123`），不要再用“加页”解决。

### 3.5 物理页光栅化与缓存失效

#### 3.5.1 光栅化

- **Nanite**：`RenderVirtualShadowMapsNanite`（`VirtualShadowMapArray.cpp:3231-3377`）把**物理页池本身当作 Raster 目标**（`Nanite::InitRasterContext(..., PhysicalPagePoolRDG, ...)`，`3253-3267`），`EPipeline::Shadows`、`EOutputBufferMode::DepthOnly`、`bAsyncCompute=true`；先 `CompactViewsVSM` 压缩视图（`3306-3323`）。
- **非 Nanite**：`CullPerPageDrawCommandsCs`（`VirtualShadowMapBuildPerPageDrawCommands.usf:150` 起）用 `InstanceCullingLoadBalancer` 把实例散到“页矩形”，再生成间接绘制；`VirtualShadowMapGetMarkPageDirtyFlags`（`320`）同时把脏页标记写入 `DirtyPageFlagsRDG`。
- 之后：`UpdateAndClearDirtyFlagsCS`（`938-979`）、`SelectPagesForHZBAndUpdateDirtyFlagsCS`（`983-1061`）、`BuildHZBPerPageCS` / `BuildHZBPerPageTopCS`（`1152`、`1239`）——每页独立 HZB（1/4 页池大小，`VirtualShadowMapArray.cpp:829-836`），供下一帧页级遮挡剔除。
- 静态/动态分缓存时还有 `SelectPagesToMergeCS` + `MergeStaticPhysicalPagesIndirectCS`（`897-937`）逐像素 merge。

#### 3.5.2 三层缓存失效

**Layer A — 物理页 LRU + 年龄（GPU）**，`UpdatePhysicalPages`（`VirtualShadowMapPhysicalPageManagement.usf:227-415`）：

```hlsl
RequestFlags       = PageRequestFlags[CalcPageOffset(VSMId, Mip, Page)];        // 272-273
bRequestedThisFrame = RequestFlags != 0;                                        // 274
Age                = SceneFrameNumber - PrevMetaData.LastRequestedSceneFrameNumber;  // 276
if (bRequestedThisFrame || Projection.bUnreferenced || Age <= MaxPageAgeSinceLastRequest)
{ 保留 }
```

- `MaxPageAgeSinceLastRequest` = `r.Shadow.Virtual.Cache.MaxPageAgeSinceLastRequest` 默认 **1000** 帧（`VirtualShadowMapCacheManager.cpp:82-88`）。
- 失效粒度二分：只有静态失效 → `VSM_FLAG_DYNAMIC_UNCACHED`；两者都失效 → `VSM_FLAG_ANY_UNCACHED`（`313-325`）；**receiver mask 开启时强制每帧失效动态页**（`327-331`）。
- detail-geometry 标志不一致 → 视为完全失效（`343-351`）。
- 空页进 `PHYSICAL_PAGE_LIST_EMPTY` → 打包进 `AVAILABLE`（`402-414`）；`bAllocateViaLRU`（默认由 cvar 控制，`242-253`）沿用上一帧 LRU 顺序。
- 取页：`PopPhysicalPageList(PHYSICAL_PAGE_LIST_AVAILABLE)`（`429`），分配前先把旧页的页表项清零（`439-449`），然后 `Flags = ALLOCATED|DYNAMIC_UNCACHED|STATIC_UNCACHED|detail`（`452`）。

**Layer B — 灯级年龄**：`r.Shadow.Virtual.Cache.MaxLightAgeSinceLastRequest` 默认 **10** 帧（`VirtualShadowMapCacheManager.cpp:90-95`）；静态转换阈值 `r.Shadow.Virtual.Cache.FramesStaticThreshold` 默认 **100** 帧（`97-101`）——“连续 100 帧没被失效过”的实例转入静态缓存（`LastPrimitiveInvalidatedFrame` 比较，`1594-1632`）。

**Layer C — 实例失效（CPU/GPU 双路）**：

- CPU：`FVirtualShadowMapArrayCacheManager::FInvalidatingPrimitiveCollector`（`426-548`）+ 半径外剔除 `r.Shadow.Virtual.Cache.CPUCullInvalidationsOutsideLightRadius` 默认 1（`133-139`）；deformable/revealed 两种触发（`1152-1174`）。
- GPU：`VirtualShadowMapCacheInvalidation.ush:41-155` 的 `InvalidateInstancePages`——盒剔除（`71-76`，`bIsOrtho=方向光`、`bNearClip=局部光`）→ 逐 mip `OverlapsAnyValidPage(VSM_FLAG_ALLOCATED)`（`114`）→ HZB 测试（`116-136`）→ `InterlockedOr(OutPageRequestFlags[...], InvalidationFlags)`（`140`，**写进“请求标志”让下一帧 `UpdatePhysicalPages` 消费**，注释 `137-139` 明说为什么不直接查页表）。
- 方向光 clipmap 的 CPU 失效：`UpdateClipmapLevel`（`186-256`）的 4 条判据（页空间位置、深度范围 0.9 门限、半径变化、WPO 阈值变化）+ 光向/FirstLevel 变化（`318-360`）。
- GPU 侧缓存失效的“大杀器”：`UpdateClipmap` 的 uncached 自愈（`343-356`）——**任一失效后下一帧自动走 uncached 路径（不读静态缓存），连续移动光源因此永不产生缓存维护开销**，静止一帧后再回到缓存路径。

---

## ④ 可复用复杂数学工具与算法完整清单

### 4.0 清单总表

| ID | 算法 | UE 5.6 真身 | 精确位置 | 移植级别 |
|---|---|---|---|---|
| A1 | 点光立方体选面 | `VirtualShadowMapGetCubeFace` | `VirtualShadowMapProjectionCommon.ush:324-333` | **direct-port** |
| A2 | 距离→clipmap 级 | `CalcAbsoluteClipmapLevel` + `GetBiasedClipmapLevel` | `VirtualShadowMapProjectionCommon.ush:15-21`、`VirtualShadowMapPageMarking.usf:49-53` | **direct-port** |
| A3 | 深度重建法线 | `GetNormal` / `ReconstructNormalFromDepthBuffer` + `TakeSmallerAbsDelta` | `PostProcessAmbientOcclusion.usf:601-639`、`PostProcessAmbientOcclusionCommon.ush:65-94` | **adapt-interface** |
| A4 | GTAO 弧积分（CosWeight） | `ComputeInnerIntegral` | `PostProcessAmbientOcclusion.usf:771-795` | **direct-port**（含 `SinGamma` 源码系数） |
| A5 | GTAO Falloff / 像素跨度 | `SearchForLargestAngleDual_HZB` 内联 | `PostProcessAmbientOcclusion.usf:697-768`、`868-877` | **adapt-interface** |
| A6 | GTAO 多弹跳 | `AOMultiBounce` | `DeferredShadingCommon.ush:1288-1294` | **direct-port** |
| A7 | 双边深度空间滤波 | `GTAOSpatialFilterCS` | `PostProcessAmbientOcclusion.usf:1372-1580` | **adapt-interface** |
| A8 | PPV→shader 参数映射 | `ScreenSpaceAOParams[5]` / `GTAOParams[5]` | `PostProcessAmbientOcclusion.cpp:341-472` | **adapt-interface** |
| A9 | Lagarde 镜面遮蔽 | `GetSpecularOcclusion` | `ReflectionEnvironmentShared.ush:131-134` | **direct-port** |
| A10 | 8×8 receiver mask 位打包 | `MarkPageReceiverMask` | `VirtualShadowMapPageMarking.usf:76-85` | **direct-port** |
| A11 | clipmap 页膨胀对角抖动 | `PageDilationOffset` / `MarkPage` | `VirtualShadowMapPageMarking.usf:606-612, 125-141` | **direct-port** |
| A12 | 局部光 mip 选择 | `GetMipLevelLocal` / `VirtualShadowMapCalcPixelFootprintLocal` | `VirtualShadowMapProjectionCommon.ush:33-55`、`VirtualShadowMapDefinitions.h:137-155` | **direct-port** |
| A13 | SMRT 射线长度钳制 | `VirtualShadowMapGetClampedRayDistanceScaleLocal` | `VirtualShadowMapProjectionSpot.ush:278-287` | **direct-port** |
| A14 | VSM normal bias | `VirtualShadowMapGetNormalBiasLength` | `VirtualShadowMapProjectionCommon.ush:140-145` | **direct-port** |
| A15 | 页缓存年龄/LRU | `UpdatePhysicalPages` | `VirtualShadowMapPhysicalPageManagement.usf:272-331` | **adapt-interface** |
| A16 | 页表 32-bit ABI | `ShadowEncodePageTable` | `VirtualShadowMapPageAccessCommon.ush:221-265` | **direct-port** |
| A17 | 页级 HZB 剔除 | `OverlapsAnyValidPage` / `IsVisibleMaskedHZB` | `VirtualShadowMapBuildPerPageDrawCommands.usf:279-316` | **adapt-interface** |
| A18 | 4-tap 最小上采样 | `GTAOUpsamplePS` | `PostProcessAmbientOcclusion.usf:1350-1367` | **direct-port** |
| A19 | GTAO 时域滤波 | `GTAOTemporalFilterCS` | `PostProcessAmbientOcclusion.usf:1261-1308`、`1319-1337` | **adapt-interface** |

---

### 4.1 `GetCubeFace`（A1，direct-port）

**UE 原文**（`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush:324-333`）：

```hlsl
uint VirtualShadowMapGetCubeFace( float3 Dir )
{
    // TODO use v_cubeid_f32( Dir )
    if( abs(Dir.x) >= abs(Dir.y) && abs(Dir.x) >= abs(Dir.z) )
        return Dir.x > 0 ? 0 : 1;
    else if( abs(Dir.y) > abs(Dir.z) )
        return Dir.y > 0 ? 2 : 3;
    else
        return Dir.z > 0 ? 4 : 5;
}
```

**GLSL 450 等价**：

```glsl
uint vsmGetCubeFace(vec3 dir)
{
    if (abs(dir.x) >= abs(dir.y) && abs(dir.x) >= abs(dir.z))
        return dir.x > 0.0 ? 0u : 1u;
    else if (abs(dir.y) > abs(dir.z))
        return dir.y > 0.0 ? 2u : 3u;
    else
        return dir.z > 0.0 ? 4u : 5u;
}
```

**必须保留的三个细节**：

1. 第一分支三处 `>=`，第二分支严格 `>`；不要“统一成 `>`”。
2. 入参是**光源→接收者**。点光采样用 `ShadowTranslatedWorldPosition`；SMRT 用 `-ToLight`。
3. 面序与 C++ VSM 槽位绑定为 `+X,−X,+Y,−Y,+Z,−Z`；不要直接抄 `CubeDirections`（`ShadowSetup.cpp:1112-1130`）。

**验收**：点光 ±X/±Y/±Z 六个方向各放一个单面朝外的薄片，逐一核对“只有对应面 VSM 有页且影子正确”。

---

### 4.2 `CalcLevelFromDistance`（A2，direct-port）

> **命名校正**：UE 5.6 没有 `CalcLevelFromDistance`。真实链路是 `CalcAbsoluteClipmapLevel()` + `GetBiasedClipmapLevel()`。

**UE 原文**：

```hlsl
// VirtualShadowMapProjectionCommon.ush:15-21
float CalcAbsoluteClipmapLevel(float3 TranslatedWorldPosition, float3 ClipmapWorldOrigin)
{
    return log2(length(TranslatedWorldPosition - ClipmapWorldOrigin));
}

// VirtualShadowMapPageMarking.usf:49-53
int GetBiasedClipmapLevel(
    FVirtualShadowMapProjectionShaderData ProjectionData,
    float3 TranslatedWorldPosition,
    float ExtraBias)
{
    return int(floor(
        CalcAbsoluteClipmapLevel(TranslatedWorldPosition, ProjectionData.ClipmapWorldOrigin)
        + ProjectionData.ResolutionLodBias
        + ProjectionData.GlobalResolutionLodBias
        + ExtraBias));
}
```

**选级与页索引**（`VirtualShadowMapPageMarking.usf:144-158`）：

```hlsl
ClipmapLevel = max(MinLevelClamp, GetBiasedClipmapLevel(ProjectionData, Pos, ExtraBias));
ClipmapIndex = max(0, ClipmapLevel - ProjectionData.ClipmapLevel);
if (ClipmapIndex < ProjectionData.ClipmapLevelCountRemaining)
    MarkPage(VirtualShadowMapId + ClipmapIndex, /*Mip*/0, Pos, ...);
```

**GLSL 450**：

```glsl
float calcAbsoluteClipmapLevel(vec3 translatedWorldPos, vec3 clipmapWorldOrigin)
{
    return log2(length(translatedWorldPos - clipmapWorldOrigin));
}

int getBiasedClipmapLevel(
    vec3 translatedWorldPos, vec3 clipmapWorldOrigin,
    float resolutionLodBias, float globalResolutionLodBias, float extraBias)
{
    return int(floor(
        calcAbsoluteClipmapLevel(translatedWorldPos, clipmapWorldOrigin)
        + resolutionLodBias + globalResolutionLodBias + extraBias));
}
```

**最容易写错的地方**：

- **先求和、后一次 `floor`**。不要写成 `floor(log2(...)) + floor(bias)` 或逐项 floor。
- `ExtraBias` 的来源：
  - FirstPerson 偏置 2.0（cvar `r.FirstPerson.Shadow.Virtual.Clipmap.PixelRequestBias`，`VirtualShadowMapArray.cpp:126-132`）；
  - DOF 偏置 `CalculateResolutionBiasFromDepthOfField`（`425-438`，按 `SceneDepthToCocRadius` 在 8.0 距离内 ramp）。
- `MinLevelClamp` 是在 `MarkPageClipmap` 里做的，不在 `GetBiasedClipmapLevel` 里；不要把 clamp 提前，否则 `ClipmapIndex` 计算会错。

**LOD 标定**（`VirtualShadowMapClipmap.cpp:230-239`）：

```cpp
LodScale = 0.5 / ProjScale.X * VirtualMaxResolutionXY / CameraViewportWidth;
ResolutionLodBias = Interpolate(dirBias, movingBias, mobility)
                  + log2(LodScale) + lightVSMbias;
ResolutionLodBias = max(0, ResolutionLodBias);
```

默认 `ResolutionLodBiasDirectional=-0.5`、`...Moving=+0.5`（`29-42`）。

---

### 4.3 `ReconstructNormalFromDepth`（A3，adapt-interface）

> **命名校正**：UE 5.6 GTAO 用的是 `GetNormal()`（`PostProcessAmbientOcclusion.usf:601-639`）；通用工具是 `ReconstructNormalFromDepthBuffer()`（`PostProcessAmbientOcclusionCommon.ush:75-94`）。两者共享 `TakeSmallerAbsDelta()`。

#### 4.3.1 最小深度差（防前景/背景混插黑边）

`Engine/Shaders/Private/PostProcessAmbientOcclusionCommon.ush:65-71`：

```hlsl
float TakeSmallerAbsDelta(float left, float mid, float right)
{
    float a = mid - left;
    float b = right - mid;
    return (abs(a) < abs(b)) ? a : b;
}
```

**含义**：只沿“深度跳变更小的一侧”取有限差分。物体轮廓上，一侧是前景内部（平滑），另一侧是背景（大跳变）；取小的一侧就不会把前景和背景深度混插成悬崖法线。

#### 4.3.2 GTAO 的 `GetNormal`（View 空间）

`Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:601-639`，`USE_NORMALBUFFER==0` 分支（`616-636`）：

```hlsl
float2 DeltaUV = View.BufferSizeAndInvSize.zw;                       // 619
DeviceZ        = SceneDepth(UV);                                     // 620
DeviceZLeft    = SceneDepth(UV - DeltaUV.xy);                        // 621
DeviceZTop     = SceneDepth(UV + float2(0, -DeltaUV.y));             // 622
DeviceZRight   = SceneDepth(UV + DeltaUV.xy);                        // 623
DeviceZBottom  = SceneDepth(UV + float2(0,  DeltaUV.y));             // 624

DeviceZDdx = TakeSmallerAbsDelta(DeviceZLeft,  DeviceZ, DeviceZRight);   // 626
DeviceZDdy = TakeSmallerAbsDelta(DeviceZTop,   DeviceZ, DeviceZBottom);  // 627

ZRight = ConvertFromDeviceZ(DeviceZ + DeviceZDdx);                   // 629
ZDown  = ConvertFromDeviceZ(DeviceZ + DeviceZDdy);                   // 630

Right = ScreenToViewPos(UV + float2(DeltaUV.x, 0), ZRight) - ViewSpacePosMid; // 632
Down  = ScreenToViewPos(UV + float2(0, DeltaUV.y), ZDown) - ViewSpacePosMid;  // 633
ViewSpaceNormal = normalize(cross(Right, Down));                     // 635
```

**GLSL 450 等价（保留 device-Z 差分语义）**：

```glsl
float takeSmallerAbsDelta(float left, float mid, float right)
{
    float a = mid - left;
    float b = right - mid;
    return (abs(a) < abs(b)) ? a : b;
}

vec3 getViewSpaceNormalFromDepth(
    sampler2D depthTex, vec2 uv, vec2 invBufferSize, vec3 viewPos,
    mat4 screenToView, vec4 screenToViewParams)
{
    float z  = textureLod(depthTex, uv, 0.0).r;
    float zl = textureLod(depthTex, uv + vec2(-invBufferSize.x, 0.0), 0.0).r;
    float zt = textureLod(depthTex, uv + vec2(0.0, -invBufferSize.y), 0.0).r;
    float zr = textureLod(depthTex, uv + vec2( invBufferSize.x, 0.0), 0.0).r;
    float zb = textureLod(depthTex, uv + vec2(0.0,  invBufferSize.y), 0.0).r;

    float dzdx = takeSmallerAbsDelta(zl, z, zr);
    float dzdy = takeSmallerAbsDelta(zt, z, zb);

    // 用引擎已有的 Reverse-Z → 线性视深 函数；不要把差分放到线性深度上再做。
    float zRight = vsmLinearizeDepth(z + dzdx);
    float zDown  = vsmLinearizeDepth(z + dzdy);

    vec3 right = screenToViewPos(uv + vec2(invBufferSize.x, 0.0), zRight,
                                 screenToView, screenToViewParams) - viewPos;
    vec3 down  = screenToViewPos(uv + vec2(0.0, invBufferSize.y), zDown,
                                 screenToView, screenToViewParams) - viewPos;
    return normalize(cross(right, down));
}
```

**接口适配点**：

- `SceneDepth(UV)` 在 GLSL 是 `textureLod(depthTex, uv, 0.0).r`；在 Vulkan 反向 Z 下，近=1、远=0。
- `ScreenToViewPos` 用逆投影；UE 的实现见 `Engine/Shaders/Private/Common.ush:1720-1727`：`ProjViewPos.xy = UV*View.ScreenToViewSpace.{x,y} + View.ScreenToViewSpace.{z,w}`，返回 `float3(pos, SceneDepth)`（View 空间正 z）。
- `ViewSpaceNormal = normalize(mul(WorldNormal, (float3x3)View.TranslatedWorldToView))`（`PostProcessAmbientOcclusion.usf:614`；同式 `236`、`991`）。
- 通用版 `ReconstructNormalFromDepthBuffer` 用 `SvPositionToTranslatedWorld` 重建 **World** 空间法线，且**不归一化**（`PostProcessAmbientOcclusionCommon.ush:75-94`、`96` 注释 “can be 0,0,0”）。调用点在 `PostProcessAmbientOcclusionCommon.ush:106-108`（`COMPUTE_SHADER` / `FORWARD_SHADING` / `MOBILE` 无 GBuffer 时）。
- **半像素对齐**：`float2 QuarterOffset = AOSceneViewport_ExtentInverse * 0.125;`（`PostProcessAmbientOcclusion.usf:850-852, 966-967, 1059-1060, 1265-1266`），四个 pass 统一加，确保半分辨率不采到像素缝隙。

---

### 4.4 GTAO `IntegrateArc_CosWeight`（A4，direct-port，含源码系数差异）

> **命名校正**：UE 5.6 只有 `ComputeInnerIntegral()`，没有 `IntegrateArc_CosWeight` / `IntegrateArc_UniformWeight`。前者就是经典 Jimenez 2016 的 CosWeight 弧积分的 UE 实现。

**UE 原文**（`Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:771-795`）：

```hlsl
float ComputeInnerIntegral(
    float2 UV, float2 Angles, float2 ScreenDir,
    float3 ViewDir, float3 ViewSpaceNormal, float SceneDepth)
{
    float3 PlaneNormal = normalize(cross(float3(ScreenDir.xy, 0), ViewDir));      // 774
    float3 Perp        = cross(ViewDir, PlaneNormal);                             // 775
    float3 ProjNormal  = ViewSpaceNormal
                       - PlaneNormal * dot(ViewSpaceNormal, PlaneNormal);         // 776

    float LenProjNormal = length(ProjNormal) + 0.000001f;                         // 778
    float RecipMag      = 1.0f / LenProjNormal;                                   // 779

    float CosAng   = dot(ProjNormal, Perp) * RecipMag;                            // 781
    float Gamma    = acosFast(CosAng) - PI_HALF;                                  // 782
    float CosGamma = dot(ProjNormal, ViewDir) * RecipMag;                         // 783
    float SinGamma = CosAng * -2.0f;                                              // 784

    // clamp 到法线半球（±π/2 窗口）
    Angles.x = Gamma + max(-Angles.x - Gamma, -(PI_HALF));                        // 787
    Angles.y = Gamma + min( Angles.y - Gamma,  (PI_HALF));                        // 788

    float AO = ( LenProjNormal * 0.25 * (
        ( Angles.x * SinGamma + CosGamma - cos((2.0 * Angles.x) - Gamma) ) +
        ( Angles.y * SinGamma + CosGamma - cos((2.0 * Angles.y) - Gamma) ) ));    // 790-792
    return AO;                                                                    // 794
}
```

**数学等价形式**：令 `h = Angles.x` 或 `Angles.y`，单侧积分为

```text
term(h) = h·sinγ + cosγ − cos(2h − γ)
AO = |ProjNormal| / 4 · [ term(h_L) + term(h_R) ]
```

这是 `∫ cos` 权重半球弧积分的闭式解；`0.25` 系数与 `2h−γ` 的双角项来自 `∫cos²` 的解析原函数。

**GLSL 450 等价**：

```glsl
float computeInnerIntegral(
    vec2 uv, vec2 angles, vec2 screenDir,
    vec3 viewDir, vec3 viewSpaceNormal, float sceneDepth)
{
    vec3 planeNormal = normalize(cross(vec3(screenDir, 0.0), viewDir));
    vec3 perp        = cross(viewDir, planeNormal);
    vec3 projNormal  = viewSpaceNormal - planeNormal * dot(viewSpaceNormal, planeNormal);

    float lenProjNormal = length(projNormal) + 1e-6;
    float recipMag      = 1.0 / lenProjNormal;

    float cosAng   = dot(projNormal, perp) * recipMag;
    float gamma    = acos(clamp(cosAng, -1.0, 1.0)) - 0.5 * PI;
    float cosGamma = dot(projNormal, viewDir) * recipMag;
    float sinGamma = cosAng * -2.0;   // UE 5.6 原样；数学恒等式为 -cosAng

    angles.x = gamma + max(-angles.x - gamma, -0.5 * PI);
    angles.y = gamma + min( angles.y - gamma,  0.5 * PI);

    float ao = lenProjNormal * 0.25 * (
        (angles.x * sinGamma + cosGamma - cos(2.0 * angles.x - gamma)) +
        (angles.y * sinGamma + cosGamma - cos(2.0 * angles.y - gamma)));
    return ao;
}
```

**源码事实（不做美化）**：第 `784` 行是 `SinGamma = CosAng * -2.0f`。由 `γ = acos(CosAng) − π/2` 可得恒等式 `sinγ = −CosAng`，UE 实际取了 `−2·CosAng`（差一个 2 倍因子）。

- 若要**严格还原 UE 观感**：保留 `-2.0`。
- 若要**数学正确**：改成 `-cosAng`，并重新调 `AO` 对比度/强度。
- 不要默默改成 `-cosAng` 后声称“和 UE 一致”；这两者在遮蔽对比度上可见。

---

### 4.5 GTAO `Falloff`（A5，adapt-interface）

> **命名校正**：UE 没有独立的 `GTAO Falloff` 函数；衰减内联在 `SearchForLargestAngleDual_HZB()` 中，像素跨度在 `GTAOCombinedPSandCS()` 中。

#### 4.5.1 世界半径 → 像素跨度（`PostProcessAmbientOcclusion.usf:868-877`）

```hlsl
const float WorldRadius  = GTAOParams[3].y;                       // 868 = r.GTAO.FalloffEnd（默认 200 uu）
float InvTanHalfFov      = ScreenSpaceAOParams[3].w;              // 870 = View.ViewMatrices.GetInvTanHalfFov().X
float FOVScale           = AOSceneViewport_Extent.y * InvTanHalfFov;   // 871
float WorldRadiusAdj     = WorldRadius * FOVScale;                // 874
float PixelRadius        = max(
    min(WorldRadiusAdj / ViewSpacePos.z, GTAO_MAX_PIXEL_SCREEN_RADIUS),  // 875
    (float)GTAO_NUMTAPS);                                                // 下限 = 采样数
float StepRadius         = PixelRadius / ((float)GTAO_NUMTAPS + 1);      // 876
float AttenFactor        = 2.0 / (WorldRadius * WorldRadius);            // 877
```

- `PixelRadius` 是**像素**单位；转 UV 时再乘 `View.BufferSizeAndInvSize.zw`（`894`、`1099`）。
- `GTAO_MAX_PIXEL_SCREEN_RADIUS = 256`；下限 `GTAO_NUMTAPS` 防止近处步长塌陷。

**质量档 → 采样规模**（`PostProcessAmbientOcclusion.usf:538-563`；`SHADER_QUALITY` 由 `FSSAOHelper::GetAmbientOcclusionShaderLevel` 传入，permutation `SHADER_PERMUTATION_INT("SHADER_QUALITY", 5)`，`PostProcessAmbientOcclusion.cpp:1090`）：

| `SHADER_QUALITY` | `GTAO_NUMTAPS` | `GTAO_BIASMIPLEVEL` | `GTAO_MAX_PIXEL_SCREEN_RADIUS` |
|---:|---:|---:|---:|
| 0 | 4 | 2 | 256.0 |
| 1 | 6 | 1 | 256.0 |
| 2 | 8 | 0 | 256.0 |
| 3 | 12 | 0 | 256.0 |
| 4 | 20 | 0 | 256.0 |

#### 4.5.2 采样衰减与厚度（`PostProcessAmbientOcclusion.usf:697-768`）

```hlsl
float2 BestAng = float2(-1, -1);                                  // 704
float Thickness = GTAOParams[1].y;                                // 705 = ThicknessBlend
for (uint i = 1; i < NumSteps + 1; ++i) {                         // 708，从 1 起
    float fi = (float)i;
    float2 UVOffset = ScreenDir * max(SearchRadius * (fi + InitialOffset), (fi + 1)); // 712
    UVOffset.y *= -1;                                             // 713，UV.y 向下
    float4 UV2 = BaseUV.xyxy + float4(UVOffset.xy, -UVOffset.xy); // 714，一次取正负两侧
    MipLevel = GTAO_BIASMIPLEVEL;
    if (i == 2) MipLevel++;
    if (i > 3)  MipLevel += 2;                                    // 723-729
    SceneDepths = GetHZBDepth(UV2.xy / UV2.zw, MipLevel);         // 731-732

    // 正向
    V = ScreenToViewPos(UV2.xy, SceneDepths.x) - ViewPos;         // 737
    LenSq = dot(V, V);
    OOLen = rsqrtFast(LenSq + 0.0001);                            // 739
    FallOff = saturate(LenSq * AttenFactor);                      // 740
    if (FallOff < 1.0) {
        Ang = dot(V, ViewDir) * OOLen;                            // 744，cos(仰角)
        Ang = lerp(Ang, BestAng.x, FallOff);                      // 745，衰减=向当前最优角插值
        BestAng.x = (Ang > BestAng.x)
                  ? Ang
                  : lerp(Ang, BestAng.x, Thickness);              // 746，厚度软化
    }
    // 反向：同式 BestAng.y（751-760）
}
BestAng.x = acosFast(clamp(BestAng.x, -1, 1));                    // 764
BestAng.y = acosFast(clamp(BestAng.y, -1, 1));                    // 765，输出 [0,π]
```

**精确含义**：

```text
FallOff = saturate(|V|² · 2/R²)
```

当 `|V|² · 2/R² = 1` 时饱和 ⇒ 有效半径 = `R/√2 ≈ 0.707·R`。超过 `0.707R` 的采样不再扩展地平线。这和“R 处才衰减完”的直觉不同。

**重要死参数**：`GTAOParams[3].x/.z/.w`（`FallOffStart` / `FallOffScale` / `FallOffBias`）在 `PostProcessAmbientOcclusion.usf` 中**根本没有被读取**；唯一的世界半径来源是 `GTAOParams[3].y`。`[S2]` 已逐处 grep 确认。

**GLSL 450 片段**：

```glsl
float worldRadius = gtaoParams[3].y;                  // r.GTAO.FalloffEnd
float fovScale = viewportSize.y * invTanHalfFov;
float worldRadiusAdj = worldRadius * fovScale;
float pixelRadius = max(min(worldRadiusAdj / viewSpacePos.z, 256.0), float(numTaps));
float stepRadius = pixelRadius / (float(numTaps) + 1.0);
float attenFactor = 2.0 / (worldRadius * worldRadius);

vec3 v = screenToViewPos(sampleUV, sampleDepth) - viewSpacePos;
float lenSq = dot(v, v);
float ooLen = inversesqrt(lenSq + 1e-4);
float fallOff = clamp(lenSq * attenFactor, 0.0, 1.0);
float ang = dot(v, viewDir) * ooLen;
ang = mix(ang, bestAng.x, fallOff);
bestAng.x = (ang > bestAng.x) ? ang : mix(ang, bestAng.x, thickness);
```

#### 4.5.3 屏幕随机与逐帧旋转（`PostProcessAmbientOcclusion.usf:799-836` + `PostProcessAmbientOcclusion.cpp:422-439`）

**Interleaved Gradient Noise**（`PostProcessAmbientOcclusion.usf:799-802`）：

```text
IGN(p) = frac( 52.9829189 * frac( p.x*0.06711056 + p.y*0.00583715 ) )
```

**`GetRandomVector`**（`PostProcessAmbientOcclusion.usf:812-836`）：

```hlsl
iPos.y = 16384 - iPos.y;                                      // 814
float GradientNoise = IGN(float2(iPos));                       // 823
RandomTexVec.x = cos(GradientNoise * PI);                      // 825
RandomTexVec.y = sin(GradientNoise * PI);                      // 826
ScaleOffset = (1.0/4.0) * ((iPos.y - iPos.x) & 3);            // 828 ← 4×4 tile 的 4 档抖动
RandomVec.x = dot(RandomTexVec.xy, float2( TemporalCos, -TemporalSin)); // 831
RandomVec.y = dot(RandomTexVec.xy, float2( TemporalSin,  TemporalCos)); // 832 ← 逐帧旋转
RandomVec.z = frac(ScaleOffset + GTAOParams[0].z);            // 833 ← 逐帧抖动的步进初相
```

**逐帧时间旋转**（`PostProcessAmbientOcclusion.cpp:430-439`）：

```cpp
const float Rots[6]    = { 60.0f, 300.0f, 180.0f, 240.0f, 120.0f, 0.0f };
const float Offsets[4] = { 0.1f, 0.6f, 0.35f, 0.85f };
float TemporalAngle = Rots[Frame % 6] * (PI / 360.0f);        // 433
FMath::SinCos(&SinAngle, &CosAngle, TemporalAngle);           // 437
GTAOParams[0] = (CosAngle, SinAngle,
                 Offsets[(Frame/6)%4] * 0.25,                  // 439 z = 步进初相递推
                 Offsets[Frame % 4]);                          // 439 w = 未使用于本文件
```

`Frame` 来自 `ViewState->GetFrameIndex()`，`r.GTAO.PauseJitter==1` 时固定 0（`PostProcessAmbientOcclusion.cpp:422-426`）。`GetRandomAngleOffset`（`PostProcessAmbientOcclusion.usf:804-810`）是供 SSAO 老路径用的无 4×4 随机化变体：`Angle=IGN`，`Offset=(1/4)*((y−x)&3)`。

**GLSL 450 等价**：

```glsl
float interleavedGradientNoise(vec2 p)
{
    return fract(52.9829189 * fract(p.x * 0.06711056 + p.y * 0.00583715));
}

vec3 getRandomVector(ivec2 ipos, float temporalCos, float temporalSin, float phase)
{
    ipos.y = 16384 - ipos.y;
    float noise = interleavedGradientNoise(vec2(ipos));
    vec2 rndTex = vec2(cos(noise * PI), sin(noise * PI));
    float scaleOffset = 0.25 * float((ipos.y - ipos.x) & 3);

    vec3 rnd;
    rnd.x = dot(rndTex, vec2( temporalCos, -temporalSin));
    rnd.y = dot(rndTex, vec2( temporalSin,  temporalCos));
    rnd.z = fract(scaleOffset + phase);
    return rnd;
}
```

> **移植注意**：`iPos.y = 16384 - iPos.y` 不是装饰；它改变 4×4 tile 的相位，去掉会出现规则条带。`PauseJitter` 只影响时间旋转，不影响 `IGN`。

---

### 4.6 GTAO `MultiBounce`（A6，direct-port）

**UE 原文**（`Engine/Shaders/Private/DeferredShadingCommon.ush:1287-1294`）：

```hlsl
// [ Jimenez et al. 2016, "Practical Realtime Strategies for Accurate Indirect Occlusion" ]
half3 AOMultiBounce(half3 BaseColor, half AO)
{
    half3 a = 2.0404 * BaseColor - 0.3324;
    half3 b = -4.7951 * BaseColor + 0.6417;
    half3 c = 2.7552 * BaseColor + 0.6903;
    return max(AO, ((AO * a + b) * AO + c) * AO);
}
```

**GLSL 450**：

```glsl
vec3 aomMultiBounce(vec3 baseColor, float ao)
{
    vec3 a = 2.0404 * baseColor - 0.3324;
    vec3 b = -4.7951 * baseColor + 0.6417;
    vec3 c = 2.7552 * baseColor + 0.6903;
    return max(vec3(ao), ((ao * a + b) * ao + c) * ao);
}
```

**应用点**：

- `Engine/Shaders/Private/BasePassPixelShader.usf:1447`（间接漫反射）；
- `:1520`（间接高光）；
- `:1341`（写入 `GBufferAO` 供后续镜面用）；
- `:2165`；
- Lumen：`Engine/Shaders/Private/Lumen/LumenScreenProbeGather.usf:1250, 1341`；
- Substrate：`Engine/Shaders/Private/Substrate/SubstrateExport.ush:85-86`。

**Lumen 的 Patapom 2018 多弹跳**（更精细，非 GTAO 主路径）：

`Engine/Shaders/Private/Lumen/LumenScreenSpaceBentNormal.ush:12-27`：

```text
F1 = 27.576937094210385 · AO · (1−AO)^1.5 · exp(−3.3364392003423804 · AO^0.25)
Tau = 1 − F1/(1−F0)
Rescale = F0 + BaseColor/(1 − BaseColor·Tau) · F1
```

其中 `F0` 是 `IrradianceBounce0Rescale`。Maho 若只做 GTAO，不需要这层；做 Lumen 等价物时再引。

---

### 4.7 `Spatial Bilateral Filter`（A7，adapt-interface）

#### 4.7.1 kernel 结构与 LDS 布局

`Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:1372-1420`：

- `[numthreads(16,8,1)]`；覆盖 16×8 像素；
- 5×5 核需要 **20×12** LDS（含 2 px 边界）；
- `#define LDS_WIDTH 20`；`groupshared float AOData[20*12]; groupshared float ZData[20*12];`（`1385-1388`）；
- `GetLDSLocation(x,y) = (y+2)*LDS_WIDTH + (x+2)`（`1390-1394`）；
- 每线程载入 2 像素（`pixIdx = GroupIndex*2`，`1438-1468`），`ReadXYZ = ReadXYAO * DownsampleFactor`（`1451`；C++ 里 `DownsampleFactor` 恒为 1.0，`PostProcessAmbientOcclusion.cpp:1592-1594`）；
- `GroupMemoryBarrierWithGroupSync()`（`1469`）。

#### 4.7.2 局部平面预测（防跨前景边缘漏黑边）

`Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:1485-1534`：

```hlsl
// X 方向：二阶外推，选与中心更吻合的一侧
XM2Z, XM1Z, XP1Z, XP2Z = Z(c-2), Z(c-1), Z(c+1), Z(c+2);   // 线性 device-Z 采样
C1 = |(XM1Z + (XM1Z - XM2Z)) - ThisZ|;                     // 1491 左外推残差
C2 = |(XP1Z + (XP1Z - XP2Z)) - ThisZ|;                     // 1492 右外推残差
ZDiff.x = (C1 < C2) ? (XM1Z - XM2Z) : (XP2Z - XP1Z);       // 1494-1501 取更平滑一侧的斜率
// Y 方向同式（1507-1524），步长 LDS_WIDTH
float DepthBase = ThisZ + ZDiff.x * FilterMin + ZDiff.y * FilterMin;   // 1534
```

#### 4.7.3 双边权重（与“平面预测值”比，而非与中心比）

`Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:1538-1569`：

```hlsl
for (y = FilterMin; y <= FilterMax; ++y) {
    float PlaneZ = DepthBase;
    for (x = FilterMin; x <= FilterMax; ++x) {
        Sample_AO = GetAOLin(...);
        SampleZ   = GetZLin(...);
        float SampleZDiff = abs(PlaneZ - SampleZ);              // 1555
        const float SpatialFilterWeight = 20000;                // 1557
        float Weight = 1.0f - saturate(SampleZDiff * SpatialFilterWeight); // 1558 三角(线性)双边核
        SumAO += Sample_AO * Weight;
        SumWeight += Weight;
        PlaneZ += ZDiff.x;                                      // 1565 列方向斜率步进
    }
    DepthBase += ZDiff.y;                                       // 1567 行方向
}
SumAO /= SumWeight;                                             // 1569
SumAO *= (PI / 2.0);                                            // 1571 补偿 2/π
```

**为什么是平面预测而非中心差**：

- 斜面上大面积区域 `SampleZDiff ≈ 0` → 权重 ≈ 1（地面平滑）；
- 物体轮廓处预测平面被“更平滑的一侧”限制 → 权重快速截断（帆布架脚管/油桶边缘锐利）。

**核范围**（`PostProcessAmbientOcclusion.cpp:1572-1590`）：

- `FilterWidth == 3` → `[-1,1]`；
- `== 4` → `[-1,2]`；
- 其它（默认 5）→ `[-2,2]`，标准 5×5。

#### 4.7.4 强度/幂次包装（必须遵守）

`Engine/Shaders/Private/PostProcessAmbientOcclusion.usf:1574-1576`：

```hlsl
float AmbientOcclusionIntensity = ScreenSpaceAOParams[0].w;       // 1574
float AmbientOcclusionPower     = ScreenSpaceAOParams[0].x * 0.5; // 1575 ★ 0.5
SumAO = 1 - (1 - pow(abs(SumAO), AmbientOcclusionPower))
            * AmbientOcclusionIntensity;                          // 1576
OutTexture[PixelPos] = SumAO;                                     // 1579
```

> **实现依赖**：`SpatialFilter` 必须为 1，Intensity/Power 才会应用；`r.GTAO.SpatialFilter=0` 时 AO 不经过任何 intensity/power 调制直接上采样。

#### 4.7.5 GLSL 450 计算着色器骨架

```glsl
layout(local_size_x = 16, local_size_y = 8, local_size_z = 1) in;

shared float aoLDS[20 * 12];
shared float zLDS[20 * 12];

int ldsIndex(ivec2 p) { return (p.y + 2) * 20 + (p.x + 2); }

void main()
{
    ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
    ivec2 lid = ivec2(gl_LocalInvocationID.xy);

    // 每线程载入 2 像素（16*8*2 = 256 个像素）
    for (int k = 0; k < 2; ++k) {
        ivec2 p = ivec2(lid.x + k * 16, lid.y); // 具体映射按 16×8 组内线性化
        int idx = ldsIndex(p);
        aoLDS[idx] = textureLod(aoTexture, uvFor(p), 0.0).r;
        zLDS[idx]  = textureLod(depthTexture, uvFor(p), 0.0).r; // device Z
    }
    barrier();

    // 中心像素：ThisZ = zLDS[ldsIndex(lid)]，按 §4.7.2 求 ZDiff.x/.y
    // 按 §4.7.3 做 5×5 加权，最后按 §4.7.4 包装
}
```

**移植红线**：

- 这是**整体 2D 5×5 盒式 + 双边权重**，不是可分离卷积；`ZData/AOData` 行列共用，权重在行内随 `PlaneZ` 变化，无法分离。
- 权重阈值 `20000` 是针对 **device Z（反向 Z）** 标定的；换到线性深度必须重新标定 `5e-5` 这个等效阈值，不能直接抄。
- kernel 声明 `16×8`，但 C++ 派发用 `GetGroupCount(OutputViewport.Rect.Size(), 8)`（`PostProcessAmbientOcclusion.cpp:1608`），即 8×8 分组 → 2× 冗余 ALU、重复写同一像素。移植时按 `16×8` 正确派发。
- **死代码警告**：`GTAOSpatialFilterPS`（`PostProcessAmbientOcclusion.usf:1588-1664`）是废弃的 5-tap 单向滤波，且 `OutColor = AO_C;`（`1663`）等于直接拷贝；`SmartUpsample` 整段被 `#if 0` 禁用（`1673-1811`，`1699`）。不要把这些当参考实现。

---

### 4.8 `PPV AO Param Mapping`（A8，adapt-interface）

#### 4.8.1 `ScreenSpaceAOParams[5]` 逐字段

C++ 填充见 `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp:341-406`；字段注释见 `PostProcessAmbientOcclusionCommon.ush:8-13`。

| 槽位 | C++ 表达式（行号） | Shader 消费点 | GTAO 是否生效 |
|---|---|---|---|
| `[0].x` = Power | `Settings.AmbientOcclusionPower`（396） | `PostProcessAmbientOcclusion.usf:1575`（×0.5）、`:397`（SSAO） | ✅（滤波内） |
| `[0].y` = Bias | `Settings.AmbientOcclusionBias / 1000.0f`（396） | `:221→245` `ViewSpacePosition += Bias*SceneDepth*ScaleFactor*(ViewSpaceNormal*FovFix)` | ❌ GTAO 不读 `[0].y` |
| `[0].z` = 1/Distance | `1/max(AmbientOcclusionDistance_DEPRECATED, ε)`（391,396） | `PostProcessAmbientOcclusionCommon.ush:328-332`（SSAO wedge 权重） | ❌ |
| `[0].w` = Intensity | `Settings.AmbientOcclusionIntensity`（396） | `:1574-1576`（GTAO）、`:397`（SSAO） | ✅（滤波内） |
| `[1].xy` | `ViewportUVToRandomUV`（351,397） | `:220,262,270`（SSAO random tex） | ❌ |
| `[1].z` = Radius | 见 4.8.2 | `:217→240`（SSAO） | ❌ **GTAO 不用 PPV 半径** |
| `[1].w` = Ratio | `UnscaledViewRect.W/H`（373,397） | `:216,229` | ⚠ 仅组 `FovFix.y`，GTAO 未用 |
| `[2].x` = ScaleFactor | `SceneViewport.Extent.X / InputViewport.Extent.X`（354,398） | `:222,471`（SSAO 位置重建） | ❌ |
| `[2].y` | `AmbientOcclusionMipThreshold / ScaleToFullRes`（398） | `Common.ush:165`（SSAO 上采样） | ❌ |
| `[2].z` = ScaleRadiusInWorldSpace | `1.0` if `RadiusInWS` else `0.0`（359-366,398） | `:223,240,296`（SSAO） | ❌ |
| `[2].w` = MipBlend | `Settings.AmbientOcclusionMipBlend`（398） | `Common.ush:206`（SSAO 多级混合） | ❌ |
| `[3].xy` | `(TAA index % 8) * (2.48, 7.52) / RandomizationSize.X`（386-389,399） | `:268-270`（SSAO 时域抖动） | ❌ |
| `[3].z` = StaticFraction | `clamp(AmbientOcclusionStaticFraction,0,1)`（378,399） | SSAO 静态分量 | ❌ |
| `[3].w` = InvTanHalfFov | `View.ViewMatrices.GetInvTanHalfFov().X`（376,399） | `:228-230` `FovFix=(InvTanHalfFov, Ratio*InvTanHalfFov, 1)`；用于 §4.5 FOVScale | ✅（间接） |
| `[4].x` = FadeMul | `1/max(1, AmbientOcclusionFadeRadius)`（381-382,400） | `:390-392, 913-915, 1065, 488-491` | ✅ |
| `[4].y` = FadeAdd | `-(AmbientOcclusionFadeDistance - FadeRadius) * InvFadeRadius`（400） | 同上 | ✅ |
| `[4].z` | `clamp(r.AmbientOcclusionMipLevelFactor, 0, 100)`（390,400） | `Common.ush:370-378`（SSAO mip） | ❌ |
| `[4].w` = FadeDistance | `Settings.AmbientOcclusionFadeDistance`（400） | `:858, 971, 1065`（硬早退 `if(SceneDepth > FadeDistance) AO=1`） | ✅ |

#### 4.8.2 Radius 的 cm→m 与缩放（仅 SSAO 生效）

`PostProcessAmbientOcclusion.cpp:358-371`：

```cpp
float AORadiusInShader = Settings.AmbientOcclusionRadius;      // 358（PPV 单位 = uu/cm）
float ScaleRadiusInWorldSpace = 1.0f;                          // 359
if (!Settings.AmbientOcclusionRadiusInWS) {                    // 361
    AORadiusInShader /= 400.0f;                                // 364
    ScaleRadiusInWorldSpace = 0.0f;                            // 365
}
float f = FMath::Log2((float)ScaleToFullRes);                  // 369
AORadiusInShader *= pow(Settings.AmbientOcclusionMipScale, f) / 4.0f;  // 371
```

> **关键结论**：`AORadiusInShader` 只写入 `[1].z`，而 GTAO 的两个内核（`PostProcessAmbientOcclusion.usf:845-922`、`1054-1121`）**从未读取 `[1].z`**。GTAO 的世界半径唯一来源是 `GTAOParams[3].y`，即 cvar `r.GTAO.FalloffEnd`（默认 200 uu），与 PPV 的 `AmbientOcclusionRadius` 无关。若要让 PPV Radius 驱动 GTAO，需要自行把 `AmbientOcclusionRadius` 传进 `GTAOParams[3].y`。

#### 4.8.3 `GTAOParams[5]` 逐字段

C++ 填充见 `PostProcessAmbientOcclusion.cpp:416-472`；字段注释见 `PostProcessAmbientOcclusion.usf:566-571`。

| 槽 | 值（行号） | Shader 消费 |
|---|---|---|
| `[0].xy` | `(cos, sin)` of `Rots[Frame%6]*(π/360)`（430-439） | `:820-821, 831-832`（逐帧旋转） |
| `[0].z` | `Offsets[(Frame/6)%4] * 0.25`（439） | `:833`（步进相位） |
| `[0].w` | `Offsets[Frame%4]`（439） | **未使用** |
| `[1].x` | `Frame`（444） | 未在 shader 逻辑中使用 |
| `[1].y` | `ThicknessBlend = clamp(1 - t*t, 0, 0.99)`（442-444） | `:655, 705, 746, 760` |
| `[2]` | `(DestSizeX, DestSizeY, 1/X, 1/Y)`（447-449） | `:943, 1035, 1141`（CS → BufferUV） |
| `[3].x` | `FallOffStart = FallOffEnd * ratio`（452-454,461） | **未使用** |
| `[3].y` | `FallOffEnd = r.GTAO.FalloffEnd`（452,461） | `:868, 1075` ← **唯一世界半径** |
| `[3].z` | `FallOffScale = 1/(End²-Start²)`（458,461） | **未使用** |
| `[3].w` | `FallOffBias = -Start²*Scale`（459,461） | **未使用** |
| `[4].x` | `AmbientOcclusionTemporalBlendWeight`（clamp 0.01..1，463,469） | `:1263, 1307`（时域混合权重） |
| `[4].y` | `NumAngles = clamp(r.GTAO.NumAngles, 1, 16)`（465,469） | `:886, 996, 1092` |
| `[4].z/.w` | `sin/cos(π/NumAngles)`（466-467,469） | `:887-888, 901-902, 1093-1094, 1109-1110` |

#### 4.8.4 距离淡出的完整数学

由 `[4].x=1/FadeRadius`、`[4].y=-(FadeDistance-FadeRadius)/FadeRadius`：

```text
fade(D) = saturate( D*(1/FadeRadius) - (FadeDistance-FadeRadius)/FadeRadius )
        = saturate( (D - (FadeDistance - FadeRadius)) / FadeRadius )
AO_out = lerp(AO_raw, 1, fade(D))            // PostProcessAmbientOcclusion.usf:913-915 / 1007-1009
硬早退：D > FadeDistance ⇒ AO = 1            // :858 / 971 / 1065
```

即：从 `FadeDistance − FadeRadius` 开始线性淡出，到 `FadeDistance` 完全无 AO。默认 `FadeDistance=8000`、`FadeRadius=5000`（`Scene.cpp:526-527`）⇒ 3000 uu 处开始淡出。

#### 4.8.5 PPV 默认值（`Scene.cpp:521-535`，`Scene.h:2082-2135`）

```text
AmbientOcclusionIntensity        = 0.5     (521, 2082 ClampMin 0 / ClampMax 1)
AmbientOcclusionStaticFraction   = 1.0     (522, 2086)
AmbientOcclusionRadius           = 200.0   (524, 2090 ClampMin 0.1 UIMax 500)
AmbientOcclusionRadiusInWS       = false   (534, 2094)
AmbientOcclusionFadeDistance     = 8000.0  (526, 2098)
AmbientOcclusionFadeRadius       = 5000.0  (527, 2102)
AmbientOcclusionDistance_DEPRECATED = 80.0 (525, 2107)
AmbientOcclusionPower            = 2.0     (528, 2110 ClampMin 0.1 UIMax 8)
AmbientOcclusionBias             = 3.0     (529, 2114 ClampMin 0 UIMax 10)
AmbientOcclusionQuality          = 50.0    (530, 2118)
AmbientOcclusionMipBlend         = 0.6     (531, 2122)
AmbientOcclusionMipScale         = 1.7     (532, 2126)
AmbientOcclusionMipThreshold     = 0.01    (533, 2130)
AmbientOcclusionTemporalBlendWeight = 0.1  (535, 2134 ClampMin 0 UIMax 0.5)
```

最终输出为 `PF_G8` 的 `ScreenSpaceAO`（`PostProcessAmbientOcclusion.cpp:317`）；SpatialFilter 读取**全分辨率** SceneDepth（`InputDepth=SceneDepth`，`PostProcessAmbientOcclusion.cpp:1597`），不是低分 AO 的深度。

#### 4.8.6 cvar 默认值（`PostProcessAmbientOcclusion.cpp:89-155`、`CompositionLighting.cpp:30-52`）

```text
r.AmbientOcclusion.Method       = 0     // 默认 SSAO！GTAO 必须显式置 1
r.GTAO.UseNormals               = 0     // 默认纯深度法线
r.GTAO.ThicknessBlend           = 0.5
r.GTAO.FalloffEnd               = 200.0
r.GTAO.FalloffStartRatio        = 0.5
r.GTAO.NumAngles                = 2
r.GTAO.FilterWidth              = 5
r.GTAO.PauseJitter              = 0
r.GTAO.Upsample                 = 1     // 声明后全工程无人读取
r.GTAO.Downsample               = 0     // 帮助文本写 "1: On (default)"，但默认值是 0
r.GTAO.TemporalFilter           = 1
r.GTAO.SpatialFilter            = 1
```

> `r.GTAO.Downsample` 的帮助文本与默认值不一致；**以默认值 0（全分辨率）为准**。这是源码文本不一致，不是本文的推断。

---

### 4.9 `Lagarde SpecularOcclusion`（A9，direct-port）

**UE 原文**（`Engine/Shaders/Private/ReflectionEnvironmentShared.ush:131-134`）：

```hlsl
half GetSpecularOcclusion(half NoV, half RoughnessSq, half AO)
{
    return saturate( pow(NoV + AO, RoughnessSq) - 1 + AO );
}
```

**调用点**（`Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf:198-201`）：

```hlsl
float AO = GBuffer.GBufferAO * AmbientOcclusion;          // 198 材质AO × 屏幕AO
float RoughnessSq = GBuffer.Roughness * GBuffer.Roughness; // 199
float SpecularOcclusion = GetSpecularOcclusion(NoV, RoughnessSq, AO); // 200
Color.a *= SpecularOcclusion;                             // 201
```

ClearCoat 再乘一次（`:264`）。

**GLSL 450**：

```glsl
float getSpecularOcclusion(float NoV, float roughnessSq, float ao)
{
    return clamp(pow(NoV + ao, roughnessSq) - 1.0 + ao, 0.0, 1.0);
}
```

**使用约定**：

- `AO = MaterialAO * ScreenAO`，不要把 `MaterialAO` 或 `ScreenAO` 单独代入；
- `RoughnessSq = Roughness * Roughness`；
- `NoV` 是法线与视向的点积，不要传 `1-NoV`。

**Lumen/SSGI 的更物理版本**（`Engine/Shaders/Private/Lumen/LumenScreenSpaceBentNormal.ush:29-52`）：

```text
SpecularOcclusion = ApproximateConeConeIntersection(
    Roughness*π, AO*π, acos(dot(BentNormal, R)))
```

并在 `AOπ<0.1` 时线性退化为 0。Maho 若暂不做 bent normal，用 Lagarde 即可。

---

### 4.10 其余可直接复用的算法（A10-A18）

#### A10. 8×8 receiver mask 位打包（direct-port）

`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:76-85`：

```hlsl
MaskAddress  = (VirtualAddress >> (7 - 3)) & VSM_RECEIVER_MASK_SUBMASK; // 4×4 子掩码
MaskQuadrant = (VirtualAddress >> (7 - 1)) & 1u;                        // 2×2 象限
InterlockedOr(
    OutPageReceiverMasks[PageOffset * 2u + MaskQuadrant],
    1u << (MaskAddress.y * 4u + MaskAddress.x));
```

- 每个 128×128 页对应 **2×2 个 uint**，每 uint 装 4×4=16 bit；
- 粗页用 `MarkFullPageReceiverMask` 写 `0xFFFF`（`929-936`）；
- GLSL：`atomicOr(pageReceiverMasks[pageOffset*2u + quadrant], 1u << (y*4u+x));`，`pageReceiverMasks` 用 `layout(r32ui) uniform uimage2D` 或 SSBO。

> **Maho 差异（不要降级）**：`<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmTypes.h:86-118` 现有 receiver mask 是 **4 words/page**（每个 `2×2` 象限一个 word，同时解析 X/Y 两轴），是 UE 2 words/page 的严格超集。移植时**保留 Maho 的 4 words 布局**，不要为了照抄 UE 公式把它压回 2 words；否则会丢掉 Y 轴的象限解析，边缘页覆盖判断退化。

#### A11. clipmap 页膨胀对角抖动（direct-port）

`VirtualShadowMapPageMarking.usf:606-612, 125-141`：

```hlsl
PageDilationDither = float2(
    (GroupIndex & 1) ? +1.0 : -1.0,
    (GroupIndex & 2) ? +1.0 : -1.0);
PageDilationOffset = PageDilationBorderSizeDirectional * PageDilationDither;
```

- 只在两个对角方向各补一页，**不是八页**；
- 默认 `PageDilationBorderSizeDirectional = 0.05`（`VirtualShadowMapArray.cpp:118-124`）；
- 目的：遮住页边界处的断裂/漏光缝。

#### A12. 局部光 mip 选择（direct-port）

`VirtualShadowMapProjectionCommon.ush:33-55` + `VirtualShadowMapDefinitions.h:137-155`：

```hlsl
// (1) 相机单像素在 shadow 空间的半径投影
RadiusXY      = 1.0 / (View.ViewSizeAndInvSize.xy * View.ViewToClip._m00_m11);
RadiusScreen  = min(RadiusXY.x, RadiusXY.y);
DepthScale    = SceneDepth * View.ViewToClip[2][3] + View.ViewToClip[3][3];
RadiusWorld   = DepthScale * RadiusScreen;

// (2) 投到 shadow clip，取 X 分量半径
RadiusClipH = mul(float4(RadiusWorld, 0, ShadowUVz.w, 1),
                  ProjectionData.ShadowViewToClipMatrix);
Footprint   = abs(RadiusClipH.x / RadiusClipH.w) * float(2 * VSM_VIRTUAL_MAX_RESOLUTION_XY);

// (3) 取 mip
Mip = uint(max(floor(log2(Footprint)
          + ResolutionLodBias + GlobalResolutionLodBias + ExtraBias), 0));
Mip = min(Mip, VSM_MAX_MIP_LEVELS - 1);          // = 7
if (MipMode == 1) Mip &= ~1u;  else if (MipMode == 2) Mip |= 1u;
```

- `MipMode` 来自 cvar `r.Shadow.Virtual.MarkPixelPagesMipModeLocal`，默认 0 = 用全部 8 级（`VirtualShadowMapArray.cpp:166-174`）；1=只用 16k/4k/1k/256，2=只用 8k/2k/512/128。
- GLSL 中 `_m00_m11` 对应 `viewToClip[0][0]` / `[1][1]`；`[2][3]` / `[3][3]` 按列主序索引。

#### A13. SMRT 射线长度钳制（direct-port）

见 §3.3.4，公式：

```text
scale(cosθ) = 0.75 · saturate(1.5 / (cosθ + cot(MaxRayAngleFromLight)·sinθ))
MaxRayAngleFromLight = 0.03 rad
```

#### A14. VSM normal bias（direct-port）

`VirtualShadowMapProjectionCommon.ush:140-145`：

```hlsl
float3 VirtualShadowMapGetNormalBiasLength(float3 TranslatedWorldPosition)
{
    float DistanceToCamera = GetDistanceToCameraFromViewVector(
        TranslatedWorldPosition - View.TranslatedWorldCameraOrigin);
    return max(0.02f,
        VirtualShadowMap.NormalBias * DistanceToCamera / GetCotanHalfFieldOfView().x);
}
```

- `NormalBias` 由 cvar `r.Shadow.Virtual.NormalBias`（默认 0.5，单位 mm）除以 1000 传入（`VirtualShadowMapArray.cpp:406-412, 561-563`）→ 实际 0.0005；
- **下限硬编码 0.02（世界单位）**；
- 使用点 `VirtualShadowMapProjection.usf:249`，且**次表面（SSS）跳过 normal bias**（`247-250`）。

#### A15. 页缓存年龄/LRU（adapt-interface）

见 §3.5.2。核心：

```text
Age = SceneFrameNumber - LastRequestedSceneFrameNumber
保留 = 本帧被请求 || 灯 unreferenced || Age <= 1000
```

#### A16. 页表 32-bit ABI（direct-port）

见 §3.1.2。GLSL：

```glsl
uint shadowEncodePageTable(uvec2 physPage, uint lodOffset, bool valid, bool anyLodValid)
{
    return (physPage.x & 0x3FFu)
         | ((physPage.y & 0x3FFu) << 10)
         | ((lodOffset & 0x3Fu) << 20)
         | (valid ? (1u << 30) : 0u)
         | (anyLodValid ? (1u << 31) : 0u);
}
```

#### A17. 页级 HZB 剔除（adapt-interface）

`VirtualShadowMapBuildPerPageDrawCommands.usf:279-316`：

```hlsl
PixelEstRadius = CalcClipSpaceRadiusEstimate(...) * 16384;
// 逐 mip：GetScreenRect → VirtualShadowMapGetUncachedScreenRect
// → OverlapsAnyValidPage（Hmip 页码位掩码）
// → IsVisibleMaskedHZB（当前帧 HZB 或静态 HZB）
```

- 静态缓存页用静态 HZB：`bUseStaticOcclusion = bCacheAsStatic`（`245-246`）；
- 统计项 `VSM_STAT_NON_NANITE_INSTANCES_{HZB,PAGE_MASK,EMPTY_RECT,FRUSTUM}_CULLED`（`VirtualShadowMapDefinitions.h:69-76`）。
- Maho 可先关闭 HZB，只保留页掩码/视锥剔除；正确性不受影响，只损失性能。

#### A18. 4-tap 最小上采样（direct-port）

`PostProcessAmbientOcclusion.usf:1350-1367`：

```hlsl
float2 Offset = GTAOUpsamplePixelSize * 0.25;                 // 1352
AOC = AO(UV); AO0..AO3 = AO(UV ± Offset.xy);                  // 1354-1358
return min(min(AO0, AO1), min(AO2, AO3));                     // 1360
```

`GTAOUpsamplePixelSize = 1/InputViewport.Extent`（`PostProcessAmbientOcclusion.cpp:1661`），bilinear+clamp（`1660`）。**取 min 是保守、保边、防漏光晕**；不要改成平均。

### 4.11 GTAO 时域滤波（A19，adapt-interface）

GTAO 的时域滤波是空间滤波之后的补充，只在 `r.GTAO.TemporalFilter=1` 时启用。入口 `GTAOTemporalFilterCS`（`PostProcessAmbientOcclusion.usf:1319-1337`），派发见 `PostProcessAmbientOcclusion.cpp:1357-1490`。

#### 4.11.1 重投影与速度可信度

- 速度重投影 `ReprojectPos`（`PostProcessAmbientOcclusion.usf:1158-1176`）；
- `VelocCompare = 1 - saturate(|Δv.x + Δv.y| * 100)`（`1254-1259`）。

#### 4.11.2 邻域范围与方差裁剪

- 基础邻域：`RangeVal = lerp(0.1, 0.0, VelocityMag)`（`1294`），把新 AO 限制在 `[NewAO − RangeVal, NewAO + RangeVal]`（`1295-1296`）。
- 方差裁剪 `NeighbourhoodClamp`（`1218-1251`，`GTAO_VARIANCE_CLIPPING` 分支 `1232-1246`）：
  ```text
  4 邻居均值 Mu、标准差 Sigma
  MinAO = max(Mu − 0.8σ, 0)
  MaxAO = min(Mu + 0.8σ, 1)
  ```
- 历史以 `BlendWeight = GTAOParams[4].x`（= PPV `AmbientOcclusionTemporalBlendWeight`）线性混合（`1307`）。

#### 4.11.3 GLSL 450 骨架

```glsl
vec2 prevUV = reproject(uv, velocity);
float3 prevAO = textureLod(historyAO, prevUV, 0.0).rgb;
float velMag = length(velocity);
float rangeVal = mix(0.1, 0.0, clamp(velMag, 0.0, 1.0));

vec3 mu = neighborhoodMean(aoTex, uv);
vec3 sigma = neighborhoodStddev(aoTex, uv, mu);
vec3 lo = max(mu - 0.8 * sigma, vec3(0.0));
vec3 hi = min(mu + 0.8 * sigma, vec3(1.0));
vec3 clamped = clamp(prevAO, lo, hi);

float blend = temporalBlendWeight;   // GTAOParams[4].x
float outAO = mix(clamped, newAO, blend);
```

> **移植注意**：`ReprojectPos` 的坐标系必须与 Maho 的 TAA/velocity 一致；如果 Maho 没有 velocity，先关时域滤波，只做空间滤波，不要用 `uv` 假装重投影。

---

## ⑤ 工业避坑与边界条件

### 5.1 Reverse-Z 深度：UE 与 Vulkan 的逐项对齐

#### 5.1.1 正确公式

UE 的 `FReversedZOrthoMatrix` 行布局（`Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h:65-72`）：

```text
row2 = (0, 0, -ZScale, 0)
row3 = (0, 0, 1 - ZOffset*ZScale, 1)
depth = 1 − ZScale·(z + ZOffset)
```

在 Maho/Vulkan 中，`gl_Position.z / w` 的 NDC 范围是 `[0,1]`，因此：

```text
近平面：depth = 1
远平面：depth = 0
深度测试：VK_COMPARE_OP_GREATER_OR_EQUAL
深度清除：0.0
```

#### 5.1.2 GLSL 450 正交矩阵（可直接抄）

```glsl
mat4 makeReverseZOrtho(float halfXY, float viewRadiusZ, float centerDeltaZ)
{
    float zScale  = 0.5 / viewRadiusZ;
    float zOffset = viewRadiusZ + centerDeltaZ;

    // GLSL 是列主序；这里的每个 vec4 是一列。
    return mat4(
        vec4(1.0 / halfXY, 0.0, 0.0, 0.0),
        vec4(0.0, 1.0 / halfXY, 0.0, 0.0),
        vec4(0.0, 0.0, -zScale, 0.0),
        vec4(0.0, 0.0, 1.0 - zOffset * zScale, 1.0)
    );
}
```

验证：

```text
z = -(viewRadiusZ + centerDeltaZ) ⇒ depth = 1
z = +(viewRadiusZ - centerDeltaZ) ⇒ depth = 0
```

> **Vulkan Y 约定**：Vulkan NDC 的 Y 轴向下。Maho 若沿用负 viewport height 的 Y-up 约定，这个矩阵不需要改；若使用原生 Y-down，请在 viewport/裁剪层统一翻转，不要在这个矩阵里再翻一次，否则 VSM 的 XY 页地址与 UE 参考会上下镜像。

#### 5.1.3 五个常见错误

| 错误 | 后果 | 正确做法 |
|---|---|---|
| 用 `LESS` 而不是 `GREATER_OR_EQUAL` | 深度测试反向，近处被远处遮挡 | Vulkan `VK_COMPARE_OP_GREATER_OR_EQUAL`；清除 0 |
| 把 UE 的 `FMatrix` 直接 memcpy 给 GLSL | 行列主序转置，投影全错 | 显式转置，或逐元素构造 GLSL `mat4` |
| 在 shader 里再写 `depth = 1 - z` | 二次反转，深度范围错 | 只让投影矩阵做反转；shader 用 `gl_FragCoord.z` 原值 |
| 用线性深度做 GTAO 双边滤波阈值 | 阈值 20000 失效，边缘全糊或全断 | 保留 device-Z 语义；换线性深度必须重标定 |
| 正交矩阵 XY 用 `2/halfXY` | clipmap 覆盖缩小一半，边缘漏页 | XY 用 `1/halfXY` |

#### 5.1.4 `ConvertFromDeviceZ` 的移植

Maho 已有 Reverse-Z 线性化函数时，直接复用；不要照抄 UE 的 `InvDeviceZToWorldZTransform` 布局。关键是：

- `TakeSmallerAbsDelta` 在 **device Z** 上做；
- 选定 `DeviceZ + delta` 后再 `ConvertFromDeviceZ`；
- 不要在“线性深度”上做 `TakeSmallerAbsDelta`，否则近处/远处阈值不一致。

### 5.2 低太阳角 3.3°：遮挡体深度不裁切

#### 5.2.1 结论

对“5 m 室内接收点 + 300 m 外 100 m 高墙 + 3.3° 仰角”：

- 遮挡体光空间 Z 偏移约 **294 m**（不是 1734 m，见 §3.2.5 校正）；
- 5 m 接收点选中 clipmap level 8，`RawLevelRadius = 5.12 m`，`ViewRadiusZ = 5,120 m`；
- **5,120 m ≫ 294 m，安全余量 17×**。

#### 5.2.2 必需的三道保护

1. **`ZRangeScale = 1000`**（UE 默认，`VirtualShadowMapClipmap.cpp:71-76`）；Maho 当前 1.0 必须改。
2. **方向光 clipmap 不做紧凑视锥剔除**：`ViewFrustumBounds = FConvexVolume()`，`BoundingSphere` 半径约 84 km（`VirtualShadowMapClipmap.cpp:470-487`）。Maho 若加紧凑 caster 视锥，会与 #1 叠加成第二个漏光根因。
3. **深度范围跨帧钉死**：`DeltaZ + LevelRadius > 0.9 * ViewRadiusZ` 才失效（`VirtualShadowMapCacheManager.cpp:213-252`）。否则相机移动会让深度范围呼吸，逐帧失效/闪烁。

#### 5.2.3 Maho 修复动作

```cpp
// VsmTypes.h:1113-1114
float ZRangeScale = 1000.0f;   // 原 1.0f

// VsmMath.h:271-278
SafeZRangeScale = (ZRangeScale > 10.0f) ? ZRangeScale : 10.0f;  // 原 0.05f
ViewRadiusZ     = Level.LevelRadius * SafeZRangeScale;
```

**代价**：float32 反向 Z 精度下降 + 潜在闪烁；1000 是 UE 调过的甜点值，不要随意调到 10000。

#### 5.2.4 验收断言

1. 在 3.3° 仰角、5 m 室内接收点、300 m 外 100 m 高墙场景，打印 `ShadowUVz.z` 与 `ViewToClip` 的 near/far：
   - 墙顶/墙基的 `ShadowUVz.z` 必须落在 `(0,1)`；
   - 不得出现 `z <= 0`（被近平面裁）或 `z >= 1`（被远平面裁）。
2. 关闭所有 fallback，确认室内像素的 VSM 采样 `bValid == true` 且 `ShadowFactor < 1`。
3. 相机沿墙移动 10 m，确认深度范围不逐帧失效（用 `UpdateClipmapLevel` 的失效计数器验证）。

### 5.3 16 槽 VSM 视锥预算（通常称“16 局部灯预算”：1 方向光 + 15 局部光）

#### 5.3.1 UE 事实与 Maho 约束

- UE 5.6 本次爬取范围内**没有硬编码 16 这个上限**；`PackedShadowMaskMaxLightCount` clamp 是 **32**（S1 §6.B）。
- 16 是 Maho 的工程预算，用于控制“至多 15 盏局部点光 × 6 面 = 90 个 face VSM（外加 1 个方向光）”的最坏情况。
- UE 的 distant 轮转默认 **1 盏/帧**（`r.Shadow.Virtual.MaxDistantUpdatePerFrame`，`ShadowSceneRenderer.cpp:31-36`），这是 16 槽预算的“泄压阀”。

#### 5.3.2 预算分配（`[推导]`）

```text
总槽位 N = 16
  P0 方向光：1
  P1 近景局部光：4（6 面，MinMip 保守）
  P2 中景局部光：6（可见面 3~4，mip+1）
  P3 远景/溢出：5（单页，mip 7，1 盏/帧轮转）
```

每盏灯进入预算前，必须先过 §3.4.1 的硬剔除：

```text
半径 → 聚光锥 → Rect 背面 → 法线背面 → spot/point 选面 → mip
```

#### 5.3.3 预算爆炸的四个征兆

| 征兆 | 根因 | 处理 |
|---|---|---|
| 某角度整片亮 | 页池耗尽 / 页未映射 → `ShadowFactor=1` | 查 `MaxPhysicalPages`、`MaxPagePoolLoadFactor`、distant 轮转 |
| 局部光边缘硬切 | `MinMipLevel` 高于实际渲染 mip | 补保守 `MinMipLevel`（§3.4.3） |
| 相机背后的灯仍在吃预算 | 用了投影屏幕位置而非距离 | 改 `ScreenRadius` 距离式（§3.4.2） |
| 灯格中后面的灯被误杀 | `PruneLightGridCS` 没把 distant 排末尾 | 保证 distant 在 cell 末尾，`break` 才安全 |

#### 5.3.4 验收

把相机旋转 180°，确认背后灯的 `ScreenRadius` 单调下降并进入 distant 分支；同时确认 16 槽中至少 1 个 distant 槽始终可用。

### 5.4 GTAO 前景漏黑边防护

#### 5.4.1 黑边的三个真实来源

| 来源 | 机制 | 防护 |
|---|---|---|
| 深度重建跨前景/背景 | 双线性插值把前景与背景深度混插，法线变成悬崖 | `TakeSmallerAbsDelta`：只取深度跳变更小的一侧（`PostProcessAmbientOcclusionCommon.ush:65-71`） |
| 双边滤波跨边缘 | 中心像素与邻居深度差大，但权重仍非零 | 平面预测比较 `abs(PlaneZ − SampleZ)`，不是 `abs(ThisZ − SampleZ)`（`PostProcessAmbientOcclusion.usf:1555`） |
| 上采样把暗 AO 扩到亮背景 | bilinear 平均导致光晕/黑边 | 4-tap 取 **min**（`PostProcessAmbientOcclusion.usf:1360`） |

#### 5.4.2 必须做对的五件事

1. **法线重建只在深度连续侧取差分**：`TakeSmallerAbsDelta` 不能省。
2. **空间滤波用平面预测**：左右/上下各做二阶外推，选残差更小的一侧；不要用中心像素直接减邻居。
3. **上采样取 min**：`min(min(AO0,AO1), min(AO2,AO3))`；不要平均。
4. **天空/Unlit 不参与 AO**：VSM 标页用 `ShadingModelID != SHADINGMODELID_UNLIT`（`VirtualShadowMapPageMarking.usf:505`）；GTAO 对天空像素 `AO=1`，不要用背景深度算法线。
5. **半像素对齐**：`QuarterOffset = AOSceneViewport_ExtentInverse * 0.125`（`PostProcessAmbientOcclusion.usf:850-852` 等），否则半分辨率会采到像素缝隙。

#### 5.4.3 黑边排查顺序

```text
先看 AO pass 原始输出（临时跳过 Upsample pass；`r.GTAO.Upsample` 本身无人读取）：
  ├─ 原始 AO 就有黑边 → 法线重建 / horizon 搜索 / 积分
  └─ 原始 AO 没有，上采样后才有 → 4-tap min / 半像素偏移
再看空间滤波：
  ├─ 关闭空间滤波后黑边消失 → 平面预测 / 阈值 20000 / LDS 边界
  └─ 仍在 → 深度重建
```

### 5.5 仅调制间接光：AO 的边界

#### 5.5.1 应用矩阵

| 光照项 | 是否乘 AO | 机制/出处 |
|---|---|---|
| 天光漫反射 | ✅ | `SkyVisibility = min(SkyVisibility, min(GBufferAO, ScreenAO))`（mode 0）或相乘（mode 1），`SkyLightingDiffuseShared.ush:64-83` |
| 反射捕获/IBL 镜面 | ✅ | `AO = GBufferAO * ScreenAO` → Lagarde `GetSpecularOcclusion`，`ReflectionEnvironmentPixelShader.usf:198-201`、`ReflectionEnvironmentShared.ush:131-134` |
| Lumen/SSGI 间接漫反射 | ✅ | `AOMultiBounce`，`DeferredShadingCommon.ush:1288-1294`；`DiffuseIndirectComposite.usf:298/302/593` |
| Lumen 粗糙镜面 | ✅ | `SpecularOcclusion`（Lagarde 或锥-锥），`LumenScreenSpaceBentNormal.ush:29-52` |
| 有阴影的直接光 | ❌ | `SurfaceShadow` 被 shadow map 整体覆写（`DeferredLightingCommon.ush:130/145/149`） |
| 无阴影的直接光（simple/preview） | ✅（兜底） | `Attenuation = DistanceAttenuation * AmbientOcclusion`，`DeferredLightingCommon.ush:498-530` |
| 自发光 | ❌ | Emissive 在 BasePass 单独相加，不经 AO（`BasePassPixelShader.usf` 相关段） |
| ClearCoat 镜面 | ✅（再乘一次） | `ReflectionEnvironmentPixelShader.usf:264` |

#### 5.5.2 直接光的精确边界

`Engine/Shaders/Private/DeferredLightingCommon.ush:361`：

```hlsl
Shadow.SurfaceShadow = AmbientOcclusion;   // 仅作为初值
```

随后 `GetShadowTerms` 调 `GetShadowTermsBase`：

- 当 `LightData.ShadowedBits != 0`：
  - 点光：`SurfaceShadow = LightAttenuation.z * StaticShadowing`（`:130`）；
  - 平行光：`SurfaceShadow = lerp(LightAttenuation.x, StaticShadowing, DynamicShadowFraction)`，再 `*= LightAttenuation.z`（`:145`、`:149`）。
- ⇒ **只有无 shadow map 的灯（`ShadowedBits==0`）才会保留 AO**；有阴影的灯完全不受 SSAO 影响。
- 接触阴影再乘：`OutShadow.SurfaceShadow *= ContactShadow`（`:226`）。

> **Maho 规范**：AO 只调 (a) 天光漫反射、(b) 反射捕获/IBL 镜面（Lagarde）、(c) Lumen/SSGI 间接漫反射与粗糙反射、(d) 无阴影灯的兜底遮蔽；**绝不乘直接光（有阴影）、绝不乘自发光**。

### 5.6 其余 12 个工业坑

| # | 坑 | 现象 | 正确做法 | 证据 |
|---:|---|---|---|---|
| 1 | 未映射页 = 全亮 | 某角度整片亮 | 查 `MaxPhysicalPages`、粗页、页膨胀、distant 轮转；不要加 fallback | `VirtualShadowMapProjectionCommon.ush:350-362, 524`、`VirtualShadowMapPhysicalPageManagement.usf:467-474` |
| 2 | 页池耗尽 | 部分区域无物理页 | `AllocateNewPageMappings` 的 else 分支不写页表 → 全亮；扩池/降 mip/轮转 | `VirtualShadowMapPhysicalPageManagement.usf:467-474` |
| 3 | 粗页缺失 | 视野外/相机背后无最低分辨率 | `MarkCoarsePages` 必须保留；局部光默认开，distant 标 mip 7 | `VirtualShadowMapPageMarking.usf:938-1011` |
| 4 | 页膨胀缺失 | 页边界断裂/漏光缝 | `PageDilationBorderSizeDirectional=0.05` + 对角第二页 | `VirtualShadowMapPageMarking.usf:606-612, 125-141` |
| 5 | receiver mask 未开却用贪心 mip | 高分辨率 mip 无几何 → 漏光 | 未开 receiver mask 时强制 `Mip=0`；开了则用接收深度 mip | `VirtualShadowMapProjectionCommon.ush:57-72` |
| 6 | SSS 被 normal bias 推飞 | 次表面出现阴影错位 | SSS 跳过 normal bias | `VirtualShadowMapProjection.usf:247-250` |
| 7 | 点光跨面接缝 | 立方体面边界硬切 | SMRT 双面状态 + 从 END 向 START 采样 + 重置外推 | `VirtualShadowMapProjectionSpot.ush:149-184, 208-247` |
| 8 | 面矩阵 UV 镜像 | 点光影子左右/上下反 | 确认 VSM 面矩阵等价于 `LookFrom·diag(1,−1,−1)` | `ShadowRendering.cpp:2990` |
| 9 | 空间滤波 dispatch 16×8 vs 8×8 | 2× 冗余 ALU、重复写 | 按 16×8 派发 | `PostProcessAmbientOcclusion.usf:1421`、`PostProcessAmbientOcclusion.cpp:1608` |
| 10 | 以为 PPV Radius 驱动 GTAO | 调 Radius 无效果 | GTAO 世界半径 = `r.GTAO.FalloffEnd`；要接 PPV 就显式传 `GTAOParams[3].y` | `PostProcessAmbientOcclusion.cpp:416-472` |
| 11 | 关掉 SpatialFilter 后 Intensity/Power 失效 | 调 Intensity 无效果 | Intensity/Power 只存在于 SpatialFilter pass；要么保留 pass，要么把包装移到上采样 | `PostProcessAmbientOcclusion.usf:1574-1576` |
| 12 | 默认 `r.AmbientOcclusion.Method=0` | 以为开了 GTAO，实际是 SSAO | 显式设 1；`r.GTAO.UseNormals=0` 才是纯深度 | `PostProcessAmbientOcclusion.cpp:89-155` |

### 5.7 验收清单（可直接贴到 PR 模板）

- [ ] 5 m 室内 + 300 m 外墙 + 3.3°：室内无漏光，墙影连续。
- [ ] 点光六向薄片：只有对应面有页，UV 不镜像。
- [ ] 相机旋转 180°：背后灯 `ScreenRadius` 下降并进入 distant。
- [ ] 页池占用 < 0.85：无“整片亮”。
- [ ] 临时跳过 Upsample pass 看 GTAO 原始输出，无黑边；接回 Upsample 后也无黑边。
- [ ] 直接光（有阴影）不受 AO 影响；自发光不受 AO 影响。
- [ ] 关掉 `SpatialFilter` 时，确认 Intensity/Power 行为符合预期（或明确禁止该组合）。
- [ ] 所有矩阵/深度约定用 §5.1 的五条错误表逐项核对。

---

## ⑥ 面向 Maho 的落地裁剪与移植映射表

### 6.1 Maho 约束与总体裁剪

| 约束 | 设计含义 |
|---|---|
| Vulkan 1.3 | 用 `VkImage`/`VkBuffer`/`VkCommandBuffer`；计算着色器用 `GL_EXT_control_flow_attributes` 可选；不要引入 D3D12 风格 RDG |
| 右手系 | 世界空间与光空间显式定义；不要假设 UE 的左手系 |
| Reverse-Z | `VK_COMPARE_OP_GREATER_OR_EQUAL`，清除 0，近=1 远=0；矩阵见 §5.1.2 |
| GLSL 450 | 用 `textureLod`、`imageAtomicOr`、`subgroupAny`（若启用）、`barrier()`；不要用 HLSL 的 `InterlockedOr` 语法 |
| 零跨插件 `.lib` | 所有 CPU 数学 header-only；GLSL 独立编译 SPIR-V；不跨插件导出 C++ ABI；不依赖 UE 模块 |
| 只写报告 | 本节只是映射建议，不是对 Maho 源码的修改 |

**总体裁剪原则**：

1. **保留**：页表 ABI、4 链表、clipmap 正交深度、6 面选面、receiver mask、页膨胀、粗页、distant 轮转、GTAO 弧积分、双边滤波、Lagarde、AOMultiBounce。
2. **简化**：Nanite 页级光栅 → 普通间接绘制；每页 HZB → 可先关闭；SMRT 跨面 → 可先做单面 + 点光 6 面硬采样；Substrate/水体/froxel → 只保留深度 + 法线 + unlit mask。
3. **不要照搬**：UE 的 RDG 生命周期、`FRDGScatterUploadBuffer`、`FVirtualShadowMapArrayCacheManager` 的 UObject 依赖、Nanite 的 `InstanceCullingLoadBalancer`、UE 的 `FMatrix` 行主序、UE 的 `FPackedShadowMask` 具体格式。

### 6.2 逐项移植映射表

| # | UE 5.6 元素 | 源码位置 | Maho 目标实现 | 移植级别 | 验收 |
|---:|---|---|---|---|---|
| 1 | 页表 `RWTexture2D<uint>` | `VirtualShadowMapArray.cpp:1937-1948` | `VkImage` `VK_FORMAT_R32_UINT` + `STORAGE_IMAGE`；`imageAtomicOr`；先查 `VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT`，不支持则退回 SSBO | **direct-port** | 页表项位段与 UE 一致；无 CPU 回读 |
| 2 | 页表 32-bit ABI | `PageAccessCommon.ush:221-265` | GLSL `shadowEncodePageTable` / `shadowDecodePageTable` | **direct-port** | 位段单测：PhysX/PhysY/LODOffset/Valid/AnyLOD |
| 3 | 物理页池 2048 | `VirtualShadowMapArray.cpp:91-100` | `VkImage` atlas（或 array）；页 128×128 | **direct-port** | 页池占用统计；OOM 不崩溃 |
| 4 | 4 链表 + wave 原子 | `VirtualShadowMapPhysicalPageManagement.usf:34-105` | SSBO `uint` 链表；`atomicAdd`/`subgroupAdd` | **adapt-interface** | 并发压测：无重复分配/丢失 |
| 5 | 投影参数上传 | `VirtualShadowMapArray.cpp:1872-1884` | `VkBuffer` UBO/SSBO `std140/std430`；每帧一次 | **adapt-interface** | 无页表上传；仅投影矩阵/级范围/bias |
| 6 | 方向光 clipmap 正交 | `VirtualShadowMapClipmap.cpp:445-447`、`OrthoMatrix.h:65-72` | `makeReverseZOrtho`（§5.1.2）；`ZRangeScale=1000` | **direct-port** | 5 m/300 m/3.3° 不漏 |
| 7 | `GetCubeFace` | `VirtualShadowMapProjectionCommon.ush:324-333` | GLSL `vsmGetCubeFace` | **direct-port** | 六向薄片 |
| 8 | 点光 6 面矩阵 | `ShadowSetup.cpp:1112-1155`、`ShadowRendering.cpp:2990` | 每面 `view` 矩阵 + `diag(1,−1,−1)` 等价；面序 `+X..−Z` | **adapt-interface** | UV 不镜像；面序一致 |
| 9 | 屏幕深度标页 | `VirtualShadowMapPageMarking.usf:445-744` | 8×8 compute；深度 + 法线 + unlit mask | **adapt-interface** | 每可见像素页 `ALLOCATED=1` |
| 10 | receiver mask 8×8 | `VirtualShadowMapPageMarking.usf:76-85` | **保留 Maho 4 words/页**（`VsmTypes.h:86-118`；UE 2 words 是子集）；`imageAtomicOr` | **adapt-interface** | 位图可视化；X/Y 两轴象限不丢 |
| 11 | 页膨胀 0.05 | `VirtualShadowMapPageMarking.usf:606-612, 125-141` | 同公式；对角第二页 | **direct-port** | 页边界无裂缝 |
| 12 | 粗页兜底 | `VirtualShadowMapPageMarking.usf:938-1011` | 方向光 coarse levels 15-18；局部/distant mip 7 | **direct-port** | 相机背后有最低分辨率 |
| 13 | Nanite 页池光栅 | `VirtualShadowMapArray.cpp:3231-3377` | 普通间接绘制到页池 atlas；`vkCmdDrawIndexedIndirect` | **adapt-interface** | 页池即 RT；无额外拷贝 |
| 14 | 非 Nanite 页剔除 | `VirtualShadowMapBuildPerPageDrawCommands.usf:279-316` | 逐页 frustum + 页掩码；HZB 可后置 | **adapt-interface** | 关闭 HZB 仍正确 |
| 15 | 每页 HZB | `VirtualShadowMapArray.cpp:829-836` | 可选 compute HZB；1/4 页池 | **reference-only** | 可延后 |
| 16 | 页缓存年龄/LRU | `VirtualShadowMapPhysicalPageManagement.usf:272-331` | GPU 4 链表 + 年龄；CPU 只读镜像 | **adapt-interface** | 1000 帧年龄；receiver mask 强制动态失效 |
| 17 | 局部光 `MinMipLevel` | `ShadowSceneRenderer.cpp:335-347` | `GetConservativeMipLevelLocal`；多 view 取 min | **adapt-interface** | 局部光无硬边/漏光 |
| 18 | distant 轮转 | `ShadowSceneRenderer.cpp:227-267` | 最小堆；1 盏/帧；单页 + mip 7 | **adapt-interface** | 16 槽预算不爆 |
| 19 | GTAO 深度法线 | `PostProcessAmbientOcclusion.usf:601-639` | GLSL `getViewSpaceNormalFromDepth`；`TakeSmallerAbsDelta` | **adapt-interface** | 轮廓无悬崖法线 |
| 20 | GTAO 弧积分 | `PostProcessAmbientOcclusion.usf:771-795` | `computeInnerIntegral`；保留 `-2.0` 或显式开关 | **direct-port** | 与 UE 对比图 |
| 21 | GTAO Falloff | `PostProcessAmbientOcclusion.usf:697-768, 868-877` | `pixelRadius`/`stepRadius`/`attenFactor` | **adapt-interface** | `R/√2` 有效半径 |
| 22 | GTAO 多弹跳 | `DeferredShadingCommon.ush:1288-1294` | `aomMultiBounce` | **direct-port** | 暗部不死黑 |
| 23 | 双边空间滤波 | `PostProcessAmbientOcclusion.usf:1372-1580` | 16×8 compute；20×12 LDS；平面预测 | **adapt-interface** | 5×5 保边；无黑边 |
| 24 | PPV 参数映射 | `PostProcessAmbientOcclusion.cpp:341-472` | Maho `GtaoSettings`/`AoParams`；只映射有效字段 | **adapt-interface** | Radius 不误接；Intensity/Power 依赖 SpatialFilter |
| 25 | Lagarde 镜面遮蔽 | `ReflectionEnvironmentShared.ush:131-134` | GLSL `getSpecularOcclusion` | **direct-port** | `MaterialAO*ScreenAO` |
| 26 | 仅间接光 | `DeferredLightingCommon.ush:361/130/145/149`、`SkyLightingDiffuseShared.ush:64-83` | 直接光只乘 shadow；间接乘 AO；自发光不乘 | **adapt-interface** | 直接光/自发光回归 |
| 27 | 4-tap 最小上采样 | `PostProcessAmbientOcclusion.usf:1350-1367` | GLSL `min` of 4 taps | **direct-port** | 无上采样黑边 |
| 28 | 页表 CPU 镜像 | `<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmMath.h:1041-1145` | 只读调试/单测；不作为每帧正确性路径 | **reference-only** | 关闭镜像仍正确 |

### 6.3 Maho 建议模块布局（仅文档建议，不创建源码）

```text
<repo-root>/Plugins/VirtualShadowMap/
├─ Public/VirtualShadowMap/
│  ├─ VsmTypes.h                 // 常量、页表 ABI、设置结构（POD）
│  └─ VsmMath.h                  // 纯数学：clipmap、mip、face、reverse-Z ortho
├─ Private/
│  ├─ VirtualShadowMapModule.cpp // 插件入口；不导出跨插件 C++ ABI
│  ├─ VsmPageTable.cpp           // VkImage R32_UINT + atomicOr
│  ├─ VsmPhysicalPages.cpp       // 4 链表 + 年龄 + 分配
│  ├─ VsmPageMarking.cpp         // 8×8 compute 派发
│  ├─ VsmRaster.cpp              // 间接绘制到页池 atlas
│  └─ VsmProjection.cpp          // 光照 pass 内采样
├─ Shaders/
│  ├─ VsmPageMarking.comp
│  ├─ VsmProjection.glsl
│  ├─ GtaoHorizon.comp
│  ├─ GtaoSpatialFilter.comp
│  └─ AoComposite.glsl
└─ Tests/
   ├─ VsmMathTests.cpp           // 公式/矩阵/位段单测
   └─ GtaoMathTests.cpp
```

**零跨插件 `.lib` 的落地规则**：

- `VsmMath.h` 只包含 `<cmath>`/`<cstdint>`/`glm`（若 Maho 已有），不 include UE 或插件私有头；
- 所有导出符号用 `extern "C"` 或纯 POD，避免 C++ ABI 跨 `.lib`；
- GLSL 编译为 SPIR-V 在构建期完成，不在运行时 `hlslcc`；
- Vulkan 对象由 Maho RHI 传入，插件不创建 `VkInstance`/`VkDevice`。

### 6.4 移植顺序（M0~M8）

| 阶段 | 内容 | 前置 | 验收 |
|---|---|---|---|
| M0 | 纯数学头：`makeReverseZOrtho`、`vsmGetCubeFace`、`aomMultiBounce`、`getSpecularOcclusion` | 无 | 单测对比 UE 公式 |
| M1 | DepthPrepass + 纯深度法线 | M0 | 法线可视化，轮廓无悬崖 |
| M2 | 方向光 clipmap + `ZRangeScale=1000` | M1 | 3.3°/300 m 不漏 |
| M3 | 页表 + 标页 + receiver mask | M2 | 每可见像素有页 |
| M4 | 物理页池 + 间接光栅 | M3 | 页池即 RT；无额外拷贝 |
| M5 | VSM 投影 + 6 面点光 | M4 | 六向薄片 |
| M6 | GTAO Horizon + Integrate | M1 | AO 原始输出无黑边 |
| M7 | 双边空间滤波 + 上采样 | M6 | 保边；无上采样黑边 |
| M8 | AO 只调间接光 + Lagarde | M7、M5 | 直接光/自发光回归 |

### 6.5 验收矩阵（DoD）

| 维度 | 指标 | 通过条件 |
|---|---|---|
| 漏光 | 5 m 室内 / 300 m 墙 / 3.3° | 室内 `ShadowFactor < 1` 的像素占比与 UE 参考差 < 2% |
| 页覆盖 | 可见接收点 | `VSM_FLAG_ALLOCATED` 覆盖率 = 100% |
| 面序 | 点光六向 | 每向只有对应面有页；UV 误差 0 |
| 性能 | 16 灯 / 2048 页 | 页池占用 < 0.85；无 OOM |
| GTAO 保边 | 前景/背景轮廓 | 无 1 px 黑边/光晕；与 UE 参考 PSNR > 35 dB |
| AO 边界 | 直接光/自发光 | 开关 AO 前后，直接光/自发光像素差异 = 0 |
| 深度 | Reverse-Z | 近处遮挡远处；`GREATER_OR_EQUAL`；清除 0 |
| 构建 | 零跨插件 `.lib` | `dumpbin /dependents` 无 UE/跨插件私有库 |

### 6.6 风险登记

| 风险 | 概率 | 影响 | 缓解 |
|---|---|---|---|
| `ZRangeScale=1000` 导致反向 Z 精度/闪烁 | 中 | 中 | 保持 1000；必要时局部提高 near 精度；用 UE 同款 0.9 缓存门限 |
| 页池 2048 不够 | 中 | 高 | 降 mip、distant 轮转、动态分辨率偏置；不要盲目扩池 |
| 6 面点光 UV 镜像 | 中 | 高 | 用 §3.3.2 的 `diag(1,−1,−1)` 核对；六向薄片验收 |
| GTAO `SinGamma` 2× 导致对比度不同 | 高 | 低 | 显式开关：`UE_PARITY` / `MATH_CORRECT` |
| 空间滤波阈值用线性深度 | 中 | 高 | 保留 device-Z；或重标定 20000 |
| 16 灯预算 starvation | 中 | 中 | 保留 distant 槽；按 `ScreenRadius` 排序；最少 1 盏/帧轮转 |
| Vulkan 没有 `WaveActiveAnyTrue` | 低 | 低 | 用 `subgroupAny` 或标量 fallback；不改变算法 |
| 跨插件 ABI | 低 | 高 | header-only + POD + `extern "C"`；禁止跨 `.lib` 传 STL |

---

## 附录 A：源码路径与行号总索引

> 本索引确保侦察记录中的每个精确路径/行号都有落点；正文已按主题引用，此处按文件汇总。

### A.1 VSM

| 文件（相对路径） | 本文使用行号 |
|---|---|
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp` | `29-42, 44-55, 71-76, 145-150, 160-165, 199-208, 230-239, 305-306, 323-332, 339, 342-460, 347, 349, 350, 352-357, 359-361, 372-377, 383, 425-426, 428-429, 433-441, 444-447, 450-456, 470-482, 484-487` |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp` | `91-100, 118-124, 126-132, 131-133, 166-174, 383-396, 399-404, 406-412, 425-438, 435-442, 499-506, 515-520, 561-563, 649, 680-685, 709-710, 715, 741, 829-836, 1804-2575, 1872-1884, 1937-1948, 2006-2017, 2032-2051, 2076-2101, 2103-2155, 2157-2324, 2166, 2191-2193, 2328-2333, 2340-2392, 2356, 2394-2408, 2410-2412, 2414-2433, 2435-2461, 2463-2478, 2488-2508, 2509-2527, 2546-2569, 3231-3377, 3253-3267, 3306-3323` |
| `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp` | `82-101, 82-88, 90-95, 97-101, 103-108, 110-123, 133-139, 186-256, 213-252, 217, 228, 249, 318-360, 343-356, 426-548, 1152-1174, 1594-1632` |
| `Engine/Source/Runtime/Renderer/Private/Shadows/ShadowSceneRenderer.cpp` | `31-36, 38-44, 162-169, 210-221, 227-267, 238-267, 253-258, 284-290, 335-347, 372-375, 380-405, 407-428, 450, 672-724, 709, 720, 723, 793-817, 805, 816, 902-921` |
| `Engine/Source/Runtime/Renderer/Private/ShadowSetup.cpp` | `1112-1130, 1134, 1142-1155, 4224-4236` |
| `Engine/Source/Runtime/Renderer/Private/ShadowRendering.cpp` | `2979-3005, 2990` |
| `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp` | `2100-2134, 2130-2131, 2133, 2309, 2346, 2579, 2625, 2763-2767, 2809-2824, 2817, 2819, 2863-2873, 2905, 2989` |
| `Engine/Source/Runtime/Renderer/Private/LightRendering.cpp` | `803-821, 1491, 1513` |
| `Engine/Source/Runtime/Engine/Private/LocalLightSceneProxy.cpp` | `92-99, 101-109` |
| `Engine/Source/Runtime/Engine/Private/Components/SpotLightComponent.cpp` | `147-165` |
| `Engine/Source/Runtime/Core/Public/Math/OrthoMatrix.h` | `65-72` |
| `Engine/Source/Runtime/Core/Public/Math/Matrix.inl` | `958-976` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf` | `49-53, 76-85, 87-142, 125-141, 144-158, 328-384, 411-422, 445-450, 467, 470-473, 492, 505-506, 598-604, 606-612, 610-612, 627-628, 630-670, 656-669, 673-744, 688-692, 696-701, 703-710, 712-723, 727-739, 741-742, 776-922, 929-936, 938-1011, 974-997, 999-1009` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionCommon.ush` | `15-21, 33-55, 57-72, 140-145, 266-297, 289, 301-322, 313-322, 324-333, 350-362, 452-525, 460-508, 466-470, 524` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionSpot.ush` | `149-184, 208-247, 278-287, 289-488, 300-305, 311-315, 325-332, 328, 330, 332, 343-347, 384-424, 390-395, 480-483` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush` | `167-173, 229` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjection.usf` | `179, 247-250, 249, 261-266, 806` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPhysicalPageManagement.usf` | `34-43, 34-105, 227-415, 242-253, 272-331, 272-276, 313-325, 327-331, 343-351, 402-414, 429, 439-452, 467-474` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapBuildPerPageDrawCommands.usf` | `150, 245-246, 279-316, 320` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageAccessCommon.ush` | `221-265, 242-254, 314-328` |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTCommon.ush` | 由 S1 索引（模板） |
| `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapCacheInvalidation.ush` | `41-155, 71-76, 114, 116-136, 137-140` |
| `Engine/Shaders/Shared/VirtualShadowMapDefinitions.h` | `11-19, 55, 69-76, 137-155` |

### A.2 GTAO

| 文件（相对路径） | 本文使用行号 |
|---|---|
| `Engine/Shaders/Private/PostProcessAmbientOcclusion.usf` | `25, 27, 397, 538-563, 566-571, 601-639, 614, 616-636, 642-646, 648-694, 697-768, 704-765, 771-795, 799-802, 804-810, 812-836, 845-922, 850-852, 855-915, 868-877, 886-888, 892-909, 934-949, 966-967, 1016-1021, 1054-1121, 1059-1060, 1131-1147, 1158-1176, 1218-1251, 1254-1259, 1261-1308, 1265-1266, 1294-1296, 1307, 1319-1337, 1350-1367, 1352-1360, 1364-1367, 1372-1580, 1385-1388, 1390-1394, 1421, 1438-1468, 1451, 1469, 1472-1473, 1485-1502, 1507-1524, 1534, 1538-1569, 1549, 1555-1558, 1565-1567, 1569-1576, 1579, 1588-1664, 1608, 1615-1680, 1661, 1673-1811, 1699` |
| `Engine/Shaders/Private/PostProcessAmbientOcclusionCommon.ush` | `8-13, 65-71, 75-94, 96, 106-108, 165, 206, 328-332, 370-378` |
| `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.cpp` | `32-38, 89-155, 284-308, 317, 341-406, 358-371, 391-400, 416-472, 422-444, 430-439, 442-444, 447-449, 452-461, 463-469, 476-509, 1084-1179, 1090, 1099-1100, 1132, 1139-1145, 1183-1271, 1254-1255, 1275-1403, 1357-1490, 1496-1611, 1552, 1572-1590, 1592-1608, 1615-1680, 1660-1661` |
| `Engine/Source/Runtime/Renderer/Private/CompositionLighting/PostProcessAmbientOcclusion.h` | `28-43, 45-54` |
| `Engine/Source/Runtime/Renderer/Private/CompositionLighting/CompositionLighting.cpp` | `30-52, 157, 640-687, 689-729, 713-718` |
| `Engine/Source/Runtime/Renderer/Private/SceneRendering.h` | `970-971, 1170-1171` |
| `Engine/Source/Runtime/Renderer/Private/DeferredShadingRenderer.cpp` | `2346, 2579, 2905` |
| `Engine/Shaders/Private/DeferredShadingCommon.ush` | `1287-1294` |
| `Engine/Shaders/Private/BasePassCommon.ush` | `229-264, 237-263` |
| `Engine/Shaders/Private/BasePassPixelShader.usf` | `1338, 1341, 1447, 1520, 2096, 2165` |
| `Engine/Shaders/Private/SkyLightingDiffuseShared.ush` | `32-83, 64-83, 68, 73, 79-80, 135` |
| `Engine/Shaders/Private/ReflectionEnvironmentShared.ush` | `131-134` |
| `Engine/Shaders/Private/ReflectionEnvironmentPixelShader.usf` | `198-201, 264, 429, 578, 596` |
| `Engine/Shaders/Private/DeferredLightingCommon.ush` | `130, 145, 149, 226, 361, 498-530` |
| `Engine/Shaders/Private/Lumen/LumenScreenSpaceBentNormal.ush` | `12-27, 29-52` |
| `Engine/Shaders/Private/DiffuseIndirectComposite.usf` | `163-190, 181-182, 298, 302, 593` |
| `Engine/Shaders/Private/Lumen/LumenScreenProbeGather.usf` | `1250, 1341` |
| `Engine/Shaders/Private/Substrate/SubstrateExport.ush` | `85-86` |
| `Engine/Shaders/Private/MaterialTemplate.ush` | `3295, 4050` |
| `Engine/Shaders/Private/SceneTexturesCommon.ush` | `171-178` |
| `Engine/Shaders/Private/Common.ush` | `1720-1727` |
| `Engine/Source/Runtime/Engine/Classes/Engine/Scene.h` | `2082-2135` |
| `Engine/Source/Runtime/Engine/Private/Scene.cpp` | `521-535` |

### A.3 Maho（只读观察）

| 文件（相对路径） | 本文使用行号 |
|---|---|
| `<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmTypes.h` | `81, 86-118, 123-126, 236, 1113-1114, 181-534` |
| `<repo-root>/Plugins/VirtualShadowMap/Public/VirtualShadowMap/VsmMath.h` | `271-278, 741-763, 786-795, 819, 1041-1145` |
| `<repo-root>/Plugins/VirtualShadowMap/Private/VirtualShadowMapModule.cpp` | `140-151` |

---

## 附录 B：关键常量速查

| 常量/参数 | 值 | 来源 |
|---|---:|---|
| VSM 页边长 | 128 | `VirtualShadowMapDefinitions.h:11-19` |
| VSM 最细级页数/轴 | 128 | 同上 |
| VSM 虚拟最大分辨率 | 16384 | 同上 |
| VSM mip 数 | 8 | 同上 |
| VSM 单页 VSM 上限 | 8192 | `VirtualShadowMapDefinitions.h:55` |
| 物理页池 | 2048 | `VirtualShadowMapArray.cpp:91-100` |
| 页年龄上限 | 1000 帧 | `VirtualShadowMapCacheManager.cpp:82-88` |
| 灯年龄上限 | 10 帧 | `VirtualShadowMapCacheManager.cpp:90-95` |
| 静态阈值 | 100 帧 | `VirtualShadowMapCacheManager.cpp:97-101` |
| 方向光 `FirstLevel` | 6 | `VirtualShadowMapClipmap.cpp:44-55` |
| 方向光 `LastLevel` | 22 | 同上 |
| 方向光级数 | 17 | `VirtualShadowMapClipmap.cpp:305-306` |
| `ZRangeScale` | 1000 | `VirtualShadowMapClipmap.cpp:71-76` |
| 页膨胀 | 0.05 | `VirtualShadowMapArray.cpp:118-124` |
| 像素步进 | 2×2 | `VirtualShadowMapArray.cpp:383-396` |
| 粗页方向光级 | 15~18 | `VirtualShadowMapClipmap.cpp:57-69` |
| distant 更新时间 | 1 盏/帧 | `ShadowSceneRenderer.cpp:31-36` |
| `MaxDistantUpdatePerFrame` | 1 | 同上 |
| GTAO 世界半径 | 200 uu | `PostProcessAmbientOcclusion.cpp:89-155` |
| GTAO 角度数 | 2 | 同上 |
| GTAO 空间滤波宽度 | 5 | 同上 |
| GTAO 像素半径上限 | 256 | `PostProcessAmbientOcclusion.usf:538-563` |
| GTAO 厚度 | 0.5 → 0.75 | `PostProcessAmbientOcclusion.cpp:442-444` |
| 空间滤波阈值 | 20000 | `PostProcessAmbientOcclusion.usf:1557` |
| PPV AO Intensity | 0.5 | `Scene.cpp:521` |
| PPV AO Radius | 200 | `Scene.cpp:524` |
| PPV FadeDistance | 8000 | `Scene.cpp:526` |
| PPV FadeRadius | 5000 | `Scene.cpp:527` |
| PPV Power | 2.0 | `Scene.cpp:528` |
| PPV Bias | 3.0 | `Scene.cpp:529` |
| PPV TemporalBlend | 0.1 | `Scene.cpp:535` |

---

## 附录 C：公式速查

```text
【方向光 clipmap】
L_abs    = log2(|P − ClipmapOrigin|)
L_biased = floor(L_abs + ResolutionLodBias + GlobalLodBias + ExtraBias)
L_clip   = max(MinLevelClamp, L_biased)
Index    = max(0, L_clip − ClipmapLevel)

RawRadius = 2^(L+1)                  // cm
HalfXY    = 2 * RawRadius
ViewRadiusZ = RawRadius * ZRangeScale  // ZRangeScale = 1000
ZScale    = 0.5 / ViewRadiusZ
ZOffset   = ViewRadiusZ + ΔZ
depth     = 1 − ZScale*(z + ZOffset)

【点光选面】
0=+X, 1=−X, 2=+Y, 3=−Y, 4=+Z, 5=−Z

【局部光 mip】
RadiusXY     = 1 / (ViewSizeAndInvSize.xy * ViewToClip._m00_m11)
RadiusScreen = min(RadiusXY.x, RadiusXY.y)
DepthScale   = SceneDepth * ViewToClip[2][3] + ViewToClip[3][3]
RadiusWorld  = DepthScale * RadiusScreen
RadiusClipH  = ShadowViewToClip * float4(RadiusWorld, 0, ShadowUVz.w, 1)
Footprint    = |RadiusClipH.x / RadiusClipH.w| * 2 * 16384
Mip          = clamp(floor(log2(Footprint) + bias), 0, 7)

【GTAO 像素跨度】
PixelRadius = max(min(WorldRadius*ViewportY*InvTanHalfFov / ViewZ, 256), NumTaps)
StepRadius  = PixelRadius / (NumTaps + 1)
AttenFactor = 2 / WorldRadius²
FallOff     = saturate(|V|² * AttenFactor)

【GTAO 弧积分】
AO = |ProjNormal|/4 * Σ_{h∈{hL,hR}} [ h*sinγ + cosγ − cos(2h−γ) ]
UE 5.6: sinγ = −2*cosAng（数学恒等式为 −cosAng）

【GTAO 空间滤波】
PlaneZ_i    = ThisZ + ZDiff.x*i + ZDiff.y*j
w_i         = 1 − saturate(|PlaneZ_i − Z_i| * 20000)
AO_s        = (Σ w_i*AO_i / Σ w_i) * (π/2)
FinalAO     = 1 − (1 − pow(|AO_s|, Power*0.5)) * Intensity

【Lagarde】
SpecOcclusion = saturate(pow(NoV + AO, Roughness²) − 1 + AO)

【AOMultiBounce】
a = 2.0404*C − 0.3324
b = −4.7951*C + 0.6417
c = 2.7552*C + 0.6903
AO_mb = max(AO, ((AO*a + b)*AO + c)*AO)
```

---

## 附录 D：本文的边界与未覆盖项

1. 除 §3.2 的正交深度范围与 Maho 的 `ZRangeScale`/面序关键行号外，本文**没有**对全部 UE 源文件逐行复核；其余行号来自两名侦察员的实读记录，按原文保留。若后续执行器发现行号漂移，以符号名为准重新定位。
2. 本文**没有**覆盖 Nanite 的完整页级光栅、Substrate 的 AO 分支、水体的 froxel 标页细节、Lumen 的完整多弹跳；这些只在映射表中标注“可简化/可延后”。
3. 本文**没有**给出 Maho 的具体 C++/GLSL 实现代码；§6 是映射与验收，不是源码补丁。任何源码修改必须另走实现流程。
4. `[S1]` 的“1734 m”已按数学恒等式校正为“地面阴影长度”，正确的光空间 Z 偏移约 294 m；这是本文与原始侦察记录的唯一实质性数值修正。
5. `[S2]` 的 `r.GTAO.Downsample` 帮助文本与默认值冲突，本文以默认值 0 为准；`r.GTAO.Upsample` 声明未用；`GTAO_THICKNESS_HEURISTIC` 宏在 `PostProcessAmbientOcclusion.usf` 中无引用。
6. 本文不含盘符绝对路径；UE 路径统一 `Engine/...`，Maho 路径统一 `<repo-root>/...`。

---

**文档结束**。本报告只写这一份蒸馏文档，未修改 Maho 任何源码，未修改 UE 目录任何文件。
