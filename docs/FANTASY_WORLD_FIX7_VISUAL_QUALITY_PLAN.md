# 幻想风演示项目 7 项核心视觉与渲染管线 Bug 根治执行单

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `9bbdd5c`

---

## 一、硬性架构红线（不可违背）

1. **`Engine/`、`Plugins/RHI/`、`Plugins/Render/`、`Plugins/Asset/`、`Projects/DefaultGame/`、`Projects/JimaoGame/` 零改动**。
2. **保持所有插件独立性 & 零跨插件 `.lib`**：`Terrain` / `Water` / `VolumetricCloud` / `GPUDriven` / `FantasyScene` 的 PE 导入表仍只允许 `MahoCore.dll + CRT + KERNEL32.dll`。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL 文件**，全部使用 `edit` 或 `write` 工具。
4. **向后兼容**：`MahoSandbox`、`MahoRHIDemo`（HighEnd + Mobile，含 P4.2–P4.9）、`MahoScene3DDemo`、`MahoAgentHost` 全部既有断言必须 100% 继续通过，不得削弱任何测试！
5. **不要执行 `git commit`**（留给架构师独立验收后提交）。
6. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。

---

## 二、7 项问题逐条精确根因与工业 3A 级修复方案

---

### 问题 ②（最隐蔽的严重 Bug！）：Landscape 只在出生点附近显示，往远处移动地形消失但草和碰撞还在！
- **架构师已精确定位的根因**：
  - 看 `Plugins/GameEngine/WorldFX/Terrain/Private/TerrainModule.cpp:585-600` & `TerrainCdlod.h:664-673` & `FantasySceneModule.cpp:75-79, 785-796`！
  - `KWorldSizeX = KWorldSizeZ = 512.0f`（世界坐标 `[-256, +256]`），而 `Terrain::SampleHeight`（`TerrainCdlod.h:333`）对越界点会 **clamp 到边缘高度**，所以相机飞过 `±256 m` 边缘后碰撞和草地仍能采到边缘高度、草继续铺满地面，但地形本身在 `±256 m` 外根本不存在！
  - **更严重的是第 2 个隐形 Bug（`TerrainCdlod.h:679` / `TerrainModule.cpp:940`）**：
    - `FantasyScene` 里 `FTerrainConfig` 的 `WorldSize = 512`，而 `TerrainCdlod.h:669` 做了 `NodeVisible(FrustumPlanes, MinX, MinHeight - Padding, MinZ, MaxX, MaxHeight + Padding, MaxZ)`，**看 `ITerrain.h:647` 与 `TerrainCdlod.h:540`**：
      - `TerrainExtractFrustumPlanes` 在 **Reverse-Z** 下：`OutPlanes[4] = R2`（这是 `z_clip >= 0` 即远平面），`OutPlanes[5] = R3 - R2`（这是 `z_clip <= w` 即近平面）；
      - 且在 `FantasyScene` 中，相机位于 `(-120, 62, -150)` 看向 `(30, 24, 72)`，**请检查 `FantasySceneModule.cpp` 的 `KFarZ` 和 `TerrainConfig.CullBoundsPadding` 以及 `TerrainModule.cpp:695` 的 `NodeHeightRange`**：
        - **致命 Bug 1**：看 `TerrainModule.cpp:686`（`TerrainCdlod.h:581-584`）：`NodeHeightRange` 计算每个节点高度范围时正确，但 **`FantasySceneModule.cpp:2408` 在 `Fantasy.Terrain` Pass 的 lambda 里，注意检查 `ViewProj` 和 `CameraPos` 是 `this->ViewProj`（最新）还是未更新，并且看 `TerrainModule.cpp:497-502` + `TerrainShaders.h:75`**！
        - **致命 Bug 2（看 `TerrainModule.cpp:805-806` & `TerrainShaders.h:84`）**：`Terrain` 的 `KWorldSizeX/Z = 512 m` 对 3A 幻想大世界太小（相机移动 100 m 就快到边缘，而草地和碰撞用 `LinearClamp` 在 `[-256, 256]` 外依然无限延伸！），并且 **`Terrain` 在 `FantasyScene` 中应该扩到 `1024 m × 1024 m`（或 `2048 m × 2048 m`，`513×513` 高度图）**，同时 **严格检查 `TerrainCdlod.h:655` 与 `ScratchNodes` 和 `SelectCdlodNodes` 在相机远离原点时的真实 patch 输出**！
        - **致命 Bug 3（请立刻检查！）**：看 `FantasySceneModule.cpp:1938` 和 `FantasySceneModule.cpp:2535`（`Foliage`）vs `TerrainModule.cpp:940`：
          - `Foliage` 默认的 `DensityMask` 采样器是 `LinearClamp`，在 `±256 m` 外边缘如果非 0，就会在地形边界外继续长满草！**必须在 `FoliageShaders.h` 和 `FoliageMath.h` 中对超出 `[ -WorldSize/2, +WorldSize/2 ]` 的草株直接裁剪丢弃（`abs(WorldXZ.x) > HalfX || abs(WorldXZ.y) > HalfZ` → `return`）**，并且 `FantasyScene` 将山谷地形扩大到 **`1024 m × 1024 m`**（`513×513` 高度图），相机自由飞行边界安全限制在地形内部（例如 `[-460, +460]`），同时请重点诊断 `Terrain` 在相机移动过程中是否发生了任何 **Frustum Culling 误剔 / CDLOD 节点被跳过 / Depth 截断**（请写一个临时/永久回归断言：把相机依次放到 `(0, 50, 0)`、`(200, 60, 200)`、`(-200, 60, -200)`、`(350, 80, -350)` 四个远端位置，断言 `SelectCdlodNodes` 均返回 `Count > 0` 且渲染出的画面地形像素占比 `> 20%`！）。
        - **还有一个高概率真凶请重点排查**：看 `TerrainShaders.h:75-78` 的 CDLOD 顶点 Morphing！
          ```glsl
          vec2 Grid = aLocalXZ * GridSize;
          vec2 Snapped = floor(Grid * 0.5 + 0.5) * 2.0;
          ```
          这没问题；再看 `FantasySceneModule.cpp:2408` —— **`Terrain` 的 `RecordTerrainPass` 被调用时，是在 `Setup` 阶段还是 `UpdateCamera` 之前？请检查 `Main.cpp` 每帧调用 `MoveFreeCamera` → `Scene->Tick` → `Render->BuildFrame` 的顺序，确认 `ViewProj` / `CameraPos` 传进 `Terrain` 的值没有停留在出生点！**
          - **抓到了！！立刻核实 `FantasySceneModule.cpp` 的 `RecordSkyAndTerrain` vs `UpdateCamera`**：在 `Main.cpp` 中，移动相机后有没有更新 `ViewProj` 和 `CameraPos`？或者 **`Terrain` 里的 `FTerrainModule::RecordTerrainPass` 是否在 `CreateTargets` / `Initialize` 时只调用了一次，或 `Terrain::SelectCdlodNodes` 的 `NodeVisible` 某条平面反了**？请执行器先 `read` `FantasySceneModule.cpp` 的 `Tick`、`MoveFreeCamera`、`UpdateCamera` 与 `TerrainCdlod.h` 完整排查，**必须复现“相机远离出生点时地形消失”的现象并彻底根除**！

