# 幻想风大世界 M3 执行单：独立插件 `VolumetricCloud` + 独立插件 `GPUParticles`

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：M1（`Atmosphere` + `PostProcess`）与 M2（`Terrain` + `Water` + `Foliage`）已全部验收提交。

---

## 一、硬性架构红线（工业 3A 标准，绝不妥协）

1. **`Engine/`、`Plugins/RHI/`、`Plugins/Render/`、`Plugins/Asset/` 零改动**。
2. **严格独立功能模块原则（100% 互不感知）**：
   - 在 `Plugins/GameEngine/WorldFX/` 下新建 2 个完全独立插件：
     - `Plugins/GameEngine/WorldFX/VolumetricCloud/`
     - `Plugins/GameEngine/WorldFX/GPUParticles/`
   - **两者互相零引用**，且均**严禁**引用 `Atmosphere` / `PostProcess` / `Terrain` / `Water` / `Foliage` / `NanoMesh` / `GPUDriven` / `VirtualTexture` / `SpatialAccel` / `SurfaceCache` / `Projects/*`；
   - `GPUParticles` 可选通过纯 `FRHITextureHandle` 接收外部 3D SDF 索引/砖块池（或可选仅链接纯头文件 `VoxelSDF.Interfaces` 复用 `KVoxelSdfGlsl` 常量以支持全场景无穿透 SDF 粒子碰撞，绝不强依赖 `VoxelSDF.dll`！）；
   - `dumpbin /DEPENDENTS` 核实 `VolumetricCloud.dll` 与 `GPUParticles.dll` **仅导入 `MahoCore.dll + CRT + KERNEL32.dll`**。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！全部使用 `edit` 或 `write` 工具。
4. **Reverse-Z 深度契约**：云层合成仅在深度位于云层之后的像素（或天空深度 `0.0`）混合；粒子深度测试 `DepthCompareOp = Greater`，近软粒子按 Reverse-Z 线性深度差柔化边缘！
5. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**，**稳态 0 阻塞上传/读回**。
6. **不要执行 `git commit`**（留给架构师独立验收后提交）。

---

## 二、子任务 M3-A：独立插件 `Plugins/GameEngine/WorldFX/VolumetricCloud/`（原生 Texture3D Perlin-Worley 噪声 + Beer-Powder 多重散射 + 4×4 棋盘格时域重投影 + 地面云影图）

### 1. CMake 落位
- 新建 `Plugins/GameEngine/WorldFX/VolumetricCloud/CMakeLists.txt`（并在 `Plugins/GameEngine/WorldFX/CMakeLists.txt` 加入 `add_subdirectory(VolumetricCloud)`）：
  - `INTERFACE_DEPS Math RHI.Interfaces`
  - `PRIVATE_DEPS Render.Interfaces Log.Interfaces`

### 2. 工业 3A 核心算法与细节规格（`Public/VolumetricCloud/IVolumetricCloud.h`）
1. **原生 `Texture3D` 周期无缝云噪声烘焙（Schneider / Guerrilla Horizon Zero Dawn 标准！）**：
   - **BaseShapeNoise3D（`64×64×64` 或 `128×128×128` `R8G8B8A8_UNorm` 原生 `Texture3D`）**：
     - `R` = Perlin-Worley 混合基础云形（低频膨胀积云轮廓）；
     - `G / B / A` = 3 个倍频递增的周期性 Worley FBM（构造卷云团絮）；
     - 严格 3D 周期取模（`mod(cell, period)`），3D 无限平铺零接缝！
   - **DetailErosionNoise3D（`32×32×32` `R8G8B8A8_UNorm` 原生 `Texture3D`）**：高频 Worley 侵蚀噪声，雕刻幻想风蓬松云边细节！
   - **WeatherMap2D（`256×256` `R8G8B8A8_UNorm`）**：`R = Coverage（覆盖度）`、`G = Precipitation/Absorption（云雨厚重度）`、`B = CloudType（0=层云, 0.5=积云, 1=高耸幻想积雨云）`；初始化由 GPU Compute 一次性烘焙，支持动态风速平流滚动！
2. **物理光照与幻想风亮银边（Beer-Powder + 双瓣相位 + 多重散射近似！）**：
   - **Beer-Powder 效应**（Schneider 2015）：`Energy = 2.0 * exp(-d) * (1.0 - exp(-2.0 * d))`（薄云边缘透亮、厚云内部有“糖粉”亮散射！）；
   - **多阶多重散射近似（Oz Volumes / Wrenninge 2013）**：叠加 3 阶衰减散射（`sum_{n=0}^{2} a^n * Beer(d * b^n) * DualLobeHG(cosTheta, g0 * c^n, g1 * c^n)`），彻底消除厚云底死黑、呈现幻想风奶油暖云底与亮银边（Silver Lining）！
   - **双瓣 Henyey-Greenstein 相位函数**：前向亮银边（`g0 = +0.8`）+ 后向柔散射（`g1 = -0.3`）混合；
   - **高度梯度塑形（Height Signal）**：按 `CloudType`（层云/积云/积雨云）动态重映射高度包络，底部平实、顶部蓬松圆润。
