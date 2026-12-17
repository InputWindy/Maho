# 从局部光格和表面到逐灯照度

只读核实 UE 5.6.1，Build/Build.version 的 Changelist 为 44394996。以下 S 指 Engine/Shaders/Private，C 指 Engine/Source/Runtime/Engine/Private/Components。接续[光表与单位](RenderLightScene.md)、[光源剔除](RenderLightCulling.md)、[胜出表面](RenderWinnerSurface.md)。这里区分输入的方向和强度、到达表面的未遮挡照度、光源可见性、独立的间接项与材料响应。

## 两条可追溯的生产消费链

- S/ClusteredDeferredShadingPixelShader.usf:139–194、231–259、265–269 对像素逐个读取格内的局部灯，复核该点是否受影响和通道是否相交，取完整着色参数。按虚拟阴影图身份从另一套压缩序列中找可见性。两套列表的顺序不保证一致。路径分别把衰减、遮挡送入 Substrate 和 GetDynamicLighting 后累加。UE 对部分灯另有绘制通道，不能照搬循环的提前退出或超额截断。
- S/DeferredLightingCommon.ush:321–363、400–455、466–485 用相机平移后的世界坐标和世界法线，先乘范围和锥形权重，再取阴影。每灯的表面项乘自己的 SurfaceShadow 后才相加，透射有独立的权重。不能对所有灯相加的 RGB 施加某一灯的阴影。
- S/Lumen/LumenSceneDirectLighting.usf:31–40、65–108、132 的非随机路径逐卡片纹素读取世界位置和法线。无效或无灯时明确写零。每灯按表面位置求 GetIrradianceForLight，乘相应 ShadowMaskRay 的实际因子后累计并写 DirectLightingAtlas。S/Lumen/LumenSceneLighting.usf:493–506 在另一通道分别采样直接及间接图集，与反照率和自发光一起送入合成。可复用其材质前的照度算法与分项存储边界。Maho 的 A18 是逐屏幕胜出位置，未提供这些卡片和预曝光缓存。

## 颜色、单位和方向

C/LightComponent.cpp:1510–1525 取线性颜色乘计算后的强度，有温度输入时另乘色温项。C/PointLightComponent.cpp:199–228、C/SpotLightComponent.cpp:237–267 对逆平方模式区分烛光、流明、曝光值、亮度及历史无单位量。厘米坐标的烛光系数含 100²。方向光在 C/DirectionalLightComponent.cpp:401–415 使用指向光的单位向量，半径参数表达角度。C/SpotLightComponent.cpp:47–72 区分源半径、范围倒数和锥角，着色方向取发光轴的反向。

Maho 项目层路径相对 Projects/DefaultGame/Plugins/ProjectImporter。Private/ManifestParser.cpp:1243–1283 和 Public/ProjectImporter/RenderSceneIndexFields.h:105–121 保留浮点 RGB、原强度、单位及两个半径。该光记录没有额外颜色编码、色温、IES 或曝光字段。按 Private/WorldEnvironment.cpp:778 既有用法，把 RGB 当作线性系数使用，不能再次作 sRGB 解码或按最大分量重标定。颜色通道可独立变化。源色和解析后的强度只相乘一次。

Plugins/Rendering/GpuScene/Private/LightScene.cpp:49–97 已在发布时解析每灯标量并写字 32，有效性在字 0 的掩码 8。颜色在字 20–22，发光单位轴在 28–30。方向按 Lux 解释。米制点光流明除以 4π，聚光除以外半角 θ 对应的 4π sin²(θ/2)。烛光和项目无单位数值直接保留，EV 取 2 的 EV 次方。不要再乘厘米换算或 UE 旧模式的 16。无参考距离的局部 Lux、超出可表示范围的强度等未解析项要和合法零强度区分，并允许调查原记录。类型 3 按项目约定兼容点光，不应用矩形光背面裁剪。类型 4 天空及环境天空单独保留，不能作为直射方向。体积散射权重不乘表面照度。

## 未遮挡的单灯照度

