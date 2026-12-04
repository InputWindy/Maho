# 幻想风大世界 M1 执行单：独立插件 `Atmosphere`（物理大气 + 高度雾 + Froxel 3D 体积雾 + 4 级 CSM）+ 独立插件 `PostProcess`（HDR Bloom + 直方图自动曝光 + AgX/ACES 风格化色调映射 + 色彩分级 + FXAA）

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `7454144`（全部 6 大 3A 底座 + 全引擎 Reverse-Z + 原生 `Texture3D` / `TextureCube` 已验收提交）

---

## 一、硬性架构红线（工业 3A 标准，绝不妥协）

1. **`Engine/`、`Plugins/RHI/`、`Plugins/Render/`、`Plugins/Asset/` 零改动**。
2. **严格独立功能模块原则（100% 互不感知）**：
   - 新建 **`Plugins/GameEngine/WorldFX/Atmosphere/`**（与 `Plugins/GameEngine/PCG/` 同级，引擎级通用世界效果机制，零业务概念！）；
   - 新建 **`Plugins/GameEngine/WorldFX/PostProcess/`**；
   - **`Atmosphere` 与 `PostProcess` 互相零引用、零依赖**，且均**严禁**引用 `NanoMesh`、`GPUDriven`、`VirtualTexture`、`SpatialAccel`、`VoxelSDF`、`SurfaceCache` 或 `Projects/*`；
   - 两插件均只链接纯头文件接口（`INTERFACE_DEPS Math RHI.Interfaces`，`PRIVATE_DEPS Render.Interfaces Log.Interfaces`），`dumpbin /DEPENDENTS` 核实 `Atmosphere.dll` 与 `PostProcess.dll` **仅导入 `MahoCore.dll + CRT + KERNEL32.dll`**。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！全部使用 `edit` 或 `write` 工具。
4. **Reverse-Z 深度契约（严格一致）**：近平面 = `1.0`，远平面 = `0.0`，天空深度 = `0.0`（`GreaterOrEqual`），深度比较 = `Greater`；所有深度线性化公式必须按 Reverse-Z 编写！
5. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**，**稳态 0 阻塞上传/读回**。
6. **不要执行 `git commit`**（留给架构师独立验收后提交）。

---

## 二、子任务 M1-A：独立插件 `Plugins/GameEngine/WorldFX/Atmosphere/`

### 1. CMake 落位
- 新建 `Plugins/GameEngine/WorldFX/CMakeLists.txt`（并在 `Plugins/GameEngine/CMakeLists.txt` 追加 `add_subdirectory(WorldFX)`）；
- 新建 `Plugins/GameEngine/WorldFX/Atmosphere/CMakeLists.txt`：
  ```cmake
  maho_add_plugin(
      NAME Atmosphere
      TYPE Runtime
      HEADERS
          Public/Atmosphere/IAtmosphere.h
          Private/AtmosphereMath.h
          Private/AtmosphereShaders.h
      SOURCES
          Private/AtmosphereModule.cpp
      INTERFACE_DEPS
          Math
          RHI.Interfaces
      PRIVATE_DEPS
          Render.Interfaces
          Log.Interfaces
  )
  ```

### 2. 工业 3A 核心算法与细节规格（`Public/Atmosphere/IAtmosphere.h`）

#### A. Bruneton / Hillaire 物理多散射大气（预计算 LUT，非廉价渐变！）
- **物理参数结构体 `FAtmosphereParams`**（全物理国际单位，支持实时切换日出 / 正午 / 黄金时刻 / 幻想青蓝黄昏）：
  - `PlanetRadiusKm = 6360.0f`、`AtmosphereRadiusKm = 6460.0f`、`CameraAltitudeKm = 0.2f`
  - `RayleighScattering = { 5.802e-3f, 13.558e-3f, 33.1e-3f }`（km⁻¹）、`RayleighScaleHeightKm = 8.0f`
  - `MieScattering = 3.996e-3f`、`MieExtinction = 4.40e-3f`、`MieAnisotropyG = 0.8f`、`MieScaleHeightKm = 1.2f`
  - `OzoneAbsorption = { 0.650e-3f, 1.881e-3f, 0.085e-3f }`（**臭氧层吸收！幻想风黄昏/黎明能出通透青蓝与暖紫天际线的核心物理细节**）
  - `SunDirection`（单位向量指向太阳）、`SunIlluminance = { 18.0f, 15.5f, 12.5f }`（HDR 辐射度）、`SunAngularRadiusRad = 0.00935f`、`GroundAlbedo = { 0.18f, 0.22f, 0.28f }`
