# 天光的辐亮度、漫反射积分与合成

本机只读核对 UE 5.6.1 CL 44394996，版本来自 `Engine/Build/Build.version`。下文 E、R、S 分别相对 `Engine/Source/Runtime/Engine/`、`Engine/Source/Runtime/Renderer/Private/`、`Engine/Shaders/Private/`。与[天空捕获与间接照明](RenderIndirectReception.md)合读。

## 捕获和强度是两份输入

- E/Classes/Components/SkyLightComponent.h:83–98、105–146 的 `ESkyLightSourceType` 区分远处场景和指定立方体。实时捕获可包含大气、云、具有天空材质的穹顶。下半球覆盖有独立开关和线性色，覆盖前的环境可能已含地面光。S/ReflectionEnvironmentShaders.usf:193–213、412–435 在旋转或重建方向后对负 Z 半球应用该颜色，覆盖率来自 alpha。
- E/Private/Components/SkyLightComponent.cpp:335–343、753–807、1143–1146 的捕获队列会考虑资产与着色器是否准备好。代理要求已处理纹理或启用实时捕获。组件的强度和色调单独生效。222–265、487–497 将颜色转换到线性空间并乘强度，`GetEffectiveLightColor` 另含全局倍率与指定立方体的颜色比例。间接照明强度和体积散射各有字段。R/SceneRendering.cpp:1880–1904 把有效色传给视图，缺源或关闭天光时使用黑色。不能脱离捕获分布把 UE 的颜色倍率解释成一盏给定照度的灯。
- R/ReflectionEnvironment.cpp:671–715 的 `UpdateSkyIrradianceGpuBuffer` 排除静态烘焙、禁用以及 GPU 实时捕获。新分配且无上传时清零。实时路径见 R/ReflectionEnvironmentRealTimeCapture.cpp:145–162、1143–1176、1422–1428，分帧状态机在工作立方体完成相应阶段后计算漫反射项。计算通道写完再让外部着色器读取。只在移动端分支另排读回。来源失效和未完成更新须与已发布的可读结果分开。

## 从方向辐亮度得到材质前照度

S/ReflectionEnvironmentShaders.usf:745–768、796–877 在球面取 8×8 个方向，每方向以 4π/64 的立体角权投影 RGB，归约三个频带，打包时合入漫反射卷积。S/SHCommon.ush:232–249、291–314 定义基和卷积。指数 1 的截余弦核对频带 0、1、2 乘 π、2π/3、π/4。打包路径的系数已除以 π。S/ReflectionEnvironmentShared.ush:84–103 的 `GetSkySHDiffuse` 查询七个向量，计算的是 E/π。均匀环境辐亮度 L 的材质前半球辐照度 E 等于 πL。真正标定的亮度以 cd/m² 表示时，对应积分才可解释为 lx。

### 两个半球分别为常值时的精确化简

设 U、D 是上下半球的线性 RGB 辐亮度，A 是固定单位上轴，N 是接收面朝外的单位法线。无局部遮蔽的入射分布可写成均值 (U+D)/2 与奇函数 (U−D) sign(A·ω)/2 之和。截余弦核 max(0,N·ω) 可拆成偶部 |N·ω|/2 和奇部 (N·ω)/2。奇偶交叉项在整球上积分为零。奇部只含一次项，故这种输入连三频带以外的项也不产生误差。利用整球上 ∫|N·ω|dω = 2π 和 ∫sign(A·ω)ω dω = 2πA，可直接化简上面的卷积。

```text
E(N) = π [ U (1 + N·A)/2 + D (1 − N·A)/2 ]
```

这等价于把 UE 的常量与一次频带准确投影后应用漫反射核，省去对已知分布的离散采样。另一种独立复核方法是将接收半球正投影到单位圆盘，按分界椭圆两侧的面积分别加权，见[间接照明](RenderIndirectReception.md)。上、下、侧向极值应分别为 πU、πD、π(U+D)/2。正反两面之和为 π(U+D)。高动态范围宜分别计算两个非负权再乘各自的辐亮度，避免以两个大值之差恢复微弱下半球。方向贴图、局部可见性和反弹改变了积分条件，不能套用这个化简。

## 天空遮蔽和逐灯阴影各有输入

