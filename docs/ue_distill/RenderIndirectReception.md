# 从天空辐亮度到表面间接照明

本机只读核对 UE 5.6.1 CL 44394996。以下 R 为 `Engine/Source/Runtime/Renderer/Private/`，S 为 `Engine/Shaders/Private/`。上游见[光表与单位](RenderLightScene.md)、[光源剔除](RenderLightCulling.md)、[胜出表面](RenderWinnerSurface.md)。

## 直接光与间接光的分工

R/DeferredShadingRenderer.cpp:2455–2456、2910、2959、2975–2986、3002–3010 分别处理实时天空捕获条件、漫反射间接光和遮蔽、逐灯直接照明、延后合成、反射与天光。光线追踪天光还有单独的互斥条件。提交顺序允许与异步计算交叠。不能仅靠直接光源表中的一行或屏幕投影掩码生成环境辐亮度。归属同一份天空能量的两条路径也不能叠加两遍。

## 实时捕获如何变成可读的球谐数据

1. S/ReflectionEnvironmentShaders.usf:188–211、412–434 从指定立方体取色，或在捕获后单独按开关和覆盖率换掉下半球。UE 的下半球以方向 Z 为负判定。天空颜色、地面颜色、捕获的纹理与影响范围各有作用。只有反射捕获位置和半径时缺少方向辐亮度。
2. R/ReflectionEnvironmentRealTimeCapture.cpp:144–176、1143–1176 将源立方体、采样器和输出缓冲视图传给 `FComputeSkyEnvMapDiffuseIrradianceCS`。单组 64 个方向，每个方向的积分权重是 4π/64，采样层级依面宽度选取。写后交回只读访问。移动端可另排读回，桌面消费无需等 CPU 取数。
3. S/MonteCarlo.ush:214 起的 `UniformSampleSphere` 与 S/ReflectionEnvironmentShaders.usf:745–768 的 `SampleSHRGB` 将球面分布的样点映射到源纹理方向。取 RGB，分别乘权与三频带实球谐基。基的符号和次序见 S/SHCommon.ush:232–249。每通道九个系数。S/ReflectionEnvironmentShaders.usf:796–832 以共享内存归约。移植到 Vulkan 时要对全部存在跨线程依赖的共享内存轮次做工作组同步，不能沿用末几轮依赖波内隐式同步的假设。
4. S/ReflectionEnvironmentShaders.usf:834–877 把卷积和基函数因子折到七个四分量向量中。第八个向量的平均信息见 879–890，单个平均值无法恢复方向变化。S/ReflectionEnvironmentShared.ush:84–103 的 `GetSkySHDiffuse` 用带常数项的法线、四个二次项和 x²−y² 重建三个颜色通道，截去球谐截断的负值。R/ReflectionEnvironment.cpp:623–668 给出另一条已有球谐输入时的同布局打包。

### 明确输出量纲

S/SHCommon.ush:291–314 的 `CalcDiffuseTransferSH3` 在指数 1 时，截余弦核的三个频带乘数为 π、2π/3、π/4。用此核与入射辐亮度的系数求积得到辐照度 E。上面七向量路径已把这组三项除以 π，得到的是 E/π。均匀环境辐亮度 L 的理论结果分别为 πL 和 L。若为材质前消费者保留 E，不应与 E/π 混加，也不能提前乘底色或曝光。

## 逐像素消费与局部反弹的区别

- S/SkyLightingDiffuseShared.ush:50–91、99–105、129–138 在 `SkyLightDiffuse` 内确定查询法线、可见性乘加项，按方向从预卷积数据查询，再乘视图天光色。叶片透射另查相反方向。材质漫反射、能量和预曝光是后续环节。S/SkyLightingShared.ush:66–69 和 S/ReflectionEnvironmentPixelShader.usf:136–143 另求间接照明标量用于反射混合。这个标量不能替代 RGB 入射光。
- S/Lumen/LumenScreenProbeTracing.usf:815–880 的探针射线根据场景命中、辐亮度缓存与天空照明得到追踪结果，写实际方向辐亮度。S/Lumen/LumenScreenProbeGather.usf:898–979 在表面方向上查询插值探针，独立处理背面。1360–1393 的漫反射输出已含单位反射率的朗伯因子，S/DiffuseIndirectComposite.usf:271–308、389–409 再由消费阶段取样。只有全局天空积分的实现可验证环境漫反射间接项，不能据此宣称已经验证局部几何反弹、多次反射、局部天光遮挡或 Lumen。

## Maho 可验证的输入和边界

项目路径相对 `Projects/DefaultGame/Plugins/ProjectImporter/`。Private/RenderAssetInputs.cpp:207–227、Public/ProjectImporter/RenderSceneIndexFields.h:87、138–140、165–177 和 ProjectImporterTypes.h:582–588、639–699 区分天空块是否存在、上半球色、下半球色、强度、物理大气参数和反射捕获描述。Private/WorldEnvironment.cpp:259–278 按线性辐亮度处理天空色乘强度及独立的地面色。缺失天空块时需识别来源，不能把结构的默认值误记成作者提供的环境。光表类型 4 与 worldFx 天空块是不同来源。MSI1 未给出 UE 实时捕获的立方体或 Lumen 探针纹理。Maho 的上轴为 +Y，见[世界空间约定](ME03_WORLD_SPACE.md)。

如果输入仅为两个分半球常值辐亮度 U 和 D，未遮挡时可用余弦加权半球积分独立复算。将可见半球正投影至单位圆盘，分界大圆投影的半椭圆面积带符号为 π(N·Up)/2，故 E = π[U(1 + N·Up) + D(1 − N·Up)]/2。这个解析参考仅适用于上述输入，不适用于任意环境贴图或方向遮挡。球谐投影若用有限方向采样，须另量化离散误差。

同一提交内独立导出来源修订、方向分布或其系数、接收法线和真实消费者读出的逐像素结果。分开改变天空和地面输入、直接灯、接收面方向与遮挡。核对正背、镜像、无效法线、空背景、缺源与合法零强度。直接光变化不应污染独立的天空源。局部反弹若依赖直接光，应另核命中位置、辐亮度来源、方向权和遮挡。按[提交与退役](RenderSubmission.md)核对应提交版本和在途寿命。只读计数、开关和签名无法核验数值。
