# 幻想风独立演示场景项目执行单：`Projects/FantasyWorld/`（`FantasyWorld.exe`）

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `e8b6bfb`（M1–M4 全部 16 大引擎机制插件均已验收提交）

---

## 一、项目定位与架构红线（与 `Projects/JimaoGame` 完全同级、彻底独立！）

新建第 3 个完全独立的项目目录 **`Projects/FantasyWorld/`**，作为 Maho 引擎 3A 幻想风全管线（M1–M4 + 6 大底座）的**实景可交互、可无头多机位截图的独立演示项目**：

```
Projects/FantasyWorld/
├── CMakeLists.txt
├── Plugins/
│   ├── CMakeLists.txt
│   └── FantasyScene/                  # 匿名项目插件 FantasyScene.dll（世界构建、资产配方、全栈渲染调度、自由/轨道相机、昼夜控制）
│       ├── CMakeLists.txt
│       ├── Public/FantasyScene/IFantasyScene.h
│       └── Private/
│           ├── FantasySceneRecipe.h   # 幻想世界地理/建筑/生态/光影配方（零手工模型，100% PCG）
│           └── FantasySceneModule.cpp # IModule + IFantasySceneService + Setup/PostProcess IRenderFeature
└── App/
    ├── CMakeLists.txt
    └── FantasyWorld/                  # 极薄宿主可执行文件 FantasyWorld.exe
        ├── CMakeLists.txt
        ├── Config/FantasyWorld.ini
        └── Private/Main.cpp           # 窗口/无头模式、WASD+鼠标自由飞翔、1-4 机位预设、T 昼夜切换、自动截图 PPM/PNG
```

### 硬性架构红线（违反任一条直接判定 FAIL）
1. **`Engine/`、`Plugins/`、`Projects/DefaultGame/`、`Projects/JimaoGame/` 零改动**：
   - 唯一允许修改的既有文件只有根目录 `CMakeLists.txt`（在 `add_subdirectory(Projects/JimaoGame)` 后追加 `add_subdirectory(Projects/FantasyWorld)`）！