1. R/IndirectLightRendering.cpp:1986–2009 把动态天光与是否计算天空遮蔽分开。只有相应开关、距离场、视图及投影条件成立时才生成弯曲法线纹理。S/ReflectionEnvironmentPixelShader.usf:563–597 从表面世界法线出发，根据变体上采样距离场遮蔽，读取屏幕遮蔽和云遮蔽。
2. S/SkyLightingDiffuseShared.ush:32–83 的 `GetSkyLightVisibilityData` 从弯曲法线长度提取可见性，结合方向修正查询法线和几何因子，应用对比度、指数及最小可见性控制，再与材质和屏幕遮蔽按模式组合。输出查询方向、乘数和附加色。该计算需要环境方向分布的可见性信息。单盏灯到接收点的遮挡位无法代表半球可见性。
3. 同文件 85–105、129–138 将预卷积天光乘视图天光色，应用天空可见性、材质漫反射、能量项和预曝光。叶片透射另查反向法线。S/ReflectionEnvironmentPixelShader.usf:592–605 将其送入光照累加器并另算反射。R/IndirectLightRendering.cpp:1885–1924 正常采用加法混合。R/DeferredShadingRenderer.cpp:2910、2959、2975–2986、3002–3010 分开排布间接光、直接光、延后合成与天光。多路径取同一能量时须防止重复计入。
4. 对照[直接光](../RENDER_DIRECT_LIGHTING.md)和[逐灯可见性](../RENDER_SHADOW_VISIBILITY.md)，材质前同量纲结果可按线性叠加分别保留未遮挡直接照度、逐灯遮挡后的直接照度、环境间接照度。合成只将后两者相加。无局部天空遮蔽输入时只验证未遮蔽环境项。不能把直接光可见性乘到环境项上，也不能据此声称已得到局部天空遮蔽、接触遮蔽、场景反弹或多跳全局光照。

## MSI1 的实际语义

以下 P 相对 `Projects/DefaultGame/Plugins/ProjectImporter/`，H 相对其 `Public/ProjectImporter/`。

| 环节 | 依据与约束 |
| --- | --- |
| 解析 | P/Private/ManifestParser.cpp:143–162、693、1344–1363 与 H/ProjectImporterTypes.h:582–588 读取 `worldFx.skyLight.color`、`lowerHemisphereColor`、`intensityScale`。子字段省略时按项目默认 (0.55,0.72,0.95)、(0.25,0.24,0.22)、1 解析。 |
| 存在性 | H/RenderAssetInputs.h:126 与 P/Private/RenderAssetInputs.cpp:27–38、135–161、218–227 复核原 JSON。`worldFx` 接受对象或只含一个对象的数组。无该块或无 `skyLight` 时 `bHasSkyLight` 为假。空天光对象为真。已给字段必须符合三分量数组或标量类型，数值有限且在 float 范围内。MSI1 只记录块级存在性，不能由默认值倒推某个子字段是否由作者填写。 |
| 修订 | H/RenderSceneIndexBuilder.h:10–19、RenderSceneIndexFields.h:70–94、138–140 将存在位及世界效果与灯表分列，RenderSceneIndexWire.h:1–3、57–61、121 的修订是完整索引字节的 SHA-256，写读均检查浮点有限。RenderSceneIndexValidation.h:26–48、159 要求色、强度非负。合法极大值的乘积、积分或合成仍可能溢出，需单独验证。 |
| 单位 | P/Private/WorldEnvironment.cpp:259–278 与 `Plugins/World/SceneMirror/Public/SceneMirror/ISceneMirror.h:178–187` 约定 U 为上色乘强度，D 为独立地面辐亮度。二者是项目线性 RGB，MSI1 没有额外的天空测光标定。强度零只消去 U。天光块缺失时不能将结构默认色当作有效天空。此处沿用项目契约，与 UE 给整幅捕获叠乘色调的路径有别。 |
| 方向与来源 | 世界上轴为 +Y，见[世界空间](ME03_WORLD_SPACE.md)。`environment.lights` 的天空类型、反射捕获的位置半径、大气地表反照率和 `worldFx.skyLight` 是不同字段。旧 `Plugins/Rendering/SceneRenderer/Private/SceneRendererInternal.h:145–158` 仅取上色亮度标量，无法保留上下半球方向和 RGB。 |

本轮只读核对原生包 `world_scene_manifest.json:1572–1585` 和三件部署 `Saved/RenderPipeline/a7/review/final-opened.json` 的 `scene.environment`。源字段齐全，MSI1 存在位为真，两个颜色及强度分别按单精度保留。场景修订覆盖这些输入，单独更改环境无需重新解释网格或纹理。

逐像素复核应沿用胜出表面的有效法线与朝向，避免对镜像或双面重复翻转。背景、无效法线、缺天光、有效黑色可产生相同数值，需结合覆盖和来源区分。分别改变上下半球、强度、法线、直接灯和投射者，按视图与提交代次核实分量及设备消费者的实际和。对失败提交、在途旧回执和跨场景复用另核修订，见[提交与退役](RenderSubmission.md)。
