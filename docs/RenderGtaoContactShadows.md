# 屏幕空间遮蔽：GTAO、弯曲法线与接触阴影

[GTAO/Bent Normal](ue_distill/RenderGtaoContactShadows_UE56_DISTILL.md) 和屏幕空间接触阴影是 GpuScene 内的两个独立机制，共用一次深度/表面发布。GTAO 产出每像素 `(BentNormal.xyz, AO)`，接触阴影产出每像素可见度 `ContactVisibility`。二者由 `IIndirectLighting::RecordWithOcclusion` 消费：天光使用弯曲法线和 AO，方向光的太阳项乘接触可见度，局部灯不变。机制与材质无关，也不触碰 VSM。服务升级为 `IGpuSceneV15`，深度 v2、表面/光表/光格/直接光/间接光 v1 沿用。

## 模块与图

- 接口：[IScreenSpaceOcclusion.h](../Plugins/Rendering/GpuScene/Public/GpuScene/IScreenSpaceOcclusion.h)。`IGpuSceneV15::CreateScreenSpaceOcclusion` 追加在所有既有工厂之后；`IIndirectLighting::RecordWithOcclusion` 追加在原 vtable 末尾，原 `Record` 签名不变。
- `FSceneViewBudget.ScreenSpaceOcclusion` 追加在预算末尾，既有聚合初始化不受影响。`EnableViews` 只在 `AnyEnabled()` 时创建每视图的 `IScreenSpaceOcclusion`。
- 关闭时零求值器、零分配、零 Pass，`FRDGPlan` 不变；`Record` 与原图完全一致。
- 开启时 `ScreenSpaceOcclusionPlan` 贡献 `2+额外` 个缓冲与 Pass（报告与回读为底，GTAO、GTAO 降噪、接触阴影各一）。间接光的图预算保持 `{4,0,4}`。
- `FScreenSpaceOcclusionFrame` 保存报告、可选的 AO 与接触缓冲、快照和回读票据；`FRenderScenePipeline` 重录时校验深度、表面、光表、光格发布与相机，完成后消费并核对 `!Fault`、视图/尺寸/快照和计数。

## Pass 契约

所有计算着色器为 `#version 450`，每组 64 线程，读写行主序。存储缓冲从绑定 12 起连续编号。

| Pass | 绑定 | 输入与输出 |
| --- | --- | --- |
| `GpuScene.Occlusion.GtaoIntegrate` | 12 深度、13 最远 HZB、14 表面、15 报告、16 AO 原始 | 反 Z 重建、双侧地平线、Jimenez/UE 内积分、解析弯曲法线；`SpatialDenoise` 时只写 AO 原始，否则直接淡出/幂/强度 |
| `GpuScene.Occlusion.GtaoDenoise` | 12 深度、13 表面、14 AO 原始、15 报告、16 AO 最终 | 3×3/5×5 深度平面+法线双边滤波联合过滤 AO 与弯曲法线，再归一化、淡出、幂与强度 |
| `GpuScene.Occlusion.ContactShadow` | 12 深度、13 光表、14 表面、15 报告、16 接触、17 光格 | 沿方向光做反 Z 线性 NDC 步进，跳过自身像素与起始深度，近裁剪面截断，法线偏移、掠射淡出与多灯取最小 |
| `GpuScene.Indirect.EvaluateOcclusion` | 12 表面、13 表面报告、14 报告、15 照度、16 AO | 按权重把弯曲法线混入表面法线，天光半球积分后乘 AO |
| `GpuScene.Indirect.ComposeOcclusion` | 12 照度、13 受影像素、14 受影报告、15 报告、16 合成、17 方向/局部项、18 接触 | `direct = sun * ContactVisibility + local`，局部灯不受方向光接触阴影影响 |

- 报告 32 字：0–3 版本/视图/宽高，4–11 三对快照与灯修订，12 故障位，13–18 覆盖、有效法线、AO/接触求值与遮蔽计数，19–31 保留零。
- GTAO 输出 4 字：单位弯曲法线 xyz 与 AO。接触阴影输出 1 字：`[0,1]` 可见度。天空/背景/无效法线输出 `(0,0,0,1)` 与 `1.0`。
- `SpatialDenoise` 有效时（默认 `FilterRadius=2`）最终 AO 由 `GtaoDenoise` 写入，否则由 `GtaoIntegrate` 写入。`FScreenSpaceOcclusionFrame::AoPixels` 总是指向最终结果。
- 任何输入长度、头部、计数或非有限值异常都置故障并拒绝该帧；不发布部分结果。

## 公式出处