- **3 张 GPU 预计算 LUT（`R16G16B16A16_SFloat`，`Sampled | Storage`）**：
  1. **`TransmittanceLUT`（256×64）**：给定 `(高度 r, 天顶角余弦 μ)`，沿大气层顶部积分瑞利 + 米氏 + 臭氧光学深度 $T(r, \mu) = \exp(-\int \sigma_t ds)$（32 步精确数值积分）；
  2. **`MultiScatteringLUT`（32×32）**：Hillaire 2020 各向同性多散射近似（64 方向斐波那契球面采样 + 几何级数 $\Psi_{ms} = L_{2nd} / (1 - f_{ms})$），彻底消灭单次散射地平线发黑的问题！
  3. **`SkyViewLUT`（192×108，经纬度非线性映射，地平线附近高密度采样！）**：每帧仅当太阳/参数变化时 1 次 Compute 更新（<0.05 ms），天空盒与远景空气透视直接 $O(1)$ 查表！
- **CPU 确定性参考函数（`Private/AtmosphereMath.h`，供 `MahoSandbox` 数学精确校验）**：
  - `ComputeTransmittanceCpu(Params, AltitudeKm, CosZenith)`、`EvaluateHeneyGreenstein(CosTheta, G)`、`ComputeHeightFogCpu(FogParams, Eye, WorldPos)`。

#### B. 工业级指数高度雾 + 空气透视 + 3D Froxel 体积雾（原生 `Texture3D`！）
- **`FHeightFogParams`**：
  - `BaseDensity`、`HeightFalloff`、`ReferenceHeight`、`StartDistance`、`MaxOpacity`
  - `InscatteringColor`（远景冷蓝/暖金空气透视基色）、`DirectionalInscatteringColor`、`DirectionalInscatteringExponent`（逆光向阳金晕！）
  - **精确解析积分**（非线性距离 lerp！）：沿射线精确积分 $\int_0^d \rho_0 e^{-k(y_0 + t d_y)} dt$，并做好 $|k \cdot \Delta y| < 10^{-4}$ 泰勒展开防 `0/0` NaN！
- **`FFroxelFogConfig`（真正的 3D 视锥体素体积雾，直接用 RHI 原生 `Texture3D`！）**：
  - `GridWidth = 80`、`GridHeight = 45`、`GridDepth = 64`（指数深度切片分配 $z(s) = z_{\text{near}} \cdot (z_{\text{far}}/z_{\text{near}})^{s/D}$，近处切片极密、远处覆盖公里级！）；
  - 2 张 `R16G16B16A16_SFloat` 3D 纹理（`Sampled | Storage`）：
    1. `FroxelScatterExtinction`（`rgb = 局域入散射`, `a = 消光系数 σ_t`），Compute Pass 逐体素计算高度雾密度 + 太阳 Henyey-Greenstein 相位散射 + **采样 CSM 阴影图出真实体积丁达尔光柱（God Rays）** + 可选时域重投影；
    2. `FroxelIntegrated`（`rgb = 累计入散射`, `a = 累计透射率 T`），Compute Pass 沿 Z 切片前向解析积分（Beer-Lambert 能量守恒积分：`(S - S * exp(-σ Δz)) / max(σ, 1e-6)`）！
  - `Atmosphere.SkyPass`（Reverse-Z `DepthCompareOp = GreaterOrEqual`, `bDepthWrite = false`, `z = 0.0`）与 `Atmosphere.ApplyFog`（读取 Reverse-Z 深度，对前景几何精确叠加 Froxel 3D 体积雾 + 远景高度雾/空气透视，天空像素跳过前景雾）！

#### C. 4 级实用太阳级联阴影（PSSM 4-Cascade Shadow Maps）
- **`FCsmConfig` & `FCsmCascadeData`**（`static_assert` 对齐 GPU UBO，支持任意几何管线——包括 `GPUDriven` 的 `bDepthOnly / PositionOnly`——直接复用！）：
  - `CascadeCount = 4`、`ShadowMapResolution = 1024`（或 2048）、`SplitLambda = 0.72f`（Log-Linear PSSM 混合切分）、`MaxShadowDistance = 400.0f`；
  - **Texel Snapping（阴影纹素对齐防游泳！）**：在光源视图空间把正交投影中心对齐到整数阴影纹素步长，彻底消灭相机平移时的阴影边缘闪烁（Shadow Swimming）！
  - `ComputeCsmCascades(CameraView, FovY, Aspect, NearZ, FarZ, SunDir, Config, OutCascades)`：纯 CPU 确定性算法，为 4 级输出各自 `LightViewProj`、6 个视锥平面、`SplitNear / SplitFar`、`WorldTexelSize`（供 Normal-Offset Bias 消除自阴影条纹 Peter-Panning / Shadow Acne！）；
  - 提供标准 GLSL 采样片段 **`KAtmosphereGlsl`**（含 4 级级联选择 + 级联过渡带混合 + 泊松圆盘 9-Tap PCF 软阴影 + Normal-Offset Bias + 高度雾/Froxel 3D 体积雾采样函数）。

