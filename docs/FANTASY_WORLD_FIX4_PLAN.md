# 幻想风演示项目实机体验 4 项问题精准修复单

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `a25163a`（`Projects/FantasyWorld` 已提交）

---

## 硬性红线
1. **严禁修改 `Engine/`、`Plugins/RHI/`、`Plugins/Render/`、`Plugins/Asset/`、`Projects/DefaultGame/`、`Projects/JimaoGame/`**。
2. **严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL 文件**，全部使用 `edit` 或 `write` 工具。
3. **不要执行 `git commit`**（留给架构师验收后提交）。
4. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**，**`MahoSandbox` 与 `MahoRHIDemo` 全部既有断言（含 `P4.5 Water` 与 `P4.6 Foliage`）必须 100% 继续通过！**

---

## 4 项问题精确根因与修复规范

### 问题 ①：左右完全相反（按 A 往右、按 D 往左，鼠标左右转视角也反）
- **根因**：
  - 引擎 `FMat4::LookAt`（`Plugins/Math/Public/Math/IMath.h:473-490`）使用 `Side = Forward.Cross(Up)` 作为屏幕 `+X`（右方向）。当 `Forward = (0,0,+1)` 时，屏幕右方向是 `(-1, 0, 0)`。
  - `Projects/FantasyWorld/Plugins/FantasyScene/Private/FantasySceneModule.cpp:1806-1808` 手写了 `Right{ cos(FreeYaw), 0, -sin(FreeYaw) }`，恰好等于 **`-Side`（屏幕左方向）**！
  - 同时 `dForward/dYaw = (cos(FreeYaw), 0, -sin(FreeYaw)) = -Right`，导致鼠标向右移动（`MouseDeltaX > 0` → `YawDelta > 0`）使视角向屏幕**左**转！
- **精确修复**：
  1. 在 `FantasySceneModule.cpp::MoveFreeCamera` 中：
     - `FreeYaw -= YawDeltaRadians;`（鼠标右移 `YawDelta > 0` → 视线精确向右偏转！）；
     - `const FVec3 Right = Forward.Cross(FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();`（与 `LookAt` 的 `Side` 100% 同源，保证 `D` 永远朝屏幕右移动、`A` 永远朝屏幕左移动！注意退化兜底 `FVec3{ 1, 0, 0 }`）；
     - `const FVec3 Up = Right.Cross(Forward).Normalized();`（或用世界 `FVec3{ 0.0f, 1.0f, 0.0f }` 做 `Q/E` 垂直升降，更符合 3D 编辑器漫游手感）。
  2. 在 `Projects/FantasyWorld/App/FantasyWorld/Private/Main.cpp:631`：
     - 允许**不锁定光标时也能直接按 `WASD + QE` 移动相机**（鼠标环视仍然只在右键按住或 `Tab` 锁定光标时生效），提升交互流畅度！
  3. **新增数学方向断言**（在 `FantasyWorld` 或 `FantasyScene` 校验）：当 `LocalMove = {+1, 0, 0}`（按 `D`）时，新位置投影到屏幕的 NDC `x` 严格 `> 0`（屏幕右侧）；当 `YawDelta > 0`（鼠标右移）时，新 `Forward` 与屏幕右向量 `CameraRight` 的点积严格 `> 0`！

### 问题 ②：画面偏黄昏土黄色色调 → 默认切换为清透白光（晴朗日光）
- **根因**：
  - 默认 `TimePreset` 为 `golden`（16° 低太阳 + `{118, 92, 64}` 橘黄太阳光 + `5880K` 暖黄白平衡 + 暖黄 Gain `{1.07, 1.01, 0.93}` + 暖黄 Lift `{0.012, 0.005, -0.006}`），加上低视角雾效导致整幅画面泛土黄。
- **精确修复**：
  1. **`Projects/FantasyWorld/Plugins/FantasyScene/Public/FantasyScene/IFantasyScene.h`** 与 **`Projects/FantasyWorld/App/FantasyWorld/Private/Main.cpp`**：
     - 将默认 `TimePreset` 改为 **`EFantasyTimePreset::Noon`**（清透白光晴朗日光，命令行未传 `--time` 时默认为 `noon`；仍支持 `--time=golden|noon|twilight` 与 `T` 键循环切换！）。
  2. **`Projects/FantasyWorld/Plugins/FantasyScene/Private/FantasySceneRecipe.h`**：
     - 精调 **`noon`（默认白光晴日）**：
       - 纯净日光白光：`SunIlluminance = { 56.0f, 55.5f, 54.0f }`（洁净白光，无黄偏色）、太阳高度角 ~52°（有漂亮立体侧逆光投影，又不泛黄昏黄）、`ColorTemp = 6500.0f`（严格中性白平衡 `(1,1,1)`）、`Lift = {0,0,0}`、`Gain = {1.0f, 1.0f, 1.0f}`、清透浅蓝空气透视（`FogBaseDensity` 调轻至 `0.00055f`，避免整屏灰蒙蒙）、湛蓝天空与清爽翠绿草地；
     - 同步精调 **`golden`**（按 `T` 切到晨光时）：去掉浑浊土黄（Lift 归零，白平衡拉回 `6300K`，降低雾浓度，改为通透清亮晨光而不是泥黄色）。

