# 幻想风大世界 M2 执行单：独立插件 `Terrain` + `Water` + `Foliage`

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：M1（`Atmosphere` + `PostProcess`）已验收提交。

---

## 一、硬性架构红线（工业 3A 标准，绝不妥协）

1. **`Engine/`、`Plugins/RHI/`、`Plugins/Render/`、`Plugins/Asset/` 零改动**。
2. **严格独立功能模块原则（100% 互不感知）**：
   - 在 `Plugins/GameEngine/WorldFX/` 下新建 3 个完全独立插件：
     - `Plugins/GameEngine/WorldFX/Terrain/`
     - `Plugins/GameEngine/WorldFX/Water/`
     - `Plugins/GameEngine/WorldFX/Foliage/`
   - **三者之间零互相 `#include`、零互相 `.Interfaces` 依赖**！
   - 联动全部通过引擎底层纯句柄与标准接口实现：
     - `Terrain` 可选引入 `VirtualTexture.Interfaces`（仅头文件接口，实现 `IVirtualTextureBakeProvider` 把多材质层 Height-Lerp + Triplanar 地形烘焙进 RVT；若未装 `VirtualTexture.dll` 仍可纯直绘运行！）；
     - `Water` 可选引入 `VoxelSDF.Interfaces` 或通过纯 `FRHITextureHandle` 接收深度/颜色/SDF/Cube 纹理（零耦合 `Terrain`/`Foliage`！）；
     - `Foliage` 只通过纯 `FRHITextureHandle` 接收高度图 / 密度权重图 / RVT 地表色物理图集（零耦合 `Terrain`/`Water`！）；
   - `dumpbin /DEPENDENTS` 核实 `Terrain.dll`、`Water.dll`、`Foliage.dll` **均只导入 `MahoCore.dll + CRT + KERNEL32.dll`**。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！必须全部使用 `edit` 或 `write` 工具。
4. **Reverse-Z 深度契约（严格一致）**：近平面 = `1.0`，远平面 = `0.0`，`DepthCompareOp = Greater`，水面深度差通过 Reverse-Z 线性化还原！
5. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**，**稳态 0 阻塞上传/读回**。
6. **不要执行 `git commit`**（留给架构师验收后提交）。

---

## 二、子任务 M2-A：独立插件 `Plugins/GameEngine/WorldFX/Terrain/`（GPU CDLOD 四叉树 + 多材质层 Height-Lerp + 陡坡 Triplanar + RVT 烘焙提供者）

### 1. CMake 落位
- 新建 `Plugins/GameEngine/WorldFX/Terrain/CMakeLists.txt`（并在 `Plugins/GameEngine/WorldFX/CMakeLists.txt` 加入 `add_subdirectory(Terrain)`）：
  - `INTERFACE_DEPS Math RHI.Interfaces VirtualTexture.Interfaces`（全为纯头文件，零 `.lib`！）
  - `PRIVATE_DEPS Render.Interfaces Log.Interfaces`

### 2. 工业 3A 核心算法与细节规格（`Public/Terrain/ITerrain.h`）
1. **CPU 高度场与四叉树 CDLOD 选择器（`Private/TerrainCdlod.h`，脱离 RHI 可在 `MahoSandbox` 独立验证！）**：
   - `FTerrainConfig`：`WorldSizeX/Z`（如 2048 m）、`HeightScale`（如 300 m）、`HeightmapResolution`（257/513/1025）、`LodLevels = 6`、`PatchGridSize = 16`（单 Patch 16×16 格 = 512 三角形）、`MorphStartRatio = 0.7f`（**连续顶点 Morphing 过渡区间，彻底消除地形 LOD 切换跳变/裂缝 T-junction！**）；
   - **纯 CPU 确定性高度场工具**：
     - `GenerateFantasyHeightmap(...)`（多倍频 Ridged Multifractal 山峰 + 侵蚀河谷 + 平缓草坡台地，自动生成 4~8 层生态材质权重图 `SplatWeights`：草地/青苔/岩石/花海/沙土/积雪，按高度 + 坡度 + 曲率自然分布！）；
     - `SampleHeightAndNormal(WorldX, WorldZ)`（双线性精确插值 + 中心差分法线）；
     - **`SelectCdlodNodes(CameraPos, FrustumPlanes[6], OutNodes)`**：从四叉树根递归，按节点 AABB 视锥剔除 + 屏幕误差/距离半径阈值细分，输出扁平 `FTerrainPatchInstance`（64 B GPU 结构体：`WorldOffsetXZ, ScaleXZ, MorphStart, MorphEnd, LodLevel, UvRect`）！