---

## 三、子任务 M1-B：独立插件 `Plugins/GameEngine/WorldFX/PostProcess/`

### 1. CMake 落位
- 新建 `Plugins/GameEngine/WorldFX/PostProcess/CMakeLists.txt`：
  ```cmake
  maho_add_plugin(
      NAME PostProcess
      TYPE Runtime
      HEADERS
          Public/PostProcess/IPostProcess.h
          Private/PostProcessMath.h
          Private/PostProcessShaders.h
      SOURCES
          Private/PostProcessModule.cpp
      INTERFACE_DEPS
          Math
          RHI.Interfaces
      PRIVATE_DEPS
          Render.Interfaces
          Log.Interfaces
  )
  ```

### 2. 工业 3A 后处理全链（HDR `R16G16B16A16_SFloat` → LDR `R8G8B8A8_UNorm`）

全部由纯 Compute / 全屏 Graphics Pass 在 `ERenderFeatureStage::PostProcess` 阶段串联，**0 阻塞读回、0 泄漏、HighEnd & Mobile 双档全通**：

1. **物理级多级能量守恒 Bloom（Jimenez 2014 / COD:AW 13-Tap Downsample + 9-Tap Tent Upsample！）**：
   - **绝不用廉价单次高斯模糊！**
   - 5 级半分辨率金字塔（`Mips 0..4`，`R16G16B16A16_SFloat`，`Sampled | Storage`）：
     - **Pass 1（Prefilter + Karis Average 抗萤火虫闪烁）**：在 Mip 0 降采样时采用 Soft-Knee 亮度阈值（`Threshold` + `Knee` 平滑过渡）+ **Karis 加权平均**（抑制 HDR 超亮高光点的闪烁！）；
     - **Pass 2..5（13-Tap Dual-Filter Downsample）**：每级逐层降采样至 1/32 分辨率；
     - **Pass 6..9（9-Tap Tent Filter Progressive Upsample）**：从最粗级逐层向上叠加（可调 `BloomRadius` 与每级权重），自然产生幻想风大范围柔和光晕而非硬边亮斑！
2. **GPU 64-Bin 对数亮度直方图自动曝光（Auto Exposure / Eye Adaptation）**：
   - **Pass A（`PostProcess.LumHistogram`）**：Compute Shader 统计全屏 HDR 像素的 $\log_2(\text{Lum})$ 分布进 64-Bin SSBO（使用 shared memory 归约减少全局原子竞争）；
   - **Pass B（`PostProcess.ExposureAdapt`）**：单工作组 Compute Shader 剔除最暗 `LowPercent`（如 10%）与最亮 `HighPercent`（如 95%）离群像素，计算加权平均对数亮度 → 按人眼明暗适应速度 `AdaptSpeedUp / AdaptSpeedDown` 做指数时间平滑（`exp(-dt * speed)`），写入持久 `ExposureBuffer`（**全 GPU 闭环，0 CPU 读回！**），同时支持 `bAutoExposure = false` 手动曝光 EV100 锁死（用于精确色彩回归断言）。
3. **工业 3A 色调映射与风格化调色（`PostProcess.ToneMap`）**：
   - 支持 **3 种真实曲线切换**（`EToneMapperType`）：
     - **`AgX`（默认，幻想风最佳！高饱和亮色平滑去饱和不偏色、绝不出现 ACES 的荧光黄/品红裁切）**；
     - **`ACESFitted`**（Narkowicz/Hill 拟合 ACES Filmic）；
     - **`ReinhardExtended`**（对比基线）；
   - **幻想风色彩分级（Color Grading）**：
     - 曝光（读 `ExposureBuffer`）+ Bloom 合成 → 色温/色调白平衡 → Lift / Gamma / Gain 三段式调色（**阴冷暗部 Lift 偏青蓝 + 暖金高光 Gain，直接复现幻想原画色彩关系**）→ 饱和度 & 对比度 → 暗角（Vignette）→ sRGB 编码（含 1/255 蓝噪声/IGN 抖动抗 8-bit 天空色带 banding！）。