2. **与 `DefaultGame` 和 `JimaoGame` 彻底解耦**：
   - `Projects/FantasyWorld` **严禁** `#include` 任何 `DefaultGame` 或 `JimaoGame` 头文件，也**严禁**依赖 `StandardAssets` / `RenderKit` / `MeshFeature` / `JimaoRender`！
   - 所有引擎能力 100% 通过 `Plugins/` 的纯头文件 `*.Interfaces` + 运行期 `Maho::GetService<T>()` 匿名解析！
   - `dumpbin /DEPENDENTS FantasyScene.dll` 必须只有 `MahoCore.dll + CRT + KERNEL32.dll`；
   - `dumpbin /DEPENDENTS FantasyWorld.exe` 必须只有 `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / CMake 文件**！全部使用 `edit` 或 `write` 工具。
4. **Reverse-Z 深度契约**、**0 Error / 0 Warning（`/W4`）**、**0 Vulkan Validation Error / Warning**、**0 泄漏 GPU 句柄**。
5. **不要执行 `git commit`**（留给架构师独立验收后提交）。

---

## 二、幻想风场景美术构图与全管线接入规格（工业 3A 展示级，绝不做简陋测试方块！）

### 1. 世界地理与艺术配方（`FantasySceneRecipe.h` — 100% PCG，0 外部手工模型）
打造一座**“晨光浮岛圣域湖谷（Dawn Sanctuary Valley）”**幻想世界：
- **地形（`Terrain` — 512 m × 512 m，257×257 高度场，高度 110 m，8 层 Height-Lerp + 陡坡 Triplanar + `VirtualTexture` RVT 烘焙）**：
  - 中央开阔的**翡翠浅湖**（水面高度 `WaterY = 18.0 m`，湖岸平缓带沙滩/青草过渡，远端层叠耸立的幻想山脉与陡峭岩壁，高海拔山脊覆积雪）；
  - 8 材质层配色调成**手绘原画质感**：翠绿暖草、湿润深青苔、冷灰蓝层积悬崖岩壁、金黄花海草坡、柔暖湖岸沙、高海拔微蓝积雪、古道鹅卵石、深林腐殖土。
- **6 类 PCG 英雄资产（全部经 `PCGGeom` 生成 → `PCGScatter::BakePcgMeshToDisk` 烘焙成分页 `NanoMesh` + `MeshSDF` `.masset` 写入 VFS `/Game/Cooked/` → 注册进 `GPUDriven` + `SpatialAccel` TLAS！）**：
  1. **`SanctuarySpire`（远景/湖畔幻想主圣塔）**：`MakeFantasyTower` 高耸曲面瓦片尖顶 + 悬挑木构 + 拱窗凹龛，矗立在湖畔高台作为视觉焦点；
  2. **`GrandArchway`（湖岸古石遗迹拱门）**：`MakeFantasyArch`（哥特尖拱 `PointedGothic` + 突出楔石）横跨通往圣塔的古石道，同时将其 `MeshSDF` 载入 `VoxelSDF` 稀疏体素用于粒子真实碰撞；
  3. **`FloatingSanctuaryIsland`（空中巨型浮空岩岛 × 3）**：`MakeRock(bFloatingIsland=true)` 悬浮在湖谷上空 `Y = 85..120 m`，岛顶种上古树与迷你尖塔（幻想风标志性视觉奇观！）；
  4. **`AncientCanopyTree`（幻想巨冠古树，2 种不同 Seed 变体）**：`MakeTree`（带 Root Flare + 丰富枝干 + 冠层 AO 顶点色）；
  5. **`MossyBoulder`（青苔巨岩，2 种不同 Seed 变体）**：`MakeRock`（Voronoi 削面 + 顶面苔藓权重）；
  6. **`WaystonePillar`（古道石碑/界柱）**：`MakeBeveledBox` + 倒角石柱，沿古道两侧排布引导视线指向圣塔。
- **真实 PBR 材质（`PCGMaterial` GPU 256² 烘焙 → 注册进 `GPUDriven` Bindless Material Registry！）**：
  - 烘焙 `ancient_bark`、`lush_grass`、`mossy_rock`、`cliff_stone`、`cobble_stone`、`roof_shingle`、`fantasy_sand`、`snow_drift` 8 套自然/古建 PBR 纹理，不同 PCG 资产与部位绑定对应真实 Bindless Albedo 贴图 + 暖/冷色调 Tint，告别纯色白模！
- **生态散布（`PCGScatter::ScatterWorld`）**：
  - 沿湖岸到圣塔铺设一条弯曲的 **古道排斥样条（`ExclusionSpline`，半宽 5 m）**，确保路上绝对不长树不拦路；
  - 4 层蓝噪声生态规则：古树森林（距水 > 4 m、坡度 < 28°、间距 11 m 主导层）→ 林下灌木/矮岩（受大树林下增强）→ 湖岸青苔巨石（贴近水边）→ 远处山脊岩石，总计 ~400–600 个生态物体 + 英雄地标，展开成数万个 `NanoMesh` Cluster 由 `GPUDriven + SpatialAccel TLAS` 实时视锥/LOD/HZB 剔除！
- **全栈氛围与动态世界效果（一帧不漏全部真实跑起来！）**：
  1. **`Atmosphere`**：支持 **3 套一键切换的幻想时刻预设**（按 `T` 键或 `--time=golden|noon|twilight`）：
     - **`golden`（默认：幻想黄金晨光）**：低角度暖金太阳（仰角 ~16°），暖金地平线 + 臭氧通透青蓝高空 + 逆光金色空气透视 + 80×45×64 Froxel 3D 体积雾 + 4 级 CSM；
     - **`noon`（晴朗正午）**：高角度明朗日光 + 湛蓝天穹 + 清透远景空气感；
     - **`twilight`（幻想紫青黄昏）**：极低落日 + 粉紫/青蓝渐变天际线 + 浓郁暖金辉光；
  2. **`SurfaceCache`**：按当前时刻烘焙原生 `TextureCube` 天空反射与 9 系数 L2 SH，实时喂给 `Water` 反射！
  3. **`Terrain`**：CDLOD 实时渲染 + RVT 物理页按需烘焙；
  4. **`GPUDriven` + `SpatialAccel`**：渲染全部 PCG 烘焙的 `NanoMesh` 英雄地标 + 生态散布集群（Reverse-Z + Multi-Mip HZB + TLAS 层次剔除 + Bindless 自然 PBR 贴图）；
  5. **`Foliage`**：围绕相机生成翠绿随风起伏的 GPU 百万级草海（采样地形高度图 + 湖面/古道/陡坡过滤密度图），且**相机位置/虚拟游荡光球作为动态 `FFoliageInteractor`** 实时压弯经过的草海并在离开后弹性回弹！
  6. **`Water`**：湖面 8 波 Gerstner + 双相位 Flowmap + Reverse-Z Beer-Lambert（浅青 → 深宝石蓝）+ 深度校验屏幕折射 + 岸边泡沫 + `SurfaceCache` 原生 `TextureCube` 天空反射 + GGX 太阳闪耀 + 水底 Voronoi 焦散；
  7. **`VolumetricCloud`**：64³/32³ 原生 3D 噪声云海（Beer-Powder + 3 阶多重散射亮银边 + 4×4 Bayer 时域重投影 + 地面云影图，随时间缓慢飘移）；
  8. **`GPUParticles`**：湖谷空中飘浮的 **HDR 暖金萤火虫 / 魔法花瓣光尘**（3D 无散度 Curl Noise 盘旋 + `VoxelSDF` 拱门稀疏体积碰撞反弹 + Additive HDR 发光，直接触发 PostProcess 柔和 Bloom！）；
  9. **`PostProcess`**：5 级 Jimenez Karis Bloom + 64-Bin 直方图自动曝光（带平滑适应）+ **AgX 幻想风色调映射** + 冷阴影暖高光 Lift/Gamma/Gain 色彩分级 + IGN 抗色带抖动 + FXAA 3.11 输出最终 LDR，再由 `Render` Present 到窗口或无头回读保存图片！

---

### 2. 宿主可执行文件交互与命令行能力（`FantasyWorld.exe`）

参考 `Projects/JimaoGame/App/Jimao3A/Private/Main.cpp`，打造真正好用、既能双击沉浸漫游又能自动化多机位验收的薄宿主：

1. **窗口交互模式（默认 `FantasyWorld.exe`，1280×720 可缩放窗口）**：
   - `WASD` + `Q/E` 自由飞翔移动（`Shift` 3× 加速）；
   - 右键按住或 `Tab` 锁定鼠标自由环视（退出时必释放光标）；
   - `1 / 2 / 3 / 4` 一键切 4 个精选原画构图机位：
     - **机位 1（`vista`，默认）**：湖畔高地远眺圣塔、古拱门、湖面倒影、浮空岛与体积云海的经典幻想原画大远景；
     - **机位 2（`lake`）**：低机位近水草坡，近距离展示风吹草海 + 浅滩焦散泡沫 + 深水倒影；
     - **机位 3（`arch`）**：古石拱门近景，展示 PCG 楔石建筑细节 + 飘浮发光粒子与拱门 SDF 碰撞；
     - **机位 4（`sky`）**：高空俯瞰整个山谷、浮空岩岛群与云海；
   - `T` 键循环切换 `golden → noon → twilight` 时刻；
   - `F12` 随时将当前帧保存为 `Saved/FantasyWorld/screenshot_<frame>.ppm`；
   - `ESC` 干净退出；
   - 支持窗口实时缩放（`WindowResize` 事件合并重建 Swapchain 与所有场景 RT，0 Validation Error）。
2. **自动化无头验收与截图模式（`--headless`）**：
   - 支持命令行参数：
     - `--headless`
     - `--frames=N`（默认 0=交互持续运行，无头默认 12）
     - `--width=W --height=H`（默认 1280×720，无头可自定义如 `--width=960 --height=540`）
     - `--camera=vista|lake|arch|sky`（默认 `vista`）
     - `--time=golden|noon|twilight`（默认 `golden`）
     - `--feature-level=highend|desktop|mobile`（默认 `highend`）
     - `--capture=<path.ppm>`（运行完毕后将最终 LDR 画面写入真实 PPM 图像文件，便于人工/脚本检视，同时统计并打印画质指标：`litPixels / uniqueBuckets / skyMean / groundMean / hasWarmHighlights`！）
     - `--tour`（无头巡游模式：依次遍历 4 个机位 + 3 种时刻，验证动态切换与窗口/相机更新全程 0 Validation Error！）
   - 退出前输出清晰汇总行：
     `[FantasyWorld] level=... mode=... size=...x... frames=... camera=... time=... assets=6 scatter=... clusters=... visible=... uniqueBuckets=... litPct=... validationErrors=0 validationWarnings=0 checks=... failures=0`

---

## 三、本机验收清单（执行器必须全部亲跑）

1. `cmake --preset runtime` 和 `cmake --preset editor`（成功生成 `FantasyScene` 与 `FantasyWorld` 目标，且 `Engine/ Plugins/ Projects/DefaultGame/ Projects/JimaoGame/` 零改动）
2. `cmake --build --preset runtime-release --target FantasyWorld --parallel`（**0 error / 0 warning**）
3. `cmake --build --preset runtime-shipping --target FantasyWorld --parallel`（**0 error / 0 warning**）
4. **HighEnd 主机位实景截图运行**：
   `build\runtime\bin\Release\FantasyWorld.exe --headless --frames=12 --width=960 --height=540 --camera=vista --time=golden --capture=build\runtime\bin\Release\Saved\FantasyWorld\vista_golden.ppm`
   - 断言：`exit=0`、`failures=0`、`validationErrors=0`、`validationWarnings=0`、**0 leaked handles**、`vista_golden.ppm` 真实生成且字节数 `> 1.5 MB`、`uniqueBuckets > 80`、`litPct > 80%`；
5. **HighEnd 全巡游测试（4 机位 + 3 时刻动态切换！）**：
   `build\runtime\bin\Release\FantasyWorld.exe --headless --tour --frames=18 --width=640 --height=360 --capture=build\runtime\bin\Release\Saved\FantasyWorld\tour_final.ppm`
   - 断言：`exit=0`、`failures=0`、`validationErrors=0`、`validationWarnings=0`、0 leaked handles；
6. **Mobile 1.1 档运行**：
   `build\runtime\bin\Release\FantasyWorld.exe --headless --frames=6 --width=640 --height=360 --feature-level=mobile --capture=build\runtime\bin\Release\Saved\FantasyWorld\mobile_vista.ppm`
   - 断言：`exit=0`、`failures=0`、`validationErrors=0`、`validationWarnings=0`、0 leaked handles；
7. **Shipping 版运行**：
   `build\runtime\bin\Shipping\FantasyWorld.exe --headless --frames=6 --width=640 --height=360`
   - 断言：`exit=0`、`failures=0`、`validationErrors=0`；
8. **PE 导入表与边界红线核查**：
   - `dumpbin /DEPENDENTS build\runtime\bin\Release\FantasyScene.dll` → 仅 `MahoCore.dll + CRT + KERNEL32.dll`；
   - `dumpbin /DEPENDENTS build\runtime\bin\Release\FantasyWorld.exe` → 仅 `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`；
   - `git diff --stat -- Engine/ Plugins/ Projects/DefaultGame/ Projects/JimaoGame/` → **完全为空**！