---

### 问题 ③：画面像蒙了一层透明白膜（发灰发雾、无对比度！）
- **架构师已精确定位的 3 重叠加根因**：
  1. **罪魁祸首 1 — `GPUDriven` 做了二次 Gamma 编码（Double-Gamma！）**：
     - 看 `Plugins/GPUDriven/Private/GPUDrivenShaders.h:985`（以及 `:1344` VisResolve）：
       `oColor = vec4(pow(clamp(Linear, 0.0, 1.0), vec3(1.0 / 2.2)), ...);`
     - `GPUDriven` 把所有树木、岩石、浮空岛、拱门、尖塔都做了 **sRGB `pow(1/2.2)` 提亮** 后写入 HDR 目标 `HdrScene`（把原本暗部 `0.05` 直接拉成 `0.26` 灰白！），紧接着 `PostProcess` 又把这张已经 Gamma 提亮的图当成线性 HDR，**再做一次 AgX + `LinearToSrgb(1/2.2)`**！
     - 暗部经历了 **`pow(x, 1/4.84)`**，导致整个画面暗部发灰发白、完全像蒙了一层牛奶透明膜！
  2. **罪魁祸首 2 — `PostProcess` 自动曝光把天空压灰、把暗部拉白，且 `Vignette` / `Bloom` / `Fog` 叠加发灰**：
     - `FantasySceneRecipe.h:727`：`KeyValue = 0.105` + `AgX` 曲线把 `0.18` 压到 `0.133` + `Fog` 在 `Fantasy.AerialPerspective` 叠加了 `Froxel` 入散射（`AtmosphereShaders.h:332` `Inscatter = SunIlluminance(56!) * Phase + ...`，**56 倍太阳亮度直接乘进 Froxel 散射，哪怕雾密度很小也会在全屏加一层白茫茫的亮膜！**）！
     - 看 `AtmosphereShaders.h:332` 和 `Atmosphere/Public/Atmosphere/IAtmosphere.h:1014`：
       - `AtmosphereCompositeFog` 先把场景乘 `Froxel.a` 再加 **`Froxel.rgb`（由 `SunIlluminance = 56` 直接散射出来的极亮白雾！）**，紧接着**又叠加了一层 `AtmosphereApplyHeightFog`（二次加雾！）**！
       - **这就是整个画面像蒙了一层透明白膜的最直接原因！**
  3. **罪魁祸首 3 — `Terrain` 与 `Foliage` 的输出亮度与 `GPUDriven` 不在同一线性空间**：
     - `Foliage` 与 `GPUDriven` 输出的是 `[0,1]` clamp 甚至 sRGB-encoded 值，而 `Atmosphere` 天空与 Froxel 是 56 nit 物理 HDR！
