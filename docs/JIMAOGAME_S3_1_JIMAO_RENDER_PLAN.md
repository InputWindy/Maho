# Maho — 阶段③ S3.1 执行计划（`Projects/JimaoGame/Plugins/JimaoRender` 《几猫》次世代 PBR / 天空 IBL / PCSS 阴影 / 湿滑雨地面 / 海面降雨 / 武器红点 / 软粒子 / 体积光 Bloom+AgX 后处理 / 矢量 HUD 渲染特性链）

> **执行器**：`deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。  
> **仓库根目录**：`<repo-root>`（**严禁碰遗留未跟踪旧子目录 `Maho\`**！）。  
> **参考源码**：`几猫国产3A大作_V1.html（原型单文件）`（4206–4744 行天空/PCSS/体积光/SSAO/Bloom/AgX+ACES/FXAA；5318–5453 行雨湿 PBR；5475–5825 行湿滑地面/海面/降雨；5826–6060 行软粒子/视差全息红点/枪口焰/枪械微细节）。  
> **目标**：在 **`Projects/JimaoGame/`** 下建立《几猫》独立游戏项目，第一步落地 **`JimaoRender.dll`**——一套专门为《几猫》雨夜港区 3A FPS 打造的、完全构建在 Maho 纯引擎底座（`RHI` / `Render` / `PCGGeom` / `PCGMaterial` / `PCGTex2D`）之上的端到端渲染管线插件！

---

## 0. 架构红线（绝不可违背）

1. **绝不修改 `Engine/Core/`、`Engine/Runtime/` 与 `Plugins/` 下已验收的纯机制引擎代码**（除必要 bugfix 外零改动）。
2. **独立项目隔离**：
   - 在根 `CMakeLists.txt` 中追加 `add_subdirectory(Projects/JimaoGame)`（位于 `Projects/DefaultGame` 之后，与 `DefaultGame` 完全解耦互不依赖）。
   - `Projects/JimaoGame/CMakeLists.txt` → `add_subdirectory(Plugins)`
   - `Projects/JimaoGame/Plugins/CMakeLists.txt` → `add_subdirectory(JimaoRender)`
   - `JimaoRender.dll` 只链接纯头文件接口：`INTERFACE_DEPS Render.Interfaces RHI.Interfaces Math PCGGeom.Interfaces PCGMaterial.Interfaces PCGTex2D.Interfaces`，`PRIVATE_DEPS Log.Interfaces`（`dumpbin /DEPENDENTS JimaoRender.dll` 仅允许 `MahoCore.dll + CRT + KERNEL32.dll`！）。
3. **Desktop 1.3 + Mobile 1.1 双档 0 Validation Error / 0 Validation Warning**！
   - 严守 Set 0 固定 binding 布局：
     - `UniformBuffer`：`binding 0..3`
     - `SampledTexture`：`binding 4..11`（8 槽，足够同时绑定 Albedo/ORM/Normal/ShadowMap/EnvMap/Mask/Marks/Detail 等！）
     - `StorageBuffer`：`binding 12..15`（用于骨骼蒙皮矩阵表与粒子实例数据）
     - `StorageImage`：`binding 16..19`（用于 Compute 后处理/环境图烘焙）
   - 严守 PushConstant ≤ 128 字节（Mobile 1.1 硬件保证下限）。
   - 严守 `ERHIFormat` 合法性：HDR 渲染目标用 `ERHIFormat::R16G16B16A16_SFloat`，最终 LDR 输出（供 Present 和 `ReadbackTexture` PNG 截屏）用 `ERHIFormat::R8G8B8A8_UNorm`（带 `ColorAttachment | Sampled | TransferSrc`）。
4. **类型命名**：所有分类枚举与字段用 **`Type`**，禁用 `Kind`。
5. **全 5 构建矩阵（`runtime` Debug/Release/Shipping + `editor` Debug/Release）0 Error / 0 Warning**。

---

## 1. `Projects/JimaoGame/Plugins/JimaoRender` 完整契约

### 1.1 `Public/JimaoRender/IJimaoRender.h`（纯值 ABI，供 S3.2 `JimaoWorld` 与 S3.3 `Jimao3A.exe` 调用）

定义《几猫》渲染侧的完整输入场景快照与控制接口：

1. **渲染目标名称常量**：
   - `KJimaoRTHdrColor = "JimaoHdrColor"`（`R16G16B16A16_SFloat`）
   - `KJimaoRTDepth    = "JimaoDepth"`（`D32_SFloat`，带 `DepthStencilAttachment | Sampled`）
   - `KJimaoRTShadow   = "JimaoShadowMap"`（`D32_SFloat`，2048×2048，带 `DepthStencilAttachment | Sampled`）
   - `KJimaoRTLdrOut   = "JimaoLdrOut"`（`R8G8B8A8_UNorm`，带 `ColorAttachment | Sampled | TransferSrc`，作为 RDG PresentSource，同时也支持直接 `IRHI::ReadbackTexture` 抓帧验收！）

2. **材质与网格句柄**：
   - `std::uint32_t UploadPCGMesh(const FPCGMeshData& Mesh, std::string_view DebugName)`（支持 6 流：Position loc0 / Normal loc1 / UV0 loc2 / Tangent loc3 / Color loc5，缺失 Color 自动补白色流，若有 Skinning 则额外传 BoneIndices loc6 / BoneWeights loc7！底层调用 `IRenderService::UploadMeshGeometry`）
   - `bool DestroyPCGMesh(std::uint32_t MeshId)`
   - `std::uint32_t RegisterMaterialPreset(std::string_view PCGPresetName, float UvScaleX = 1.0f, float UvScaleY = 1.0f, bool bTriplanar = false, bool bInterior = false)`（从 `PCGMaterial` 获取/烘焙对应三联纹理与物理参数，返回一个轻量 `uint32_t MaterialId`）
   - `std::uint32_t RegisterEmissiveMaterial(const FVec3& EmissiveRgb, float Intensity)`（用于港区灯塔、中继核心灯、敌兵能量眼、警告灯）
   - `std::uint32_t RegisterSignMaterial(const FPCGImage2D& Image, float Roughness = 0.65f, bool bDoubleSided = false)`（用于工业标牌、枪械铭文、贴花）

3. **每帧渲染场景提交结构体 `FJimaoFrameScene`**（纯值，每帧由 `JimaoWorld` 填充并通过 `SubmitFrameScene(const FJimaoFrameScene&)` 提交）：
   - **相机**：`FMat4 ViewMatrix`、`FVec3 CameraPos`、`FVec3 CameraForward`、`FVec3 CameraRight`、`FVec3 CameraUp`、`float FovYRadians`、`float NearZ = 0.08f`、`float FarZ = 900.0f`
   - **环境与特效参数**：
     - `float TimeSeconds = 0.0f`、`float RainLevel = 0.65f`、`float Wetness = 1.0f`、`float LightningFlash = 0.0f`
     - `FVec3 SunDir`（默认归一化 `{-0.68f, 0.145f, -0.718f}`，对应《几猫》黎明 05:42 低角度火烧云晨光）、`FVec3 SunColor{ 1.0f, 0.66f, 0.36f }`
     - `float Exposure = 1.0f`、`float DamageVignette = 0.0f`、`float LowHealth = 0.0f`、`float AdsFactor = 0.0f`、`float MuzzleFlashIntensity = 0.0f`、`FVec3 MuzzleWorldPos{}`、`float ScreenFade = 0.0f`
     - `std::array<FVec3, 4> InteriorBoxMin` / `InteriorBoxMax`、`std::uint32_t InteriorBoxCount = 0`（用于厂房内压暗天空环境光、加浓体积光尘埃、遮挡室外雨丝！）
   - **静态/动态 PBR 网格实例**：
     - `struct FJimaoDrawItem { std::uint32_t MeshId; std::uint32_t MaterialId; FMat4 Model; FVec4 ColorTint{1,1,1,1}; bool bCastShadow = true; bool bAlphaBlend = false; };`
   - **骨骼蒙皮敌兵实例**：
     - `struct FJimaoSkinnedDrawItem { std::uint32_t MeshId; std::uint32_t MaterialId; FMat4 Model; FVec4 ColorTint{1,1,1,1}; std::uint32_t BoneMatrixOffset = 0; std::uint32_t BoneCount = 0; bool bCastShadow = true; };`
     - `std::vector<FMat4> SkinMatrices;`（整帧骨骼矩阵打包上传到每 Slot SSBO `binding = 12`！）
   - **第一人称 ViewModel（PAC-9 武器与战术手套，独立深度范围 `[0, 0.05]` 或先清深度防止穿墙）**：
     - `std::vector<FJimaoDrawItem> ViewModelItems;`
     - `bool bShowHolosight = false;`、`FMat4 HolosightModel;`（视差全息红点镜面片，精确移植《几猫》5940–5985 行双色镀膜+无穷远视差红点 Shader！）
     - `bool bShowMuzzleFlash = false;`、`FMat4 MuzzleFlashModel;`、`float MuzzleFlashSeed = 0.0f;`（移植《几猫》5985–6016 行交叉星芒枪口焰 Shader！）
   - **粒子 / 曳光弹 / 弹孔**：
     - `enum class EJimaoParticleType : std::uint8_t { SmokeLit = 0, FireEmissive = 1, AdditiveSpark = 2, TracerBeam = 3, Decal = 4 };`
     - `struct FJimaoParticle { FVec3 Pos; float Size; FVec3 AxisOrNormal; float RollRad; FVec4 ColorHdr; float AtlasFrame; EJimaoParticleType Type; float Age01; float Extra; };`
     - `std::vector<FJimaoParticle> Particles;`（批量上传至粒子 SSBO，顶点着色器零顶点缓冲自动展开 6 顶点 Billboard / 速度拉伸 / 表面贴花！）
   - **2D 矢量 HUD 指令列表**（轻量、高帧率、零外部字体依赖，直接用 2D 屏幕空间矩形/线段/圆弧 + 5×7 矢量文字渲染）：
     - `enum class EJimaoHudPrimitiveType : std::uint8_t { FilledRect = 0, Line = 1, RingArc = 2, Text = 3 };`
     - `struct FJimaoHudPrimitive { EJimaoHudPrimitiveType Type; FVec4 RectOrEndpoints; FVec4 Color; float Thickness; float StartAngleRad; float EndAngleRad; float Scale; std::string Text; };`
     - `std::vector<FJimaoHudPrimitive> HudPrimitives;`

4. **服务接口 `IJimaoRenderService`**（`GetJimaoRender()`）：
   - `bool Initialize(std::uint32_t ShadowMapSize = 2048, std::uint32_t MaterialBakeRes = 512)`
   - `void Shutdown()`
   - `bool IsInitialized() const noexcept`
   - 上述 `UploadPCGMesh` / `DestroyPCGMesh` / `RegisterMaterialPreset` / `RegisterEmissiveMaterial` / `RegisterSignMaterial` / `SubmitFrameScene`
   - `bool ConfigureGroundTextures(const FPCGImage2D& Mask, const FPCGImage2D& Marks, const FPCGGroundDetailPair& DetailPair)`（上传港区地面水洼/标线/细节图）
   - `bool CaptureLdrFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8)`（读回最终 LDR 画面，便于自动化测试验证渲染绝非全黑/纯色，并可导出 PNG 肉眼验收！）

---

## 2. 渲染 Pass 拓扑（严格挂在 Maho 扁平 RDG 4 阶段，全自动 Barrier）

1. **`Setup` 阶段 (`Jimao.SetupPass`)**：
   - 创建/同步尺寸的具名持久 RT：`JimaoHdrColor`（HDR 16F）、`JimaoDepth`（D32F + Sampled）、`JimaoShadowMap`（2048² D32F + Sampled）、`JimaoLdrOut`（RGBA8_UNorm + TransferSrc）。
   - 首次运行时用 Compute Shader 烘一张 `256×128` Octahedral/Equirectangular **程序化天空 IBL 环境图**（直接复用《几猫》4206 行云海天空公式，实时随 `SunDir` 照亮全场景 PBR 金属与水洼反射！）。
   - 清空 `JimaoHdrColor` / `JimaoDepth` / `JimaoShadowMap`。
   - 将当前帧 Uniform（相机/太阳/雨湿/阴影矩阵）和 `SkinMatrices` / `Particles` 上传到对应 Slot 的 `CpuToGpu` 缓冲。

2. **`Scene3D` 阶段（6 个清晰 Pass，全部可由 RDG 并行录制 & 自动排序）**：
   - **`Jimao.ShadowPass`**（Depth-Only Pipeline + `bDepthBias = true`）：将 `bCastShadow` 的静态物体与蒙皮敌兵渲染进 `JimaoShadowMap`。
   - **`Jimao.OpaquePass`**（HDR + Depth）：
     - 静态/动态 PBR 物体（采样 PCGMaterial 三联图 + `LinearRepeatAniso` + **16-tap Vogel Disk PCSS 软阴影** + **天空 IBL 镜面/漫反射** + **世界空间雨湿变暗/粗糙度降低/侧面水痕** + 顶点色风化 + 自发光）；
     - 蒙皮敌兵 Pass（读取 `binding = 12` SSBO 骨骼矩阵）；
     - **湿滑雨夜港区地面 Pass**（移植《几猫》5475–5653 行：4-tap B-Spline 双三次滤波水洼 Mask、6m 伸缩缝、油漆碎边标线、3 层程序化雨滴涟漪 `gRipple`、积水镜面环境反射与菲涅尔掠射光泽！）；
     - **Gerstner 海面 Pass**（移植《几猫》5662–5728 行：多波叠加顶点位移、岸线泡沫 SDF、猫爪风纹与太阳碎金高光）。
   - **`Jimao.SkyPass`**（`DepthCompareOp::LessOrEqual`, `bDepthWrite = false`）：
     - 全屏三角形直接绘制《几猫》4206–4294 行 **黎明火烧云程序化天空盒**（大气散射、领域扭曲 fbm 云层、云底自阴影、火烧云裂隙、太阳圆盘、偶发云间闪电）。
   - **`Jimao.VfxWeatherPass`**（读 `JimaoDepth`，无深度写）：
     - GPU Instanced **斜飞雨丝（4096 实例）+ 地面水花（512 实例）**（支持室内包围盒裁雨！）；
     - **深度软融合烟雾/火焰粒子**（`PremultipliedAlpha`）与 **加法火花/曳光弹**（`Additive`）；
     - **弹孔贴花**（带 `bDepthBias`）。
   - **`Jimao.ViewModelPass`**（清除局部深度或 `MinDepth=0.0, MaxDepth=0.05` 独立深度范围，永不穿墙）：
     - 绘制 PAC-9 第一人称步枪与战术手套（带对象空间微细节凹凸与枪身水滴）；
     - 绘制 **真·无穷远视差全息红点镜**（双色镀膜菲涅尔反射 + 视差准星）；
     - 绘制 **程序化交叉星芒枪口焰**（`Additive`）。

3. **`PostProcess` 阶段 (`Jimao.PostProcessPass`)**：
   - 使用 RDG Transient 纹理 + Compute/全屏 Pass 实现精简高效、电影级的完整后处理链：
     1. **半分辨率 SSAO + Ray-Marched 阴影体积光（丁达尔光束，厂房室内加浓灰尘）**（在 1/2 分辨率输出到 Transient 纹理）；
     2. **4 级 Karis Average 降采样 + 升采样 Bloom**（Transient 纹理链）；
     3. **最终合成 ToneMapping Pass**（读 `JimaoHdrColor` + `SSAO/Vol` + `Bloom` → 写 `JimaoLdrOut`）：
        - 合成 SSAO + 体积光 + 能量守恒 Bloom + 程序化太阳眩光（Lens Flare）+ 径向色散（受伤加重）；
        - **ACES / AgX 混合电影色调映射**（精确移植《几猫》4615–4689 行矩阵与多项式）+ 青橙冷暖分离调色 + 暗角 + 受击红边脉冲 + 低血量去饱和 + 胶片颗粒 + 蓝噪防色带抖动 + FXAA 抗锯齿！
   - 调用 `RDG.SetPresentSource(LdrOut)`。

4. **`UI` 阶段 (`Jimao.HudPass`)**：
   - 在 `JimaoLdrOut` 上直接绘制 `HudPrimitives`（AlphaBlend，零深度测试）：动态十字准星、命中反馈 X、顶部方位罗盘、任务目标/中继进度条、弹药与血量数字、受击方向红弧、无线电字幕、暂停/标题/结算界面卡片与按钮。

---

## 3. 端到端真机验证（在 `Projects/JimaoGame/` 新增轻量展示测试可执行文件 `JimaoRenderTest.exe` 或集成进验证）

在 `Projects/JimaoGame/Tests/JimaoRenderShowcase/`（或 `Samples/JimaoRenderTest`）建立一个极简渲染展示测试可执行文件（`maho_attach_global_new`），用于验证 S3.1 完整管线：
1. 安装 `Paths/Name/Config/Log/Platform/RHI/Render/PCGGeom/PCGMaterial/PCGTex2D/JimaoRender`；
2. 用 `PCGGeom` 构造集装箱、倒角箱、旋转柱体、带孔金属板，用 `PCGMaterial` 烘焙 `asphalt`、`paint_red`、`paint_yellow`、`steel_galv`、`gunmetal`、`hazard_stripes`，用 `PCGTex2D` 生成地表水洼与标线；
3. 在 **Desktop 1.3** 与 **Mobile 1.1** 双档（Headless + 窗口）各渲染 10 帧，提交真实太阳/雨夜/湿地面/海面/天空/粒子/红点/HUD；
4. 用 `CaptureLdrFrameToRgba8` 读回最终画面并做硬断言：
   - 画面非全黑、非纯色（不同颜色数 > 500，平均亮度合理，既有暗色湿滑沥青也有明亮黎明火烧云与高光）；
   - `GetLastFrameGpuTimings` 返回所有 `Jimao.*` Pass 的真实 GPU 毫秒耗时；
   - 全程 **0 Validation Error / 0 Validation Warning**，退出清理零泄漏！

---

## 4. 本机验收命令（执行器必须亲跑全部）

```powershell
cd <repo-root>

# 1. 全 5 矩阵配置并编译（必须 0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug --parallel
cmake --build --preset runtime-release --parallel
cmake --build --preset runtime-shipping --parallel
cmake --preset editor
cmake --build --preset editor-debug --parallel
cmake --build --preset editor-release --parallel

# 2. JimaoRender 真机双档渲染验证（Desktop 1.3 + Mobile 1.1 + Shipping）
.\build\runtime\bin\Debug\JimaoRenderTest.exe --frames=10 --headless --feature-level=desktop
.\build\runtime\bin\Debug\JimaoRenderTest.exe --frames=10 --headless --feature-level=mobile
.\build\runtime\bin\Shipping\JimaoRenderTest.exe --frames=10 --headless

# 3. 回归验证
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --headless --feature-level=desktop
```