3. **半分辨率 Raymarching + 4×4 Bayer 时域重投影（16 帧分摊超高性能！）**：
   - 每帧仅对 4×4 像素块中的 `FrameIndex % 16` 个像素做高精度步进（大步空跳 + 命中细步 + 6 步朝太阳光锥步进），其余 15/16 像素通过 `PrevViewProj` 重投影上一帧 `CloudHistory` 并做 **3×3 邻域色彩钳制（Neighborhood Clamping）防拖影**！
   - 支持 **`bFullResolutionThisFrame`（单帧全分辨率模式）** 供静态截图与确定性回归测试使用！
4. **地面云影贴图（`CloudShadowMap`，`256×256` `R8_UNorm`）**：
   - 独立 Compute Pass 从太阳方向穿过云层积分光学厚度，输出地面云影透射率图 `GetCloudShadowTexture()`（未来直接供 `Terrain` / `Water` / `Foliage` 采样，实现大草原上缓缓飘过的巨大云影！）。
5. **CPU 参考数学库（`Private/VolumetricCloudMath.h`）**：
   - `EvaluateBeerPowderCpu`、`EvaluateMultiScatteringCpu`、`EvaluateDualLobeHgCpu`、`EvaluateCloudHeightProfileCpu`、`ComputeRaySphereShellIntersectionCpu`、`ComputeBayer4x4OffsetCpu`（验证 16 帧覆盖全部 16 像素且零重复！）。

---

## 三、子任务 M3-B：独立插件 `Plugins/GameEngine/WorldFX/GPUParticles/`（纯 GPU 闭环 Emit → Simulate (Curl Noise + 全局风场 + VoxelSDF 无穿透碰撞) → Compact → Indirect Draw）

### 1. CMake 落位
- 新建 `Plugins/GameEngine/WorldFX/GPUParticles/CMakeLists.txt`（并在 `Plugins/GameEngine/WorldFX/CMakeLists.txt` 加入 `add_subdirectory(GPUParticles)`）：
  - `INTERFACE_DEPS Math RHI.Interfaces VoxelSDF.Interfaces`（纯头文件，零 `.lib`！`VoxelSDF.dll` 缺席时同样可纯自由模拟/平面地面碰撞运行！）
  - `PRIVATE_DEPS Render.Interfaces Log.Interfaces`

### 2. 工业 3A 核心算法与细节规格（`Public/GPUParticles/IGPUParticles.h`）
1. **纯 GPU 粒子数据布局（64 B/粒子，std430 严格对齐）**：
   ```cpp
   struct alignas(16) FGpuParticle
   {
       FVec4 PositionAndAge{};    // xyz = world pos, w = current age (seconds)
       FVec4 VelocityAndLife{};   // xyz = world vel, w = max lifetime (<= 0 means DEAD)
       FVec4 Color{};             // linear HDR RGBA (supports Bloom glow for fireflies / magic dust!)
       FVec4 SizeRotParam{};      // x = size, y = rotation rad, z = angular vel, w = seed/emitterId
   };
   static_assert(sizeof(FGpuParticle) == 64 && std::is_trivially_copyable_v<FGpuParticle>);
   ```
   - 单个系统支持 `MaxParticles = 65536`（可配上限 262 144），双缓冲 Alive Index 队列 + 原子计数器缓冲（`AliveCount / DeadCount / NextAliveCount`）+ `FRHIDrawIndirectCommand` / `FRHIDrawIndexedIndirectCommand` 间接绘制参数缓冲！
2. **4 步工业级 GPU Compute 模拟闭环（0 CPU 读回、0 阻塞！）**：
   - **Pass 1 (`GPUParticles.Emit`)**：从最多 16 个活跃发射器（`FParticleEmitterDesc`：点/球/盒/环发射形状、速率、初速锥、HDR 颜色渐变、粒子尺寸曲线、重力倍率、湍流强度、弹性恢复系数 `Restitution`）并发发射新粒子填补空槽；
   - **Pass 2 (`GPUParticles.Simulate`)**：
     1. 推进年龄（超时标死并回收）；
     2. **3D 无散度 Curl Noise 湍流力场（`∇ × Ψ`！）**：用 3D 势场中心差分求旋度，保证速度场严格无散度（花瓣、萤火虫、瀑布水雾像真实空气涡流一样盘旋，绝不莫名聚集或发散！）；
     3. 叠加重力、空气阻力（Drag）与全局风场（`GlobalWind`）；
     4. **全场景无穿透 3D SDF 碰撞（直接复用 `KVoxelSdfGlsl`！）**：
        - 若绑定了外部 `VoxelSDF` 的 L1 `R32_UInt` + L2 `R8_UNorm` 3D 纹理：采样 `d = VoxelSdfSampleSparse(pos)`，当 `d < ParticleRadius` 时，用中心差分求表面法线 `N = normalize(∇d)`，将粒子推出表面 `pos += N * (radius - d)` 并做弹性速度反射 `vel = reflect(vel, N) * Restitution` + 切向摩擦（**镜头背对也照常精确碰撞，彻底告别屏幕空间深度碰撞穿帮！**）；
        - 若未绑定外部 SDF，支持可配 `GroundPlaneY` 弹性碰撞作为零依赖兜底；
     5. 存活粒子原子追加进 `AliveIndices` 并递增 `IndirectArgs.instanceCount`！
   - **Pass 3 (`GPUParticles.Draw`)**：
     - HighEnd/Desktop：**1 次 `DrawIndexedIndirect`** 渲染全部存活粒子的朝向相机 Billboard（含 Soft-Particle 软边深度淡出、HDR 发光色直接喂给 `PostProcess` Bloom、支持 `Additive` 魔法光尘/萤火虫与 `AlphaBlend` 花瓣/水雾双混合模式！）；
     - Mobile 1.1：自动走确定性 CPU 模拟回退 + `DrawIndexed`，同样真实光栅化粒子并保持 API 100% 统一！