- **精确根治方案**：
  1. **给 `GPUDriven` 增加线性 HDR 输出模式（零破坏既有测试！）**：
     - 在 `FGPUDrivenViewDesc`（`Plugins/GPUDriven/Public/GPUDriven/IGPUDriven.h`）末尾追加 `bool bLinearOutput = false;`（默认 `false` 保持 `RHIDemo` / `Scene3DDemo` / `AgentHost` 100% 不变）；
     - 当 `bLinearOutput == true` 时，`GPUDriven` 跳过 `pow(..., 1/2.2)` 和 `clamp(0,1)`，直接输出**纯线性物理 HDR**（同时给 `Material` 乘上可配 `SunIntensity` 并对 `PCGMaterial` 的 sRGB 编码 `Albedo` 贴图做 `pow(Albedo, 2.2)` 线性解码——记住 `IPCGMaterial.h:26` 明确写着 `PCGMaterial` 的 Albedo 是 sRGB-gamma 编码的，之前直接当线性乘又多提亮了一次！）；
     - 在 `FantasyScene` 中设 `View.bLinearOutput = true`！
  2. **彻底修正 `Atmosphere` 双重加雾与 Froxel 过曝白膜**：
     - 在 `FantasyScene` 中，把 `Atmosphere` 的 `Froxel` 散射强度控制在物理合理范围（或 `AtmosphereShaders.h:332` 对 `Inscatter` 乘物理散射反照率并防止 `AtmosphereCompositeFog` 对同一段距离叠加两次雾——如果 `Froxel` 已启用，近中景用 Froxel，或仅在 `Froxel.Far` 之外叠加高度雾，或者在 `FantasyScene` 把雾密度调到极清透的远景空气感 `FogBaseDensity = 0.00015f`, `StartDistance = 80.0f`，绝不让镜头前 50 m 内蒙白雾！）；
     - 检查 `PostProcess` 在 `FantasySceneRecipe.h` 中的曝光与色彩参数：改用**干净稳健的物理曝光（例如手动合适 EV 或合理的 `KeyValue = 0.18f`、`BloomThreshold = 1.6f`、`BloomIntensity = 0.04f`、`VignetteIntensity = 0.05f`、高对比度清透 ACES/AgX）**，彻底撕掉“透明白膜”，让蓝天湛蓝、草地翠绿、阴影深邃、阳光通透！

---