2. **多材质层 Height-Lerp + 陡坡 Triplanar（绝非廉价 Alpha 叠加！）**：
   - 支持最多 **8 个可叠加材质层**（`FTerrainMaterialLayer`：`BaseColor / Roughness / HeightBias / HeightContrast / TilingScale / SlopeTriplanarStrength / BindlessAlbedoSlot / BindlessNormalSlot`）；
   - **Height-Lerp 混合公式（工业标准）**：
     - `EffectiveWeight[i] = max(SplatWeight[i] + LayerHeight[i] * HeightContrast - (MaxWeight - BlendDepth), 0)`，然后归一化——草缝露石、沙漫岩边锐利自然，绝不糊成一片半透明泥浆！
   - **陡坡自动三平面映射（Triplanar Mapping）**：
     - 当 `1.0 - Normal.y > SlopeThreshold`（悬崖/绝壁）时，自动按 `pow(abs(Normal), 4.0)` 混合 `XY / YZ / XZ` 三向投影，彻底消灭悬崖 UV 拉丝！
   - 提供纯 CPU 参考混合函数 `EvaluateTerrainSurfaceCpu(...)`（供 `MahoSandbox` 精确验证 Height-Lerp 锐利边界与陡坡 Triplanar 权重！）。
3. **原生 RVT 烘焙提供者（实现 `IVirtualTextureBakeProvider`！）**：
   - `Terrain` 模块提供一个内置 **`GetRvtBakeProvider()`**（实现 `VirtualTexture` 的 `IVirtualTextureBakeProvider::OnBakeVirtualPage(...)`），用 Compute Shader 把任意 `(PageX, PageY, MipLevel)` 对应世界区域的 **多材质层 Height-Lerp + 陡坡法线** 按需烘焙进 `VirtualTexture` 的 `136×136` 物理页图集（**含 4 px 保护边！**）；
   - 渲染时支持直绘模式（采样 `Heightmap (R32_SFloat)` + `SplatMap (R8G8B8A8_UNorm)` + Height-Lerp + Triplanar，同时支持 **Reverse-Z 深度预通道/CSM `PositionOnly` 绘制**与常规 PBR 绘制）以及 **RVT 加速采样模式**（直接采 RVT 物理图集 1 次出地表色，大幅省带宽！）。
   - `ReleaseResources` 幂等销毁高度图、权重图、Patch 网格/实例缓冲、管线（0 泄漏！）。

---

## 三、子任务 M2-B：独立插件 `Plugins/GameEngine/WorldFX/Water/`（多重 Gerstner 波 + Flowmap + Beer-Lambert 深度吸收 + 屏幕折射 + SDF 岸距泡沫 + 天空反射 + 水底焦散）

### 1. CMake 落位
- 新建 `Plugins/GameEngine/WorldFX/Water/CMakeLists.txt`（并在 `Plugins/GameEngine/WorldFX/CMakeLists.txt` 加入 `add_subdirectory(Water)`）：
  - `INTERFACE_DEPS Math RHI.Interfaces`
  - `PRIVATE_DEPS Render.Interfaces Log.Interfaces`

### 2. 工业 3A 核心算法与细节规格（`Public/Water/IWater.h`）
1. **多重 Gerstner 波浪（4~8 组方向波，CPU+GLSL 完全同构！）**：
   - `FGerstnerWave { FVec2 Direction; float Steepness; float Wavelength; float Speed; }`；
   - CPU 参考 `EvaluateGerstnerCpu(Waves, WorldXZ, TimeSeconds)`（返回精确位移 `Displacement`、切线 `T`、副切线 `B`、法线 `N = normalize(cross(B, T))` — 供物理浮力、船只/角色涉水与 `MahoSandbox` 单测精确复用！）；
   - 自动钳制总陡度 `sum(Steepness) <= 0.95` 防止波峰自交打结（Looping Artifact）。
2. **双相位 Flowmap 法线流动（Vlachos 2010 标准！）**：
   - `Phase0 = fract(Time * FlowSpeed)`、`Phase1 = fract(Time * FlowSpeed + 0.5)`、`Blend = abs(2 * Phase0 - 1)`，用双相位三角波权重混合两套反向偏移的法线细节，彻底消除水流周期性回弹跳变！