- 地平线搜索、内积分、IGN/旋转表与淡出：[UE 5.6.1 `PostProcessAmbientOcclusion.usf`](ue_distill/RenderGtaoContactShadows_UE56_DISTILL.md) 697–922 与 799–836，Jimenez 2016 GTAO。
- 空间双边滤波：[`PostProcessAmbientOcclusion.usf`] 1471–1576 的深度平面与法线权重，移除了该实现的线程组与固定降采样缺陷：每个邻域都是全分辨率样本，平面由同一深度发布拟合。
- 接触阴影：[`ScreenSpaceShadowRayCast.ush`] 9–65 与 `ScreenSpaceShadows.usf` 92–152。仅处理 `LG_DIRECTIONAL` 中既投射阴影又有已解析强度的灯。
- 相机与反 Z 约定与 `DepthRaster`/`ViewCulling` 一致：`d = DepthB / (depth + DepthA)`，基向量为 `(Right, Up, Forward)`，屏幕 Y 与视图 Y 的换向在步进方向和切片法线中显式处理。
- 天光半球照度与合成沿用现有 `RenderSkyIrradiance` 契约（`SkyLightingDiffuseShared.ush` 与 `IndirectLightRendering.cpp`）。
- 所有屏幕空间采样、IGN 与双边邻域均使用二维像素坐标 `(pixel % Width, pixel / Width)`。

## 配置与约束

`FSceneViewBudget.ScreenSpaceOcclusion` 含 `Gtao` 与 `ContactShadows`：

- GTAO：`NumDirections` 1–16，`NumSteps` 1–32，`FilterRadius` 1–2，`WorldRadius > 0`，`Thickness ∈ [0,1)`，`Power > 0`，`Intensity ∈ [0,2]`，`FadeDistance/FadeRadius > 0`，`BentNormalWeight ∈ [0,1]`，`MaxPixelRadius ∈ [4,512]`。要求 `MaxPixels` 与 `SurfaceResolve`。
- 接触阴影：`NumSteps` 1–32，`RayLength > 0`，`CompareToleranceScale > 0`，`SurfaceBias ≥ 0`，`Intensity ∈ [0,1]`，`FadeDistance > 0`，`NormalGrazingFade ∈ [0,0.5]`。要求 `MaxPixels`、`SurfaceResolve`、`LightSlots`、`DirectLighting`、`ShadowVisibility`。
- 所有浮点参数在进入任何求值器前校验有限性与范围；非法值拒绝整份配置，不留下挂起求值器或回读票据。
- 接触阴影只读取直接光的方向/局部项，所以需要 `ShadowVisibility` 生成 `ShadowTerms`；不改变 VSM 或直接光的任何发布。

## 测试

真机 Vulkan CTest，`Tests/Private/ScreenSpaceOcclusionTests.cpp`，在 `Tests/CMakeLists.txt` 注册 5 项。每次结束由 `Stop(Context)` 检查等待/上传/读回计数、0 校验错误/警告与 0 资源泄漏。

| 用例 | 验证 |
| --- | --- |
| `ScreenSpaceOcclusion.GtaoOpenPlaneAndCorner` | 开放平面 AO ≥ 0.95、弯曲法线与法线点积 ≥ 0.98（视图边界无屏幕外数据，只判内部）；背景像素 `AO=1`、`BentNormal=0`；地板+垂直墙的角像素 AO 明显更低（<0.85 且低于开放平面 0.15）、弯曲法线单位长度并向 +Y 开口偏转；`SpatialDenoise` 开关两种模式均成立，远处地板保持开放值 |
| `ScreenSpaceOcclusion.ContactShadowOccluderAndOpen` | 开放平面可见度恒为 1；贴地小遮挡片在斜向方向光下形成 <0.25 的接触影区且影区外保持 1；天空像素 1；朝相机光线触发近裁剪面截断与掠射角，均无 NaN/Inf/故障 |
| `ScreenSpaceOcclusion.DisabledEquivalence` | 原 `Record`、`RecordWithOcclusion(…, nullptr, …)`、传入关闭机制帧三条路径的 `Irradiance` 与 `Pixels` 逐字完全相同 |
| `ScreenSpaceOcclusion.IndirectAndContactCompose` | 上红下蓝半球下，角/缝像素天光照度与 `AO × 弯曲法线半球积分` 公式一致且与平面法线结果不同；方向光太阳项按接触可见度衰减、局部灯项不被衰减，合成逐通道核对 |
| `ScreenSpaceOcclusion.ValidationAndSubmission` | 非法参数矩阵、新增/修改/篡改深度、表面、灯表、光格发布均被设备干净拒绝，随后有效帧恢复生产；关闭再初始化校验容量边界 |