### 问题 ④：物体的背面也被方向光照亮了！（错误的光照）
- **架构师已精确定位的根因**：
  - 看 `Plugins/GPUDriven/Private/GPUDrivenModule.cpp:3744` & `GPUDrivenShaders.h:958-960` & `GPUDrivenShaders.h:844`：
    1. `GPUDriven` 管线 `Desc.CullMode = ERHICullMode::None`（双面绘制），但 **`GPUDriven` 的 `KFragmentShaderBody:958` 没有用 `gl_FrontFacing` 翻转双面法线**，而且最关键的是：
       - 检查 `KVertexShaderBody:844`：`vNormal = mat3(Inst.Model) * DecodeOctahedral(aNormal);` —— 若物体有**非均匀缩放**（`Scale = (1, 2, 1)`），`mat3(Inst.Model)` 会扭曲法线，必须用 `transpose(inverse(mat3(Inst.Model)))`（或 `adjugate`）！
       - **更致命的原因在 `FantasySceneModule.cpp` 和 `GPUDrivenShaders.h:983`**：
         - `GPUDrivenShaders.h:983` 写着 **`(0.22 + 0.78 * NdotL)`**，然后又做了 **`pow(0.22, 1/2.2) = 0.50`（背面亮度直接高达 50% 白！）**，再经 `PostProcess` 第二次 `pow(0.50, 1/2.2) = 0.73`！**背面直接变成 73% 亮，肉眼看起来完全像背面也在被太阳直射照亮！**
         - **还要检查 `PCGGeomNature.cpp` 生成的树、岩石、拱门、尖塔的绕序与法线方向**（是否部分子件法线朝内，导致背对太阳的面 `dot(N, L) > 0` 被当成受光面！请加自动化校验：对 6 类英雄资产的每个面检验外向法线，确保背对太阳的面 `dot(N, L) <= 0`！）。
    2. 看 `Plugins/GameEngine/WorldFX/Foliage/Private/FoliageShaders.h:385-398`：
       - `if (!gl_FrontFacing) N = -N;` + `0.45 + 0.55 * NdotL`（环境光基线 0.45 过高，拉平了明暗对比）。
    3. 看 `Plugins/GameEngine/WorldFX/Terrain/Private/TerrainShaders.h:131`：
       - `Luminance = 0.35 + 0.65 * NdotL`（同样背光面环境光基线偏高）。
- **精确根治方案**：
  1. `GPUDriven` 开启 `bLinearOutput = true` 后，环境光改为物理半球天光（`SkyAmbient = mix(GroundColor, SkyColor, N.y * 0.5 + 0.5) * 0.12`，**严格暗于直射光 8~10 倍**！），直射光严格使用 `max(dot(normalize(N), L), 0.0)`，且顶点着色器用法线矩阵 `inverse(transpose(mat3(Inst.Model)))`（对有旋转+非均匀缩放物体法线 100% 精确！）；同时检查并确保 `GPUDriven` 对封闭物体支持真实朝外法线，`NdotL == 0` 的背光面绝不加直射光；
  2. 核查 `PCGGeomNature.cpp` 全部 4 类生成器（`MakeTree / MakeRock / MakeFantasyArch / MakeFantasyTower`）的外向法线与三角形绕序，修掉任何朝内法线；
  3. `Terrain` 同样将背光面环境光与直射光对比度拉开（并接入真实阴影衰减！）。

---

### 问题 ⑤：阴影没生效，该被遮挡的地方正常受光！
- **架构师已精确定位的根因（100% 实锤！）**：
  - 看 `Projects/FantasyWorld/Plugins/FantasyScene/Private/FantasySceneModule.cpp:1895-1919`！
  - `FantasyScene` **只调用了 `Atmos->ComputeCsmCascades(...)` 算了 4 个矩阵，根本没有创建 CSM 阴影深度纹理，也没有渲染任何一趟阴影深度 Pass，更没有把阴影贴图绑定给 `Terrain` 和 `GPUDriven` 去采样！**
  - `AtmosFrame.ShadowMap` 是空的无效句柄 `{}`，所以全场景 **0 阴影**！
