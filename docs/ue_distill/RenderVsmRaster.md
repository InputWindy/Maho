# VSM 灯视角虚拟几何剔除与深度光栅

只读核对 UE 5.6.1 CL 44394996。下文相对 Engine/，R 表示 Source/Runtime/Renderer/Private/，S 表示 Shaders/Private/，N 表示 S/Nanite/。另见[投射者](RenderShadowCasters.md)、[覆盖与反馈](RenderShadowCoverage.md)、[光栅深度](RenderRasterDepthAgreement.md)。

## 独立投影视图与页窗口

- R/VirtualShadowMaps/VirtualShadowMapArray.cpp:3231–3267、3298–3359 的 RenderVirtualShadowMapsNanite 在 Shadows 流水线以 DepthOnly 指向物理页池。传入阴影视图、场景实例查询、流送与遮挡选项。上一轮 HZB 需匹配相应页表历史。主相机剔除后的可见簇、主相机 HZB 和相机远面不能限定完整的方向光投射集。
- N/NaniteCullingCommon.ush:424–444、467–500 对投影包围盒检查 OverlapsAnyValidPage，取得阴影视图的页矩形。N/NaniteClusterCulling.usf:748–777、791–853 结合细节误差、流送叶、页标志与静态缓存规则，按矩形逐窗口检查映射。每个窗口裁到本层可写页的外接范围，空窗不发射。只读的粗级映射不具有本层写权限。未请求的洞可能在窗口内部。
- N/NaniteRasterizer.usf:214–250、428–431、661–695 和 N/NaniteRasterizationCommon.ush:614–659 说明单页直接平移，跨页可以缓存地址表并在像素阶段做最终翻译。只处理物理页有效的像素。原始投影坐标决定覆盖和梯度，虚拟页边界只裁剪写入域，不能分别按物理页重新取整顶点。

## 覆盖、遮罩与反向深度

- N/NaniteRasterizer.ush:31–129 用亚像素定点网格、半边方程、像素中心、裁剪矩形和左上规则计算覆盖。绕序决定背面，禁用剔除时反向边使双面共用内点测试。归一化必须先于填充规则的偏置。这里每轴至多 64 个像素依赖前置软硬件分流，不能用这一上限裁掉本地大面。Maho 的 KDepthGridGlsl.glsl:5–39 中 32 位行列式依赖边长上界，大跨度须证明数值范围或拓宽精度。
- N/NaniteRasterizationCommon.ush:54–94、331–358、583–605 先算重心和导数，逐片元求覆盖，通过后才进入深度写入。正交投影的 w 为常数，两个导数是三条对边法向分量除以面积再换成每纹素尺度。沿原角顺序插值 UV，按展开坐标求导。遮罩按 GetMaterialMask 大于等于零保留。投影不施加材质像素深度偏移。N/NaniteWritePixel.ush:79–95 用非负反向深度的位表示作无符号原子最大。S/ShadowDepthPixelShader.usf:66–94、105–121 的非 Nanite 路径也先裁剪再写页。
- 本地 KVertexFactoryGlsl.glsl:47–109 可解原面、段绑定、角 UV 和遮罩判定。正面从灯看，实例镜像只修正一次。透明混合不参与实体投影。透明孔不写深度，后层仍能遮挡。TextureGpu/Private/Shaders/KTextureSampleGlsl.glsl:72–121、162–216 先记录目标页，沿祖先查找并核权后再记录命中页。遮罩拒绝也要保留实际采样的反馈，双层过滤分别计数。投影视图的纹素偏导独立于接收像素的射线微分。

## 本地切面与验证

KViewTreeGlsl.glsl 的 vcVisit 和 vcRefine 为允许投射的实例保留屏外需求及实际展开位，主相机任务只包含候选分片。KShadowTraceGlsl.glsl:110–185 展示已发布切面的访问边界。实例先验槽和代次，分片有所属组时须已展开，簇被更细组替换后不再绘制。页安装、目录、槽和纹理映射都绑定本图。可从场景投射集合遍历 GPAG 的节点盒并按灯空间页域过滤，压实簇后按页窗口处理，不能对每个物理页重复枚举全场。投影名单与每页工作量均应有容量和溢出凭证。

独立检查应覆盖单面正反、镜像双面、共享边、退化、近远端、灯空间大面跨非相邻物理页、屏外投射、遮罩孔后层、纹理驱逐及重载。对照完整切面投影，区分投射簇、覆盖纹素、通过遮罩的深度写入、真实纹理访问。几何或页表错误应单独报告，不能作为无遮挡处理。