### 问题 ③：水体和草的位置不是固定的，跟着相机走！
- **根因 A（草地跟着相机走）**：
  - `Plugins/GameEngine/WorldFX/Foliage/Private/FoliageShaders.h:91-94` 和 `FoliageMath.h` 中：
    - `uGen.uGrid.xy` 直接用了未对齐的连续 `CameraPos.xz`，且 `TextureSeed` 哈希了局部线程索引 `Cell.xy (0..N-1)` 而非**世界整数晶格坐标**！所以相机每移动一点，所有草株坐标和随机抖动都粘着相机整体平移！
- **修复 A（`Plugins/GameEngine/WorldFX/Foliage/`，必须同步修 GPU Shader 和 CPU 回退！）**：
  - 在 `FoliageShaders.h` (`BuildGenerateGlsl`) 和 `FoliageMath.h` (`GenerateBladesCpu` / `FoliageCellCenter`) 中，将每层网格改为 **World-Space Snapped Cell Hashing**：
    ```glsl
    // Snap layer grid origin to integer WORLD lattice cells so every grass blade stays
    // 100% anchored to world coordinates regardless of camera motion!
    float Spacing = max(uGen.uGrid.z, 1.0e-3);
    ivec2 CenterCell = ivec2(floor(uGen.uGrid.xy / Spacing));
    ivec2 WorldCell  = CenterCell + Cell - (uGen.uLayer.yz / 2);
    vec2  Lattice    = (vec2(WorldCell) + vec2(0.5)) * Spacing;
    // Hash using WORLD cell coordinates (not local thread Cell.xy!) so each blade's jitter,
    // yaw, scale, tint, and density decision never shift or pop as the camera moves!
    vec3 TextureSeed = vec3(float(WorldCell.x), float(WorldCell.y), float(uGen.uLayer.w & 0xFFFF));
    vec3 JitterHash  = FoliageHash3(TextureSeed);
    vec2 WorldXZ     = Lattice + (JitterHash.xy - vec2(0.5)) * 2.0 * uGen.uGrid.w * Spacing;
    ```
  - **同步更新 `FoliageMath.h` 的 `GenerateBladesCpu` 与 `IFoliage.h` 的 `FoliageCellCenter` / 注释**，保证 HighEnd GPU 与 Mobile CPU 回退给出完全一致的固定世界坐标！
  - **验证既有 `MahoSandbox::TestFoliagePlugin` 与 `MahoRHIDemo P4.6`**：确保所有既有断言全绿，并在 `MahoSandbox` 新增一条**抗滑移硬断言**：相机平移 `0.13 m` 与 `1.37 m` 后，重算草海布局，凡在共同重叠区域内的草株世界坐标 `(x, z)` **100% 精确重合（0 像素/0 毫米滑移）**！

- **根因 B（水体跟着相机走）**：
  - `Plugins/GameEngine/WorldFX/Water/Private/WaterShaders.h:61` 写死了 `BaseXZ = uWater.uCameraPosition.xz + (Local - 0.5) * WorldSize`，导致水面网格边界和顶点跟着相机跑！
- **修复 B（`Plugins/GameEngine/WorldFX/Water/` + `FantasyScene`）**：
  - 在 `FWaterDrawDesc`（`Plugins/GameEngine/WorldFX/Water/Public/Water/IWater.h`）末尾追加可选字段（默认值保持向后兼容）：
    ```cpp
    /// @brief When `true`, the water mesh is anchored at `MeshCenterXZ` in WORLD space (for lakes,
    ///        rivers, valleys — never follows the camera!). When `false`, the ocean patch follows the
    ///        camera SNAPPED to integer grid cells so vertices never swim.
    bool  bAnchorMeshToWorld = false;
    FVec2 MeshCenterXZ{ 0.0f, 0.0f };
    ```
  - 将 `MeshCenterXZ` 传入 `FWaterPassPush::uMeshParams.zw`（原本 `z / w reserved`，零扩张结构！）：
    - 当 `bAnchorMeshToWorld == true`：`WaterModule.cpp` 把 `uMeshParams.zw = MeshCenterXZ`；
    - 当 `bAnchorMeshToWorld == false`：`WaterModule.cpp` 把相机中心按单个格距 `CellSize = MeshWorldSize / Grid` 做整数对齐 `floor(CameraPos.xz / CellSize) * CellSize` 写进 `uMeshParams.zw`（既跟随相机做无限海面，又绝不产生顶点游泳！）；
    - `WaterShaders.h` VS 统一改用 `vec2 BaseXZ = uPush.uMeshParams.zw + (Local - vec2(0.5)) * max(uPush.uMeshParams.y, 1.0);`！
  - 在 `FantasySceneModule.cpp` 中：对山谷湖泊设置 `WaterConfig.MeshWorldSize = 512.0f`（完整覆盖整个山谷湖盆），`Desc.bAnchorMeshToWorld = true`、`Desc.MeshCenterXZ = FVec2{ 0.0f, 0.0f }`！水面彻底钉死在山谷世界坐标里，绝不跟相机走！