- **精确工业 3A 根治方案（真正把实时阴影全链路接通！）**：
  1. **在 `FantasyScene` 创建真实阴影深度图（`ShadowAtlas`，例如 `2048×2048` `D32_SFloat`，2×2 存放 4 级 CSM，或单张高质量 `2048×2048` 覆盖核心山谷 + 级联）**——**推荐直接建 4 级 `2048×2048`（4 个 `1024×1024` 视口 tile 拼进 1 张 `2048×2048` 2×2 Atlas，与 `Atmosphere` 已经写好的 `AtmosphereShadowAtlasUv` + `AtmosphereCsmShadow` 9-Tap 泊松 PCF 100% 匹配！）**：
     - 并在 `Setup` 阶段新增 **`Fantasy.ShadowMap` RDG Pass**：
       - 对每级联 `c = 0..3`（或对主阴影范围），用 `Terrain->RecordTerrainDepthPass`（已支持 `ERHICompareOp::LessOrEqual` + `ClearDepth = 1.0` + `bDepthBias = true` 匹配正交 CSM！）把山体地形写入对应 tile；
       - 同时把 `GPUDriven` 的全部 PCG 英雄建筑/古树/浮空岛/岩石也投射进阴影贴图（**复用 `GPUDriven` 已有的 `bDepthOnly / PositionOnly` 8 B 单流深度视图！** 注意给 `FGPUDrivenViewDesc` 增加可选 `bool bStandardDepthCompare = false;` + `bool bDepthBias = false;` 供标准 `[0,1]` 正交 CSM 使用，默认 `false` 保持 Reverse-Z 零回归！）；
       - 把渲染完成的真实 `ShadowAtlas` 传给 `AtmosFrame.ShadowMap`（连 Froxel 体积雾也能立刻出真实丁达尔光柱！）。
  2. **让 `Terrain` 和 `GPUDriven` 真正采样 `ShadowAtlas` 产生清晰柔和的实时阴影！**：
     - **`Terrain`**：在 `FTerrainDrawDesc` 末尾追加可选阴影输入（`FRHITextureHandle ShadowAtlas{}` + `FMat4 ShadowViewProj[4]` + `FVec4 ShadowSplits[4]` + `uint32_t ShadowCascadeCount = 0`，默认 0/无效句柄 100% 保持既有 `P4.4` 测试不变！）；当 `ShadowAtlas.IsValid()` 时，在 `Terrain` FS 中采样 9-Tap PCF 软阴影调制太阳直射光（`Direct = NdotL * Shadow`），使山峰背面、圣塔/拱门/古树/浮空岛在地面投下清晰真实的阴影！
     - **`GPUDriven`**：在 `FGPUDrivenViewDesc` 末尾追加可选 `FRHITextureHandle ShadowAtlas{}` + `FMat4 ShadowViewProj`（或 4 级 CSM UBO），当有效时在 `GPUDriven` FS 中采样 PCF 阴影，实现**物体之间互相投射阴影**（浮空岛在地面和树冠投下大阴影、拱门柱子互相投影、树冠层层叠影！）！
  3. **硬核阴影真机验收断言（在 `FantasyWorld` 中加入）**：
     - 验证 `ShadowAtlas` 非全 1.0（确实光栅化了地形与 PCG 建筑的阴影深度）；
     - 对比开启阴影 vs 关闭阴影（或检查塔/浮空岛下方阴影区像素亮度），断言阴影区明显暗于相邻直射受光区！

---

### 问题 ⑥：体积云在相机移动时在屏幕上留下残影，几帧后才收敛
- **架构师已精确定位的 100% 实锤根因**：
  - 看 `Projects/FantasyWorld/Plugins/FantasyScene/Private/FantasySceneModule.cpp:1882-1883`！
    ```cpp
    ViewProj     = Proj * View;
    PrevViewProj = ViewProj;   // <--- 致命 BUG！！！直接把 PrevViewProj 覆盖成了本帧 ViewProj！！
    ```
  - 因为 `PrevViewProj` 永远等于本帧 `ViewProj`，`CloudReproject` 用本帧矩阵做“上一帧重投影” → 算出来的 `PrevUv` 永远等于当前屏幕 `Uv`（**0 运动补偿！**）！相机一动，15/16 的像素全从旧历史图的原地硬抄旧像素，必然在屏幕上拖出严重残影，直到 16 帧 Bayer 轮询全刷一遍才收敛！
  - **另外还有第 2 处隐蔽瑕疵（`VolumetricCloudShaders.h:571`）**：
    - `CloudReproject` 使用了固定 `KCloudHistoryDistance = 4000.0`，当相机大幅平移或旋转且旧像素投影出屏幕外（`PrevUv` 超出 `[0,1]`）或上一帧是遮挡几何（深度突变，例如山峰移开露出了新天空！）时，**不应该盲目 clamp 采样边缘旧像素，而应当直接当帧 `CloudMarch` 刷新该 disoccluded 像素！**