S/DeferredLightingCommon.ush:538–580 的 GetIrradianceForLight 为材质前参考。对于单位表面法线 N，方向灯取 L 为负发光轴，照度为线性灯色乘方向照度再乘 saturate(dot(N,L))。局部灯以 P 为接收点、Q 为灯位，用同一原点下的世界空间向量 Q−P 求距离 d 和单位向量 L。灯色乘解析强度、范围窗、锥窗、距离衰减和受光余弦。不额外乘反照率、曝光、色调映射或 1/π。

1. S/DeferredLightingCommon.ush:251–291 的逆平方分支给出范围窗 saturate(1−(d/R)⁴)²，R 为影响半径。该窗口在边界已经归零，几何候选可包含相切项。桌面路径在后续面积积分处计一次距离衰减。移动特定分支已乘距离项，不能再叠用。
2. S/DynamicLightingCommon.ush:58–66 对聚光使用 saturate((cosφ−cosθ外)/(cosθ内−cosθ外))²。φ 为从源指向点的方向与发光轴所成角。UE 在代理层强制内外半角分开，原生允许相等，应按闭合硬锥判断。窄锥用轴向点积和横向叉积长度判断，避免两个余弦都舍入成一。软锥可用恒等式 cos x−cos y = 2 sin((y+x)/2) sin((y−x)/2) 或在前向半球用 (sin² y−sin² x)/(cos x+cos y) 等价求差。半角从原生度值换算，避免任意增宽。
3. S/DeferredLightingCommon.ush:309–318、438–444、569–572 和 S/CapsuleLightIntegrate.ush:14–35、51–73、111–123 对零长度胶囊给出的距离项是 1/(d²+B)。常规桌面路径设置 B 为 1 平方厘米，GetIrradianceForLight 显式改为零。项目 Public/ProjectImporter/ProjectImporterTypes.h:503–512 声明的是 B 为发光球半径平方，注释所引 UE 行号并不支持该说法。采用项目定义应明确记作本地约定。源半径为零是合法点源，不能填入默认灯具尺寸。d 为零时没有唯一的受光方向，必须显式识别，不能归一化零向量或引入任意方向。
4. S/CapsuleLightIntegrate.ush:58–73 和 S/CapsuleLight.ush:95–127 还使用发光球做地平处的余弦修正。设 F 为上述距离项，s = sqrt(saturate(源半径² × F))，n = dot(N,L)。有正角宽 s 且 n 小于 s 时，以 (s + max(n,−s))²/(4s) 代替 n，最终饱和到单位区间。开启的是 Hermite 近似，注释标明在 s 小于 0.8 时较准确。零角宽退化为通常的正半球余弦。此计算不含镜面 BRDF，与光源影响范围、阴影软硬度应分开核对。

## 接收域和验收边界

S/MaterialTemplate.ush:4197–4206、4548–4565 在相应双面法线分支使用观察面符号。具体符号含剔除、实例行列式和栅格正面信息。Maho 的镜像已经参与绕序修正，[表面输出](../RENDER_SURFACE_RESOLVE.md)仍是未按正背翻转的世界法线。胜出正面直接用，保留的背面取反一次。镜像位不再翻一次。缺法线、背景、合法零照度和无效光源需要可区分。

GpuScene/Private/Shaders 下 KLightViewGlsl 按有限视锥筛球，KLightTilesGlsl 按实际深度接收点归约块包围盒，KLightReadGlsl 的 lgReceiver 和 lgSupport 只在这个域内证明保守。改用 A18 三角面点时，尤其斜视、薄面、裁剪边缘，不能直接套用 A15 像素成员或无条件复用已筛选的块。应以实际接收点构造保守候选，或先证明点包含于候选覆盖域。超出块域时要回到完整的上级集合，超出视锥则连视图集合也不够。溢出重扫替代残缺前缀。相同灯的贡献只加一次。

检查时以真实 GPU 表面和部署光源做逐灯独立参考，核对源、消费者读到的分量与数值结果。分开改变强度、颜色、位置、方向、半径、角度、投影请求和实际遮挡。空集、仅天空、镜像背面、无效法线、光心重合、锥边、范围相切、超量与被视锥排除的小灯均须覆盖。未计算可见性只能报告未遮挡照度。后续真实遮挡的检验必须在逐灯乘入后仍能独立辨别未遮挡项和有遮挡项。
