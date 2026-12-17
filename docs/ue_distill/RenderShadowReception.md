# 阴影从投影几何到逐灯接收

只读核对 UE 5.6.1 CL 44394996。路径从 Engine/ 起算，R 表示 Source/Runtime/Renderer/Private/，S 表示 Shaders/Private/，V 表示 S/VirtualShadowMaps/。补充[光格](RenderLightCulling.md)、[光源单位](RenderLightScene.md)、[胜出表面](RenderWinnerSurface.md)与[图提交](RenderSubmission.md)。以下给出工业依据和接线边界，实测另记。

## 哪些几何能遮挡

- R/ShadowSetup.cpp:4853–4884、4949–4970 的 FGatherShadowPrimitivesPacket 对场景八叉树或连续实例段检查动态投影资格。视图相关的全场阴影以灯向为轴，先测投影圆柱和端盖，再测外挤的凸包。4972–5015 还按距离、细节和缓存类别筛选。相机外和被首层表面挡住的几何都有可能位于这段空间内。屏幕可见面列表不能界定完整的投影集合。
- 虚拟几何另行剔除。R/VirtualShadowMaps/VirtualShadowMapArray.cpp:3231–3267、3274–3324、3326–3363 的 RenderVirtualShadowMapsNanite 将 Shadows 流水线以 DepthOnly 接到物理页池，用阴影视图与场景实例查询压实绘制范围，设置阴影、流送和两遍遮挡标志，调用 DrawGeometry。上一帧 HZB 还要求匹配的页表。主相机的深度和任务没有这些语义。
- R/ShadowDepthRendering.cpp:1989–2002、2145–2146 的 SetupShadowCullMode 用材质双面或强制双面投影决定是否剔除。传统单遍点光还要反转剔除，VSM 没有这个额外反转。应由实际变换的镜像、投影约定、投影面的绕序和双面属性确定投影资格，接收面正背单独计算。
- 非虚拟几何见 S/ShadowDepthPixelShader.usf:66–94、105–121。先取角插值和材质并调用 GetMaterialClippingShadowDepth，VSM 目标再查物理页，用 InterlockedMax 写反向深度。S/MaterialTemplate.ush:3788–3791、4358–4367 的遮罩分支对原始掩码减阈值后执行 clip。小于零时丢弃，等于零保留。遮罩拒绝后，同一灯线更深的几何仍可投影。
- 动态缓存见 R/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:1709–1718、1836–1839、1860–1891、1993–2012。更新之前用旧数据收集删除和变换失效，更新后用新数据再收集新增和变换失效。删除的灯也会清除相应缓存。只更新新位置会在原位留下旧投影。几何驻留层、遮罩页或绑定发生变化时，复用有效性也要重判。

## 如何得到一个受光点对一盏灯的可见性

1. V/VirtualShadowMapProjection.usf:179–287、337–359、803–845 的 ProjectLight 在相机相对空间区分方向光和局部光，核范围、光锥、受光资格与表面有效性。在启用时应用法线偏移和短屏幕射线偏移，再走阴影图追踪或直接采样。屏幕射线只辅助处理起点，它不覆盖屏外遮挡。
2. V/VirtualShadowMapProjectionCommon.ush:335–359、378–442 的 SampleVirtualShadowMapDirectional 先按受光点选 clipmap 层，转换两个视图的平移差，再作正交投影。193–245 的 SampleVirtualShadowMapClipmap 从 mip 0 页取 LODOffset，回退到同一位置的较粗 clipmap 层，连深度基准一起转换。452–525 的 SampleVirtualShadowMapLocal 对聚光使用单投影，其它局部光选立方体面，除以 w 并核对接收者所需层，121–137 再从映射取得实际层与深度。
3. 同文件 266–297 以法线与受光点构造平面，变换至阴影 UV 空间，按采样点到纹素中心的偏移估算深度斜率误差。420–436、498–517 再结合射线起点偏移，修正后的遮挡深度严格大于受光点的反向深度时才遮挡。两种投影的偏移换算不同。引擎坐标单位和投影发生变化时须重核偏移，不能直接抄厘米常数。335–359 区分有效位、可见性与遮挡距离。有效可见性 0 为全挡、1 为全通。初始化也写 1，初始化时有效位为假，单独读到 1 无法证明采过阴影。
4. 另一条真实可见性路径见 S/RayTracing/RayTracingOcclusionRGS.usf:85–162、403–453、464–518、573–580、850–875。GenerateOcclusionRay 按灯型和发光体给出射线及起止距离，聚光先判锥体。应用起点偏移、范围与绕序规则后查询场景加速结构。命中更新距离，无阻挡累加可见样本，最终写逐像素掩码。S/RayTracing/RayTracingMaterialHitShaders.usf:837–880 在命中位置重建插值，遮罩为负就 IgnoreHit。最近候选被拒后要继续查询。此处是另一种求可见性的依据，不能据此推定本树已经启用硬件射线查询。