- **精确根治方案**：
  1. **`FantasySceneModule.cpp:1882-1883`**：
     - 在覆盖 `ViewProj` **之前**先保存上一帧矩阵：`PrevViewProj = bHasPrevViewProj ? ViewProj : NewViewProj; ViewProj = NewViewProj; bHasPrevViewProj = true;`（且切机位 `SetCameraPreset` 时置 `bInvalidateCloudHistory = true`，让下一帧单帧全分辨率刷新避免切机位闪影！）；
  2. **`VolumetricCloudShaders.h` (`CloudReproject` & `main`)**：
     - 将真实云层高度交点距离（而非写死 4000 m）用于重投影：`Ray` 与云层中层高度求交得真实 `HitPos`，再用 `PrevViewProj * vec4(HitPos, 1.0)` 算精确 `PrevUv`；
     - **越界 / 遮挡失效即刻重算（Disocclusion Rejection）**：如果 `PrevClip.w <= 0` 或 `PrevUv` 落在 `[0, 1]` 之外（相机旋转刚转进屏幕的新区域！），**直接调用 `CloudMarch` 当帧现算，绝不拿屏幕边缘残影拉伸糊弄！**
     - 对本帧非天空像素（`SceneDepthValue > 0`），直接输出 `vec4(0.0)` 防止云层残影留在移过的山体像素上！
  3. **新增相机快速旋转残影回归断言**：连续两帧旋转相机 15°，验证 `PrevViewProj != ViewProj` 且新转入边缘区域无拖尾残影！

---

### 问题 ① + ⑦：水体像透明塑料膜、没有岸边白沫、没有水深能见度降低、没有反射效果！
- **架构师已精确定位的 4 重实锤根因**：
  1. **为何“没有岸边白沫”？**
     - 看 `FantasySceneModule.cpp:1318-1319`：`WaterConfig.FoamDepth = 0.40f; WaterConfig.FoamIntensity = 0.12f;`！上次为了防干地泛白把泡沫强度压到了几乎看不见的 **`0.12`**，宽仅 `0.40 m`！现在干地已经被 `if (SceneDepthValue >= gl_FragCoord.z) discard;` 100% 剔除了，完全可以恢复饱满清晰的工业级岸边浪花白沫（`FoamDepth = 1.6f`、`FoamIntensity = 0.92f`）！
  2. **为何“没有水深能见度降低，像透明塑料膜”？**
     - 看 `WaterShaders.h:162-164`：`WaterDepth` 按垂直高度差算没问题，但请核查 **`WaterConfig.AbsorptionRGB` 和 `WaterConfig.ScatterColor`** 以及**视线穿透水体的真实斜程距离 `OpticalPath = length(SceneWorld - vWorldPosition)`**！
       - 用垂直高度差 `WaterY - SceneWorld.y` 时，低角度远眺浅湖（水深 1.5 m，斜程 8 m）仍被当成 1.5 m，完全看不出浑浊/能见度随水深骤降！
       - 工业正解：用**真实水下视线路径长度 `ViewWaterDist = length(SceneWorld - vWorldPosition)`**（与垂直深度结合：`EffectiveDepth = mix(WaterDepth, ViewWaterDist, 0.55)`）驱动 Beer-Lambert 吸收 `exp(-Absorption * EffectiveDepth)`，同时调高物理吸收系数（如 `AbsorptionRGB = { 0.85f, 0.32f, 0.18f }`，`ScatterColor = { 0.02f, 0.11f, 0.16f }`），让：
         - **0–0.8 m 极浅水**：清澈见底 + 亮白岸边浪沫 + 明亮水底焦散；
         - **1.5–4 m 中浅水**：逐渐泛出翡翠青绿，水底岩石开始模糊半隐；
         - **>5 m 深水区**：水底彻底不可见，呈现幽深清透的宝石蓝绿深水质感！
     - 同时把 `WaterShaders.h:212` 的 `clamp(Color, 0.0, 1.0)` 去掉（或仅 clamp 下界 `max(Color, 0.0)`），让太阳水波高光可以输出真实 HDR 闪耀（触发柔和 Bloom），不再灰死！
  3. **为何“水体没有反射效果”？**
     - 看 `FantasySceneModule.cpp:2345` + `WaterShaders.h:196-199` + `WaterModule.cpp:386`：
       - **第 1 个致命原因**：`WaterConfig.F0 = 0.02f`（默认值），从高处俯视湖面（`vista` 机位俯角 30°–50°）时，纯 Schlick 菲涅尔 `(1 - NdotV)^5` 只有 **`0.02 ~ 0.04`（反射占比仅 2%–4%，肉眼几乎完全看不到反射！）**，且 `SkyDome` 的天顶颜色是暗蓝 `(0.07, 0.21, 0.56)`（线性太暗），反射进去几乎是黑的！
       - **第 2 个致命原因**：**没有屏幕空间山体/圣塔/云层倒影（SSR）！** 只采纯渐变天空 Cube 时，湖面上根本看不到对岸高山、圣塔、浮空岛和白云的倒影，所以看起来就像一块单调塑料片！
     - **工业 3A 根治方案**：
       - 在 `WaterShaders.h` 中加入**高效屏幕空间平面/光线步进倒影（Screen-Space Reflection over `uSceneColor + uSceneDepth`！）**：
         - 沿反射向量 `Reflected = reflect(-ToEye, N)` 从 `vWorldPosition` 在世界空间步进 16–24 步（带距离递增步长），每步投影回屏幕 UV 对比 Reverse-Z `uSceneDepth`；
         - 命中对岸山体、圣塔、古树、浮空岛时，采样 `uSceneColor` 得到**真实的山峰与建筑倒影**（带屏幕边缘平滑淡出，未命中或越界时无缝回退采样亮度匹配的 `uSkyCube` 天空与云层反射！）；
       - 适当提升水体镜面感知反射（例如 `F0 = 0.04` + 微调波浪法线倾角 + 提高 `SkyCube` 与真实大气天空的亮度匹配），让湖面既有**清晰摇曳的山影/塔影/天光倒影**，又有**随水深渐变消隐的透明度**和**清晰拍岸的白色泡沫**！
     - **零破坏兼容性**：SSR 复用 `Water` 已经绑定的 `uSceneColor`（binding 4）和 `uSceneDepth`（binding 5），**零新增绑定槽位**，HighEnd & Mobile 1.1 双档通用，且 `P4.5` 全部既有断言保持 100% 通过！