### 问题 ④：水体没有被山体正常遮挡，总是混合到最终颜色上（连带修草地遮挡！）
- **根因**：
  1. `WaterShaders.h` FS 虽然采样了 `uSceneDepth`，却**从未对 `SceneDepthValue >= gl_FragCoord.z` 做剔除**！当山体/树木/建筑挡在水面前面时，由于 `Fantasy.Water` 绑的是清空的 `EffectDepthHandle`，硬件深度测试 100% 放行，FS 又把 `WaterDepth` 钳为 `0`，导致干地和山峰全被覆盖了一层白色泡沫与天空反射！
  2. `Fantasy.Foliage` 也错误地绑了清空的 `EffectDepthHandle`，没有用真正的 `SceneDepth` 做深度测试，草会穿模画在石头和建筑前面，且放在 `AerialPerspective` 之后吃不到远景雾效。
- **精确修复**：
  1. **`Plugins/GameEngine/WorldFX/Water/Private/WaterShaders.h`**（Fragment Shader 开头，读取 `SceneDepthValue` 后立刻执行）：
     ```glsl
     // Reverse-Z occlusion against the opaque scene depth (near == 1.0, far == 0.0):
     // Any opaque geometry (mountain, shore, rock, tree, building) at or in front of this
     // water surface fragment has SceneDepthValue >= gl_FragCoord.z and MUST occlude the water!
     if (SceneDepthValue >= gl_FragCoord.z)
     {
       discard;
     }
     ```
     - 同时把 `WaterDepth` 仅针对水下像素计算（通过上句 `discard` 后，能存活下来的像素必然位于山体/水底前方，且若是天空背景 `SceneDepthValue == 0.0` 则 `WaterDepth` 为最大深度，真实呈现湖面与远景交界；而在干地/山体上因为 `SceneDepthValue >= gl_FragCoord.z` 已被 100% `discard`，绝不会把一滴水或泡沫刷到山体上！）。
     - **检查 `RHIDemo P4.5` 兼容性**：在 `P4.5` 中，倾斜水底的深度位于水面之下（Reverse-Z 下 `SceneDepthValue < gl_FragCoord.z`），所以水面像素全部通过 `if (SceneDepthValue >= gl_FragCoord.z) discard;`！同时在 `P4.5` 中新增一条**山体遮挡反证**：在水面前方放一块高于水面的陆地/山丘，断言陆地像素 **100% 保持陆地原色、不被水体混合覆盖**！
  2. **`Projects/FantasyWorld/Plugins/FantasyScene/Private/FantasySceneModule.cpp`**：
     - 将 **`Fantasy.Foliage` 移到 `Fantasy.AerialPerspective` 之前**（画进 `HdrScene` + 真正的 **`SceneDepth`**, `bClearColor = false`, `bClearDepth = false`），这样：
       - 草地与地形、岩石、树干、建筑共享同一张硬件 Reverse-Z `SceneDepth`，**绝不穿模画在山石/建筑前面**！
       - 远处的草地也能自然经过 `Fantasy.AerialPerspective` 融入远景空气透视！
     - `Fantasy.Water` 保持读取完整的 `SceneDepth`（包含地形 + 建筑 + 草地）并通过上面的 `if (SceneDepthValue >= gl_FragCoord.z) discard;` 实现像素级精确山体/地物遮挡！

---

## 本机验收清单（执行器必须全部亲跑）

1. `cmake --build --preset runtime-release --target Water Foliage FantasyWorld MahoSandbox MahoRHIDemo --parallel`（0 error / 0 warning）
2. `cmake --build --preset runtime-shipping --target Water Foliage FantasyWorld MahoSandbox MahoRHIDemo --parallel`（0 error / 0 warning）
3. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`，包含新增的草地世界坐标抗滑移断言）
4. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`，含 `P4.5` 水体山体遮挡反证 + `P4.6` 草地）
5. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
6. `build\runtime\bin\Release\FantasyWorld.exe --headless --frames=12 --width=960 --height=540 --capture=build\runtime\bin\Release\Saved\FantasyWorld\daylight_vista.ppm`（**默认不再传 `--time`，验证默认就是清透白光 `noon`、左右控制自检全过、水体被山体精确遮挡、草/水锚定世界坐标、`validation 0/0`、0 leaked handles**！）
7. `build\runtime\bin\Release\FantasyWorld.exe --headless --tour --frames=18 --width=640 --height=360`（`exit=0, failures=0, validation 0/0`）
8. `build\runtime\bin\Release\FantasyWorld.exe --headless --frames=6 --width=640 --height=360 --feature-level=mobile`（`exit=0, failures=0, validation 0/0`）
9. `git diff --stat -- Engine/ Plugins/RHI/ Plugins/Render/ Plugins/Asset/ Projects/DefaultGame/ Projects/JimaoGame/` 为空。