4. **高质量边缘抗锯齿（`PostProcess.FXAA` — FXAA 3.11 Quality）**：
   - 亮度存于 ToneMap 输出的 Alpha 通道（零额外亮度计算），执行 FXAA 3.11 局部对比度检测 + 切线方向搜索 + 亚像素混合，显著平滑高频植被与建筑锯齿且不糊纹理。
5. **CPU 参考数学库（`Private/PostProcessMath.h`）**：
   - 提供 `EvaluateAgxCpu`、`EvaluateAcesCpu`、`EvaluateBloomSoftKneeCpu`、`ComputeExposureFromHistogramCpu`、`ComputeLogLuminanceBinCpu` 供 `MahoSandbox` 做精确数学与单调性验证。

---

## 四、本机验收清单（执行器必须全部亲跑）

### 1. `MahoSandbox` 新增 2 组纯 CPU 独立单测（零 RHI/Render）
- **`TestAtmospherePlugin()`**：
  - 独立安装 `Atmosphere.dll`，校验物理透射率在天顶 > 地平（瑞利蓝光衰减 > 红光）、臭氧层在 550~600 nm（绿通道）有额外吸收、Henyey-Greenstein 相位函数归一化积分 ≈ 1、高度雾在 `Δy = 0`（水平射线）无 NaN 且严格匹配解析极限、4 级 PSSM CSM 切分单调递增 + Texel Snapping 相机平移抗抖动验证；
- **`TestPostProcessPlugin()`**：
  - 独立安装 `PostProcess.dll`，校验 `AgX` 与 `ACES` 在 `[0, 100]` HDR 区间严格单调递增且映射入 `[0, 1)`、`AgX` 对极高纯色（如 `{50, 0, 0}`）平滑去饱和不炸溢、Soft-Knee 阈值平滑连续无跳变、64-Bin 直方图百分位裁剪准确抗离群高亮像素。

### 2. `MahoRHIDemo` 新增 `P4.2`（`Atmosphere`）+ `P4.3`（`PostProcess`）全真机闭环（HighEnd & Mobile 双档运行！）
- **`P4.2`（Atmosphere GPU 全链）**：
  - 预计算 `TransmittanceLUT (256×64)` + `MultiScatteringLUT (32×32)` + `SkyViewLUT (192×108)`，回读/采样断言：
    1. 正午天顶明显蓝于红（`B > R`），黄昏低太阳地平线明显暖红于蓝（`R > B`）——证明物理瑞利/米氏/臭氧散射真在工作！
    2. 3D Froxel 体积雾（`80×45×64` 原生 `Texture3D`）执行散射+前向积分，断言近切片透射率 `> 0.9`、远切片透射率严格低于近切片且入散射 `> 0`；
    3. 4 级 CSM 矩阵全部有限且通过 `KAtmosphereGlsl` 验证光照/雾合成；
    4. 0 Validation Error、0 泄漏、0 阻塞上传！
- **`P4.3`（PostProcess HDR→LDR 全链）**：
  - 创建 `128×128` `R16G16B16A16_SFloat` HDR 测试图（中央放置 `{20.0, 12.0, 2.0}` 超亮 HDR 光源 + 周围 `{0.1, 0.2, 0.4}` 暗蓝背景 + 斜边高对比度阶跃）；
  - 跑完整 PostProcess 管线（5 级 Bloom → 64-Bin 直方图自动曝光 → AgX 色调映射 + Lift/Gamma/Gain → FXAA → LDR `R8G8B8A8_UNorm`）并回读验证：
    1. **Bloom 光晕真扩散**：原本暗蓝背景在光源外围 `4..12 px` 处明显被暖色光晕照亮（亮度显著高于远端背景）！
    2. **AgX vs ACES 切换生效**：切 `EToneMapperType` 后高亮区像素产生确定性变化且全图无 NaN / 溢出；
    3. **64-Bin 直方图自动曝光真收敛**：连续跑 8 帧，暗场景曝光自动上调、亮场景曝光自动下调（全程 0 `BlockingReadback`！）；
    4. **FXAA 抗锯齿生效**：斜边阶跃像素产生平滑过渡中间灰阶；
    5. 0 Validation Error、0 泄漏！

### 3. 全矩阵验收命令（必须全部亲跑）
1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target Atmosphere PostProcess MahoSandbox MahoRHIDemo MahoScene3DDemo --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target Atmosphere PostProcess MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
8. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=10`（`failures=0 validationErrors=0 validationWarnings=0`）
9. `dumpbin /DEPENDENTS` 核实 `Atmosphere.dll` 与 `PostProcess.dll` 仅导入 `MahoCore.dll + CRT + KERNEL32.dll`；`git diff --stat -- Engine/ Plugins/RHI/ Plugins/Render/ Plugins/Asset/` 为空。