---

## 三、本机验收清单（执行器必须全部亲跑）

1. `cmake --build --preset runtime-release --target Terrain Water VolumetricCloud GPUDriven Atmosphere PostProcess FantasyWorld MahoSandbox MahoRHIDemo --parallel`（0 error / 0 warning）
2. `cmake --build --preset runtime-shipping --target Terrain Water VolumetricCloud GPUDriven Atmosphere PostProcess FantasyWorld MahoSandbox MahoRHIDemo --parallel`（0 error / 0 warning）
3. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`）
4. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validation 0/0`，无 `reclaimed`）
5. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validation 0/0`，无 `reclaimed`）
6. `build\runtime\bin\Release\FantasyWorld.exe --headless --frames=12 --width=960 --height=540 --capture=build\runtime\bin\Release\Saved\FantasyWorld\fix7_vista.ppm`：
   - 必须通过以下全部新增实机硬断言：
     - **地形远端可见断言**：4 个远端机位（含飞离出生点 250 m+）`Terrain` 均输出足够 CDLOD patch 且画面有真实地形渲染；
     - **阴影生效断言**：`ShadowAtlas` 非全 1.0，阴影区亮度显著低于相邻直射受光区；
     - **背光面对比断言**：物体背光面显著暗于受光面（不再被方向光或二次 Gamma 拉白）；
     - **水体反射/水深/白沫断言**：湖面存在明显岸边白沫、深水区不透明蓝绿吸收与可见反射色；
     - **体积云无残影断言**：相机大幅转动时 `PrevViewProj != ViewProj` 且新露像素实时重算无拖影；
     - `exit=0, failures=0, validationErrors=0, validationWarnings=0`, **0 leaked handles**！
7. `build\runtime\bin\Release\FantasyWorld.exe --headless --tour --frames=18 --width=640 --height=360`（`exit=0, failures=0, validation 0/0`）
8. `build\runtime\bin\Release\FantasyWorld.exe --headless --frames=6 --width=640 --height=360 --feature-level=mobile`（`exit=0, failures=0, validation 0/0`）
9. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=10`（`failures=0 validation 0/0`）
10. `git diff --stat -- Engine/ Plugins/RHI/ Plugins/Render/ Plugins/Asset/ Projects/DefaultGame/ Projects/JimaoGame/` 为空。