3. **物理光学水体着色（`Private/WaterShaders.h`）**：
   - **Beer-Lambert 指数深度吸收**：通过 Reverse-Z 场景深度还原水底世界坐标求真实水深 `WaterDepth = max(WaterY - SceneWorldY, 0)`，计算 `Transmittance = exp(-AbsorptionRGB * WaterDepth)`（幻想风经典调参：`AbsorptionRGB = {0.42, 0.14, 0.06}` → 浅滩透青绿 → 深水幽邃宝石蓝！）；
   - **屏幕空间折射扰动**：按水面法线偏移 `RefractUV` 采样场景不透明颜色快照，并做**水下深度校验**（若偏移点深度在水面上方则回退未偏移 UV，彻底消灭前景物体边缘的折射重影！）；
   - **双源岸边泡沫（Shoreline Foam）**：
     - 结合 **水深差泡沫**（`WaterDepth < FoamDepth`）+ **可选外部 SDF 距离场岸距**（纯 `FRHITextureHandle` / 参数传入，零耦合 `VoxelSDF`）+ 高频噪声扰动与时间波纹推进；
   - **Schlick 菲涅尔反射 + 太阳高光**：`F = F0 + (1 - F0) * (1 - NdotV)^5`（水的物理 $F_0 = 0.02$），掠射角自然过渡到采样外部 `TextureCube`（来自 `SurfaceCache` / `Atmosphere`）天空与远山反射 + GGX 太阳闪耀高光；
   - **水底程序化 Voronoi 焦散（Caustics）**：在浅水区按水底世界坐标 + 双层反相流动 Voronoi 投影出闪烁焦散光网，并随深度和入射角自然衰减！
   - 完整支持 HighEnd & Mobile 1.1，0 泄漏、0 阻塞。

---

## 四、子任务 M2-C：独立插件 `Plugins/GameEngine/WorldFX/Foliage/`（GPU Compute 百万草海程序化生成 + 全局滚动风场 + 角色交互压弯 RT + RVT 地表色融合）

### 1. CMake 落位
- 新建 `Plugins/GameEngine/WorldFX/Foliage/CMakeLists.txt`（并在 `Plugins/GameEngine/WorldFX/CMakeLists.txt` 加入 `add_subdirectory(Foliage)`）：
  - `INTERFACE_DEPS Math RHI.Interfaces`
  - `PRIVATE_DEPS Render.Interfaces Log.Interfaces`

### 2. 工业 3A 核心算法与细节规格（`Public/Foliage/IFoliage.h`）
1. **GPU Compute 视锥内零 CPU 存储草海生成（`Foliage.Generate` Compute Pass）**：
   - **绝不在 CPU 存百万棵草的数组！**
   - 以相机为中心铺设多层密度网格（例如近景 `0..40 m` 间距 `0.25 m`、中景 `40..120 m` 间距 `0.75 m`），GPU Compute 线程每格按确定性哈希抖动位置 `(WorldX, WorldZ)`：
     1. 采样外部纯句柄高度图 `uHeightmap`（`R32_SFloat`）取精确地表高度与坡度法线（陡坡自动不长草！）；
     2. 采样外部密度/生态遮罩 `uDensityMask`（过滤水底/石路/阈值）；
     3. 执行 6 平面视锥球剔除 + 距离淡出随机稀疏化；
     4. 通过 `atomicAdd` 紧致追加进 `VisibleBladeBuffer`（32 B/株：`WorldPos(12) + Yaw/Scale(4) + RootColor_Tint(12) + BendFactor(4)`），并自增 `IndirectDrawArgs.instanceCount`（**1 次 `DrawIndexedIndirect` 绘制整片草海；Mobile 1.1 自动走 CPU 确定性回退 `DrawIndexed` 同样真实光栅化！**）。
2. **多频滚动风场 + 角色/物体交互压弯场（`Foliage.Interaction` Compute Pass）**：
   - **风场**：大尺度 Gust 阵风波（`sin/fbm` 沿风向行进，形成宫崎骏/幻想风“麦浪/草浪滚过山坡”的视觉律动！）+ 小尺度草叶高频颤动；
   - **世界空间交互压弯纹理（`InteractionRT`，`128×128` `R16G16_SFloat`，存 `BendDirXZ` 与压弯幅度）**：
     - 每帧接收最多 32 个动态交互体 `FFoliageInteractor { FVec3 WorldPos; float Radius; float Strength; }`（角色脚步、奔跑坐骑、风球技能）；
     - `Foliage.Interaction` Compute Pass 按弹性阻尼系数 `exp(-dt * RecoverySpeed)` 让旧压痕**弹性回弹**，并把新交互体径向推开写入 `InteractionRT`（支持跟随相机世界坐标滚动！）；
     - 草叶 Vertex Shader 按高度二次曲线 `bend * (h * h)` 弯曲草尖（根部牢牢钉在地面绝不漂移！），实现**人走草分、人去草回弹**的真实物理感！
