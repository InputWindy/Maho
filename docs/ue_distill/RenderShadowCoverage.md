# 阴影候选的遮罩、导数与逐灯累加

只读核实 UE 5.6.1 CL 44394996。路径从 Engine/ 起算，R 为 Source/Runtime/Renderer/Private/，S 为 Shaders/Private/，T 为 S/RayTracing/。接续[阴影接收](RenderShadowReception.md)、[直接照度](RenderDirectLighting.md)、[纹理驻留](VirtualTextureGpu.md)和[表面重建](RenderSurfaceResolve.md)。下文区分 UE 的实际路径、可复用数学和本地额外要求。

## 一次命中能否遮光

- R/RayTracing/RayTracingShadows.cpp:35–55、443、551–574 的常规射线阴影默认开启材质绑定和双面几何。前者走视图材质管线与绑定表，关闭后使用默认不透明着色器。T/RayTracingOcclusionRGS.usf:437–464、468–517 先核受光面与距离，根据双面开关附加背面剔除。防自交短射线分支另行剔背，后段有自己的最小距离。允许遇到首个有效命中就停止。未通过遮罩的几何交点不算这个命中。
- T/RayTracingCommon.ush:1196–1255 的 TraceVisibilityRay 创建零载荷，设置阴影和忽略半透明标志，进入最小载荷路径。计算着色器走内联查询，其余路径通过阴影槽发射 TraceRay。T/RayTracingMaterialHitShaders.usf:792–833、837–880 的 MaterialAHS 在启用材质任意命中着色器时，遮罩分支不受忽略半透明标志影响。用命中距离和射线重建位置，读取命中三角的工厂插值与正背，着色后遮罩小于零就 IgnoreHit。透过孔洞仍需继续遍历，孔后可能还有另一个投射者。不能从这段代码推定所有内联查询也执行了 MaterialAHS。
- S/MaterialTemplate.ush:3778–3791、4358–4367 取原遮罩减裁剪阈值。以实际的负数判断和 clip 为准，相等通过。S/ShadowDepthPixelShader.usf:66–94、105–121 的光栅路径也先裁剪，VSM 物理页深度在裁剪后才更新。R/ShadowDepthRendering.cpp:1989–2003 的光栅剔除按材质双面或投影强制双面关闭剔除，传统单遍点光额外反转，VSM 不反转。S/MaterialTemplate.ush:4548–4565 在硬件射线命中分支不再乘变换行列式符号，因为命中朝向已包含镜像。
- 本地 Plugins/Rendering/GpuScene/Private/Shaders/ 下 KVertexFactoryGlsl.glsl:33–38、82–108，KDepthCoverageGlsl.glsl:27–74、118–142 已定义段数据和判断。按 GPAG 原角读取，实例镜像仅在映射到投影绕序时修正一次，UV 与权重须沿相同角序。判正背要写明是从灯看投射者还是从接收点向灯发射，二者方向相反。投射者的双面来自它自己的段，独立于接收点的双面翻转。半透明不作实体遮挡。遮罩使用段底色 Alpha 乘可用的 Albedo Alpha。没有贴图时只取前者，有贴图但无 UV 时遮罩不可用，不能在零坐标取样。畸形数据、失效映射与透明孔洞应分开报告。

## 候选命中点的纹理尺度

T/RayTracingCalcInterpolants.ush:36–70 取命中重心 (1−v−w,v,w)，逐原角读工厂并插值。72–89 在启用射线锥且工厂满足约束时，以 UV 双面积除以世界双面积，乘锥宽平方除以 2π，再除以射线与单位几何法线点积的平方，分母和所得面积有 2⁻²⁴ 的保护下界。S/Common.ush:271–287、304–309 将该面积乘纹理宽高，再取二进制对数的一半作显式层级。此法近似一个面积，不能恢复两根有向导数。T/RayTracingCalcInterpolants.ush:91–118 虽另算屏幕重心导数，任意命中调用的简化重载丢弃该输出。T/RayTracingMaterialHitShaders.usf:643–644、845 的最近命中传播射线锥，任意命中只取传入锥。上述 TraceVisibilityRay 的初始载荷没有设置非零锥宽。不能把这段代码当作完整阴影射线差分或 VT 反馈依据。

对确定性中心硬阴影，若以接收像素作为采样域，可采用标准射线微分法（Igehy, Tracing Ray Differentials, SIGGRAPH 1999，射线与切平面求交微分）。本地 KSurfaceResolveGlsl.glsl:74–101 已求得接收三角的世界位置两根导数，在批暂存中。需要在生产路径中使用它们或等价重建，检查窗口不能作为输入。

1. 方向光令命中点 H = P + tD，P 为接收点，D 为固定指向光的方向。局部点源用 H = P + t(Q−P)，Q 为灯，0 < t < 1。以任一像素轴的导数 dP，令 U 分别为 dP 和 (1−t)dP。若用单位方向和米制命中距离，局部式中的 t 应换成距离与灯距之比。
2. 固定投射三角平面法线 N，令 D 表示该射线方向。微分平面约束 N·dH = 0，得到 dH = U − D(N·U)/(N·D)。平行或退化面不构成孤立交点。把 dH 在投射三角的两条边上分解得到重心导数，直接复用求交线性系统即可。再用投射者的两条连续 UV 边线性组合得到 dUV。零 UV 面积并不意味着两个导数均为零。该式假定灯位固定、同一接收面和投射面局部可微，未积分面积光源、跨边界可见性或采样偏移的变化。
3. 两根导数与 UV 都处于尚未折叠寻址的空间，包含投射者的平铺系数。相机直接观察该面时的导数、接收者的 UV 导数和邻接像素的命中 UV 差都不能描述这里的采样。

## 反馈提交与可见性消费

S/VirtualTextureCommon.ush:132–152、259–286、520–539 的显式梯度重载以缩放过的导数先求虚拟层，再折叠 UV、查页、存请求。541–557 另有无反馈重载。29–83 显示存入局部参数和最终写反馈缓冲分属两步，后者按像素抽样并受容量限制。T/RayTracingMaterialHitShaders.usf:777–789 的最终提交限定相机射线。此处没有为阴影任意命中逐次提交 VT 页的证据。

本地 Plugins/Rendering/TextureGpu/Private/Shaders/KTextureSampleGlsl.glsl:72–122、160–222 已有更直接的机制。vtSample 传资源、代次、映射快照、层、UV 与两根导数。vtFilter 在沿祖先查找之前标记请求页，核实所有权后再标记真实命中页。三线性取两层时两层都计。阴影命中只要采样，就要在本图反馈压实前保留这两类访问，即使最终 Alpha 拒绝。没有请求的候选或提前结束后未遍历的面不能伪造访问。采样故障应阻止错误反馈驱动流送。

S/Lumen/LumenSceneDirectLighting.usf:31–40、79–108 在每个光项内部以本灯阴影因子乘照度，再累加。S/ClusteredDeferredShadingPixelShader.usf:144–194、268–269 与 S/VirtualShadowMaps/VirtualShadowMapMaskBitsCommon.ush:16–59 按投影身份查独立列表，超出编码容量时实际查询该灯。S/DeferredLightingCommon.ush:355–363、396–397、454–455 分开使用表面和透射可见性。核验应以独立颜色的多灯改变单一遮挡，保持未遮挡照度不变，验证消费后只有被挡灯的贡献消失。另核屏外遮罩的请求与命中、驱逐重载、孔后第二层、镜像单双面、灯后和相同槽位的新代次。未请求、请求成功且无遮挡、真实遮挡、计算失败四种情况应能分别辨识。