3. **CPU 参考数学库（`Private/GPUParticlesMath.h`）**：
   - `ComputeCurlNoise3DCpu(P, Freq)`（数值散度校验 $|\nabla \cdot \mathbf{v}| < 10^{-3}$！）、`StepParticleCpu(...)`（含重力、风、Curl Noise、SDF/地面反弹与寿命回收）。

---

## 四、本机验收清单（执行器必须全部亲跑）

### 1. `MahoSandbox` 新增 2 组纯 CPU 独立单测（脱离 RHI/Render）
- **`TestVolumetricCloudPlugin()`**：Beer-Powder 曲线边界（$d=0 \to 0$、薄云峰值、厚云衰减）、多阶散射严格高于单阶散射（证明云底不死黑）、双瓣 HG 相位前向亮银边 > 侧向、射线与大气球壳求交精确性、4×4 Bayer 16 帧恰好覆盖全部 16 像素零重复；
- **`TestGPUParticlesPlugin()`**：3D Curl Noise 数值散度校验（$|\nabla \cdot (\nabla \times \Psi)| < 10^{-3}$）、粒子发射与寿命超时回收、地面与球体 SDF 碰撞法向反弹（速度反向且能量按 `Restitution` 衰减、绝不穿透表面）。

### 2. `MahoRHIDemo` 新增 `P4.7`（`VolumetricCloud`）+ `P4.8`（`GPUParticles + VoxelSDF` 真实联动碰撞！）（HighEnd & Mobile 双档运行！）
- **`P4.7`（VolumetricCloud 真机闭环）**：
  1. GPU Compute 烘焙 `64³` `BaseShapeNoise3D` + `32³` `DetailErosionNoise3D` + `256²` `WeatherMap`（均为原生 `Texture3D` / 2D，0 阻塞上传）；
  2. 运行全分辨率与 4×4 时域重投影云层 Raymarching，回读断言：
     - 天空上方出现真实蓬松云层像素（覆盖率在合理区间 `(5%, 95%)`，非全白非全黑）；
     - 朝向太阳方向云边缘亮度显著高于背阳面（证明亮银边 + 多重散射真实生效！）；
     - 地面 `CloudShadowMap`（256×256 `R8_UNorm`）产生真实明暗云影（`min < 0.85 && max > 0.90`）；
     - 0 Validation Error、0 泄漏！
- **`P4.8`（GPUParticles + 独立 `VoxelSDF` 真实碰撞联动！）**：
  1. 在原点放一个半径 `2.0 m` 的球体 SDF（通过独立插件 `VoxelSDF` 构建并上传到 L1/L2 3D 纹理），把粒子发射器放在球正上方 `y = +4.0 m` 向下发射（重力向下，`Restitution = 0.7`）；
  2. 连续模拟 25 帧（`dt = 0.05s`）：
     - HighEnd 下由 GPU Compute `Emit → Simulate (CurlNoise + VoxelSDF 碰撞)` 驱动、1 次 `DrawIndexedIndirect` 光栅化（`LitPixels > 100`）；Mobile 1.1 走 CPU 回退同样真光栅化；
     - **硬核碰撞实证**：回读模拟后的粒子位置/速度，断言**穿透进入球心半径 `< 1.6 m` 内部的粒子数 == 0**，且存在碰撞后向上反弹（`vel.y > 0`）的粒子！
     - 稳态 0 阻塞上传/读回、0 Validation Error、0 泄漏！

### 3. 全矩阵验收命令
1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target VolumetricCloud GPUParticles Terrain Water Foliage Atmosphere PostProcess MahoSandbox MahoRHIDemo MahoScene3DDemo --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target VolumetricCloud GPUParticles Terrain Water Foliage Atmosphere PostProcess MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
8. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=10`（`failures=0 validationErrors=0 validationWarnings=0`）
9. `dumpbin /DEPENDENTS` 核实 `VolumetricCloud.dll` 与 `GPUParticles.dll` 仅导入 `MahoCore.dll + CRT + KERNEL32.dll`；`git diff --stat -- Engine/ Plugins/RHI/ Plugins/Render/ Plugins/Asset/` 为空。