3. **地表色无缝融合（RVT / 地面色采样）+ 次表面透光（Subsurface Translucency）**：
   - VS 采样可选外部地表色图（未来直接喂 `VirtualTexture` RVT 物理图集或地形着色图），把草根颜色平滑混合到地表色（`mix(GroundColor, BladeTipColor, pow(h, 1.5))`），彻底消灭“草像贴纸插在地上”的割裂感；
   - FS 加太阳逆光次表面透射项 `pow(max(dot(-ViewDir, SunDir), 0), 4) * TranslucencyColor`，逆光看草海通透发光！
4. **CPU 确定性参考函数（`Private/FoliageMath.h`，供 `MahoSandbox` 单测）**：
   - `EvaluateWindDisplacementCpu`、`StepInteractionFieldCpu`、`EvaluateBladePlacementCpu`（验证陡坡过滤、弹性回弹衰减、确定性哈希分布）。

---

## 五、本机验收清单（执行器必须全部亲跑）

### 1. `MahoSandbox` 新增 3 组纯 CPU 独立单测（脱离 RHI/Render）
- **`TestTerrainPlugin()`**：确定性高度场生成与 `SampleHeightAndNormal` 精度、CDLOD 四叉树视锥剔除与距离分层细分（近处更细、远处更粗、零裂缝边界）、Height-Lerp 锐利混合对比传统 Linear 混合、陡坡 Triplanar 权重归一化；
- **`TestWaterPlugin()`**：多波 Gerstner 总陡度自动钳制防打结、位移/切线/法线正交性验证、Beer-Lambert 深度吸收 `T(0)=1` 且红衰减>绿>蓝、Schlick 菲涅尔 `F(0°)=0.02` 与 `F(90°)=1.0`；
- **`TestFoliagePlugin()`**：确定性草株散布（陡坡/水下过滤）、阵风波浪位移随高度二次递增（根部=0）、交互压弯推开方向与多步时间回弹收敛至 0。

### 2. `MahoRHIDemo` 新增 `P4.4`（Terrain + RVT 联合验证）、`P4.5`（Water）、`P4.6`（Foliage）全真机闭环（HighEnd & Mobile 双档运行！）
- **`P4.4`（Terrain + 真实 RVT 烘焙联动！）**：
  1. 用 `Terrain` 生成 257×257 幻想地形高度图 + 4 层生态权重图，调用 CDLOD 选择渲染并回读颜色+Reverse-Z 深度，断言地形真实光栅化（`TerrainLit > 500`）且陡坡呈现岩壁色、平地呈现草地色；
  2. 将 `Terrain->GetRvtBakeProvider()` 直接注册进独立插件 `VirtualTexture`（RVT 模式），按需烘焙一页地形到 VT 物理图集并回读断言像素非黑且匹配地形地表色——**真机验证 `Terrain` 与 `VirtualTexture` 通过纯接口无缝协作！**
- **`P4.5`（Water 真机光学验证）**：
  - 构造倾斜水底（左侧浅水 0.5 m、右侧深水 12 m）的 Reverse-Z 深度图与场景底色 + 原生 `TextureCube` 天空，渲染 `Water` 并回读验证：
    1. 浅水区可见亮色焦散/岸边泡沫（亮度明显高于深水区）且透出浅青色；
    2. 深水区因 Beer-Lambert 吸收红通道远低于蓝通道（`B > R`）；
    3. 0 Validation Error、0 泄漏！
- **`P4.6`（Foliage GPU 草海 + 交互压弯真机验证）**：
  - 传入高度图 + 密度图运行 `Foliage.Generate` + `Foliage.Draw`：
    1. HighEnd 下 GPU Compute 生成 >500 株可见草并通过 1 次 `DrawIndexedIndirect` 光栅化（`LitPixels > 200`）；Mobile 1.1 走 CPU 回退同样光栅化出草海；
    2. 在草地中央放置 `FFoliageInteractor` 跑 1 帧 `Foliage.Interaction`：读回 `InteractionRT` 断言中心区域压弯幅度 `> 0.5`；移除交互体再跑 20 帧（`dt = 0.1s`），断言压弯幅度因弹性回弹衰减到 `< 0.1`！
    3. 0 阻塞上传/读回、0 Validation Error、0 泄漏！

### 3. 全矩阵验收命令
1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target Terrain Water Foliage Atmosphere PostProcess MahoSandbox MahoRHIDemo MahoScene3DDemo --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target Terrain Water Foliage Atmosphere PostProcess MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
8. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=10`（`failures=0 validationErrors=0 validationWarnings=0`）
9. `dumpbin /DEPENDENTS` 核实 `Terrain.dll`、`Water.dll`、`Foliage.dll` 均只导入 `MahoCore.dll + CRT + KERNEL32.dll`；`git diff --stat -- Engine/ Plugins/RHI/ Plugins/Render/ Plugins/Asset/` 为空。