## 灯号、容量和合成顺序

V/VirtualShadowMapProjection.usf:817–856 在单遍路径按裁减后的灯格次序打包，超出掩码容量会报溢出。859–885 的单灯路径写独立阴影因子。S/ClusteredDeferredShadingPixelShader.usf:139–193 和 V/VirtualShadowMapMaskBitsCommon.ush:16–59 交叉说明，实际受光灯列表和参与投影的子列表可以有不同位置。消费时用 VirtualShadowMapId 搜索对应项后解包。超出编码范围还会实际采样那盏灯的阴影图。遗漏条目不可默认为可见。

S/DeferredLightPixelShaders.usf:130–148、362–383 取屏幕阴影或逐灯解包值，传入 GetDynamicLighting。S/DeferredLightingCommon.ush:99–148、232–248 处理静态、动态、物体和接触阴影，区分表面可见性与透射。336–363、396–397、454–455 先算距离、范围和光锥对光色的影响，取得本灯 SurfaceShadow，在本灯加入累积器时相乘。给定两个不同颜色的光源，只挡第一盏应保留第二盏完整贡献。对整幅直接光总和乘一次阴影会让第二盏也错误变暗。

## Maho 的接线与核验边界

- 相对 Plugins/Rendering/GpuScene/Public/GpuScene/，ILightScene.h:13–47 的 CastShadow 只表达投影请求。ILightGrid.h:27–64 的 ShadowHits 统计几何候选中请求投影的数量。ISurfaceResolve.h:29–40、56–60 的生产像素含相机相对三角面点、未按正背翻转的插值世界法线和有效标志。光格在深度反推点上建表，实际受光点可能不同。候选和阴影必须覆盖实际使用的受光点，包括块溢出和视锥边界。法线有效位、胜出正背与镜像位分别解释。
- 直接光阶段可以保留每灯累积前的未遮挡贡献，单独报告尚无阴影。后续按同图视图与像素、场景和驻留快照、光表会话与修订、槽及代次匹配本灯可见性。未请求、请求但无有效结果、有效全通、有效遮挡应能区分。生产着色路径必须消费实际可见性。若容量不足，须完整分批、重查或拒绝发布，诊断窗口不能限制实际工作量。
- 投影者应复用本树 Plugins/Rendering/GpuScene/Private/Shaders/KDepthCoverageGlsl.glsl:27–61、118–152 的段绑定、遮罩采样与绕序规则，投影空间的梯度和纹理反馈要按投影采样实际生成。分开核验同一个受光点、同一灯，固定相机胜出字和未遮挡光值，仅移动屏外投影者，检查原处解除和新处遮蔽。另测移灯、停用投影、遮罩孔洞与孔后第二层、镜像单双面、光源后方遮挡物、空场、重叠多灯、光槽复用和失败重试。独立参考应追到遮挡几何或采样深度、对应灯的可见性和累积前后数值。
