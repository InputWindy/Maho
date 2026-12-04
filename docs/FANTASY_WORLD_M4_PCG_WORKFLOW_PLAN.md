# 幻想风大世界 M4 执行单：PCG 资产生产工作流全闭环（`PCGGeom` 自然与幻想建筑扩展 + `PCGMaterial` 自然材质族 + 独立插件 `PCGScatter` 生态散布与离线烘焙闭环）

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：M1（`Atmosphere` + `PostProcess`）、M2（`Terrain` + `Water` + `Foliage`）、M3（`VolumetricCloud` + `GPUParticles`）全部验收提交。

---

## 一、硬性架构红线（工业 3A 标准，绝不妥协）

1. **`Engine/`、`Plugins/RHI/`、`Plugins/Render/`、`Plugins/Asset/`、`Plugins/NanoMesh/`、`Plugins/VoxelSDF/`、`Plugins/GameEngine/WorldFX/` 零改动**。
2. **严格独立功能模块原则**：
   - `PCGGeom`（扩展）：纯 CPU 零 GPU/RHI/三方依赖，PE 导入表只能是 `MahoCore.dll + CRT + KERNEL32.dll`；
   - `PCGMaterial`（扩展）：纯 GPU Compute PBR 烘焙器，零业务/项目依赖，PE 导入表只能是 `MahoCore.dll + CRT + KERNEL32.dll`；
   - 新建独立插件 **`Plugins/GameEngine/PCG/PCGScatter/`**：纯 CPU 生态散布与 PCG→`.masset` 资产烘焙编排器（只链接纯头文件接口 `Math`、`PCGGeom.Interfaces`、`NanoMesh.Interfaces`、`VoxelSDF.Interfaces`、`Asset.Interfaces`、`VFS.Interfaces`、`Log.Interfaces`，**零 RHI / 零 Render / 零 WorldFX 依赖**，完全可在离线 Cooker/CLI/Sandbox 中运行，PE 导入表只能是 `MahoCore.dll + CRT + KERNEL32.dll`！）。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！全部使用 `edit` 或 `write` 工具。
4. **注意 `RHIDemo` 既有断言兼容性**：`Samples/RHIDemo/Private/Main.cpp:2209,2212` 写了 `GetSetCount() == 29` 和 `GetPresetCount() == 48`！扩充自然材质族后，请同步更新这两条断言为新的准确总数（`29 + 新增自然材质 Set 数`、`48 + 新增自然 Preset 数`），并新增自然材质族的 GPU 烘焙像素质量校验！
5. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**，**稳态 0 阻塞**。
6. **不要执行 `git commit`**（留给架构师独立验收后提交）。

---

## 二、子任务 M4-A：`PCGGeom` 幻想自然 & 建筑生成器 + `PCGMaterial` 幻想自然材质族

### 1. 扩展 `Plugins/GameEngine/PCG/PCGGeom/`（纯 CPU、全确定性、自带 Tangent + VertexColor）
新增一个干净的实现文件 `Private/PCGGeomNature.cpp`（加入 `PCGGeom/CMakeLists.txt` 的 `SOURCES`），并在 `Public/PCGGeom/IPCGGeom.h` 的 `IPCGGeomService` 末尾追加 4 个工业级自然与幻想建筑生成接口（绝不重排既有虚函数槽位！）：
1. **`MakeTree(const FPCGTreeDesc& Desc)`（程序化幻想古树 / 针叶树 / 樱花树）**：
   - 递归分支树干与枝条（支持重力弯曲、向光性、根部膨胀 Root Flare、树干逐级变细 + 噪声扭曲），用 Catmull-Rom 管状网格生成完整带 UV/Tangent 的连续树皮网格；
   - 末梢自动生成**体积化叶簇冠层（Foliage Cluster Cards / Icosphere 叶团）**，并在 **`Mesh.Colors`** 中写入工业级风场与光照通道：
     - `R` = 主枝摇摆权重（随离树干距离递增）；
     - `G` = 叶尖颤动相位（确定性每簇随机）；
     - `B` = 冠层环境遮蔽 AO（树冠内暗外亮，幻想风体积感的关键！）；
     - `A` = 材质区分标识（`0.0 = 树干树皮`, `1.0 = 叶冠`）。
2. **`MakeRock(const FPCGRockDesc& Desc)`（程序化自然岩体 / 崖石 / 浮空岛）**：
   - 从细分二十面体出发，叠加多倍频 3D 噪声置换 + **Voronoi 削面削角（Stylized Faceting / 岩层阶梯侵蚀）**，支持 **`bFloatingIsland`** 模式（顶部平坦草坡台地 + 底部锥形裂岩倒挂尖峰，幻想风原画标志性地貌！），重新计算平滑/硬边法线 + Mikk 风格 Tangent + `Colors`（`R = 顶面苔藓/草覆盖权重`, `B = 裂缝 AO`）。
3. **`MakeFantasyArch(const FPCGArchDesc& Desc)`（幻想石拱门 / 古桥拱洞 / 遗迹门廊）**：
   - 参数化半圆/哥特尖拱（`ArchType: Semicircular / PointedGothic`）、拱石块数 `VoussoirCount`、拱顶楔石突出（Keystone）、柱基与柱头（Plinth/Capital）、表面风化倒角，全部闭环外向绕序、世界尺度 UV 与顶点风化色！
4. **`MakeFantasyTower(const FPCGTowerDesc& Desc)`（幻想尖塔 / 磨坊塔楼 / 城堡瞭望塔）**：
   - 参数化多层底座/塔身/悬挑木构上层（Corbeling）+ 锥形/曲面瓦片尖顶（Lathe 旋转曲线）+ 拱窗凹龛与扶壁，全自动合并、精确 UV/Tangent/风化顶点色！
- **所有 4 个生成器必须保证**：`Mesh.IsValid() == true`、有限坐标与单位法线/切线、闭合子件正有向体积、100% 确定性（同 `Seed` 两次生成逐字节一致，换 `Seed` 不同）。

### 2. 扩展 `Plugins/GameEngine/PCG/PCGMaterial/`（幻想自然与建筑 PBR 材质族）
在现有 27 个硬表面内核旁，新增 **8 个幻想风自然与古建 GPU Compute PBR 材质内核**（全无缝周期平铺 + 周期 Sobel 法线 + 完整 Mip 链）：
1. **`LushGrass`（手绘感幻想草地）**：多方向草叶纤维 + 暖黄/翠绿微色差 + 土壤缝隙 AO；
2. **`MossyRock`（青苔古岩）**：Voronoi 岩石裂隙 + 湿润低粗糙度青苔覆盖；
3. **`CliffStone`（层积悬崖岩壁）**：水平沉积岩层理 + 垂直风化裂纹；
4. **`AncientBark`（古树树皮）**：纵向深沟树皮条纹 + 节疤；
5. **`CobbleStone`（幻想石板路/城墙砖）**：圆润不规则鹅卵石 + 灰浆缝隙深凹；
6. **`RoofShingle`（幻想木瓦/青瓦屋顶）**：交错叠瓦阶梯高度 + 边缘风化高光；
7. **`FantasySand`（水岸柔沙/金色浅滩）**：风蚀沙波纹 + 细腻颗粒高光；
8. **`SnowDrift`（高海拔积雪）**：柔滑雪脊波浪 + 微晶闪点低粗糙度；
- 对应在 `KSetTable` 新增 8 个 Set（总计 **37 个 Set**），在 `KPresetTable` 新增 **12 个幻想风命名预设**（总计 **60 个 Preset**：`fantasy_grass`、`fantasy_flower_meadow`、`mossy_cliff`、`ancient_stone`、`floating_island_rock`、`ancient_bark`、`cherry_bark`、`village_cobble`、`castle_masonry`、`blue_roof_shingle`、`warm_roof_shingle`、`alpine_snow`）；
- 在 `Samples/RHIDemo/Private/Main.cpp` 的 `RunPCGMaterialBakeCheck` 中更新计数（37 / 60）并增加对新自然材质（`lush_grass` / `mossy_rock` / `roof_shingle`）的 GPU 烘焙 Albedo/ORM/Normal 像素与无缝性校验！

---

## 三、子任务 M4-B：新建独立纯 CPU 插件 `Plugins/GameEngine/PCG/PCGScatter/`（生态散布规则图 + PCG→NanoMesh/MeshSDF `.masset` 离线烘焙流水线）+ 全管线幻想世界集成验证

### 1. 插件落位与 CMake
- 新建 `Plugins/GameEngine/PCG/PCGScatter/CMakeLists.txt`（并在 `Plugins/GameEngine/PCG/CMakeLists.txt` 追加 `add_subdirectory(PCGScatter)`）：
  ```cmake
  maho_add_plugin(
      NAME PCGScatter
      TYPE Runtime
      HEADERS
          Public/PCGScatter/IPCGScatter.h
          Private/ScatterEngine.h
          Private/AssetBakery.h
      SOURCES
          Private/PCGScatterModule.cpp
      INTERFACE_DEPS
          Math
          PCGGeom.Interfaces
          NanoMesh.Interfaces
          VoxelSDF.Interfaces
          Asset.Interfaces
      PRIVATE_DEPS
          VFS.Interfaces
          Log.Interfaces
  )
  ```
- **严格纯 CPU 红线**：`PCGScatter` **严禁**引用 `RHI` / `Render` / `WorldFX` / `GPUDriven` / `VirtualTexture`！PE 导入表只能是 `MahoCore.dll + CRT + KERNEL32.dll`。

### 2. 工业 3A 核心功能（`Public/PCGScatter/IPCGScatter.h`）

#### A. 确定性生态散布引擎（类 UE PCG Graph，`Private/ScatterEngine.h`）
- **输入地形抽象（纯函数指针/回调或高度网格，零耦合 `Terrain.dll`！）**：
  - `struct FPCGScatterSurfaceView`：`WorldOriginX/Z`、`WorldSizeX/Z`、`GridWidth/Height`、`std::span<const float> Heights`、`float WaterLevel`（支持外部传入任意高度场，如 `Terrain` 生成的高度场！）；
  - **路径/河流排斥样条 `FPCGExclusionSpline`**：多段折线 + 排斥宽度 `HalfWidth`，确保石路、河道、村庄广场内部**绝不乱长树或石头**！
- **多生态层级规则 `FPCGBiomeLayerDesc`**：
  - `LayerId`、`AssetArchetypeId`、`MinSpacing`（**Bridson 2D 蓝噪声 Poisson Disk 采样，绝对保证同类物体互不穿插！**）、`ExclusionRadius`（**跨层层级压制：大树半径内压制其他大树、岩石半径内不长灌木、林下区域自动提升林下灌木/蘑菇权重！**）；
  - 精确地形过滤器：`MinHeight / MaxHeight`、`MinSlopeDeg / MaxSlopeDeg`、`MinDistanceFromWater / MaxDistanceFromWater`（水边芦苇/河岸石的硬约束！）；
  - 变换规则：`MinScale / MaxScale`、`AlignToNormalFactor`（0=竖直如树，0.8=贴坡如巨石）、`SinkIntoGround`（向下埋入地表防悬空！）、`Seed`。
- **输出**：`std::vector<FPCGScatterInstance>`（`Position`、`RotationEuler`、`Scale`、`ModelMatrix`、`LayerId`、`ArchetypeId`、`SeedHash`，全确定性！）。

#### B. 端到端 PCG 资产一键烘焙流水线（`PCGGeom → NanoMesh + VoxelSDF → .masset` 落盘，`Private/AssetBakery.h`）
- `struct FPCGBakeRequest`：`FPCGMeshData SourceMesh`、`std::string VirtualOutputDir`、`std::string AssetBaseName`、`FNanoMeshBuildOptions NanoOptions`、`std::uint32_t SdfResolution = 24`；
- `struct FPCGBakeResult`：`FAssetGuid NanoMeshGuid`、`FAssetGuid MeshSdfGuid`、`std::string NanoMeshVirtualPath`、`std::string MeshSdfVirtualPath`、`std::uint32_t ClusterCount`、`std::uint32_t LodCount`、`std::uint32_t PageCount`、`std::uint64_t NanoMeshBytes`、`std::uint64_t SdfBytes`、`bool bSucceeded`；
- **`BakePcgMeshToDisk(Request, OutResult)`**：
  1. 自动将 `FPCGMeshData`（含 `Positions / Normals / UV0 / Tangents / Colors`！）转换为 `FNanoMeshBuildInput`（带 `Tangent` 与 `Color` 扩展属性流！），调用 `GetNanoMesh()->BuildClusterHierarchy(...)` 生成分页 Cluster-LOD DAG；
  2. 同时调用 `GetVoxelSDF()->BakeMeshSdf(...)` 生成该资产的精确 3D Mesh SDF；
  3. 用 `TAssetCodec<FNanoMeshAsset>::Encode` 与 `TAssetCodec<FMeshSdfAsset>::Encode` 将两份标准 `.masset` 资产通过 `GetVFS()->WriteFile(...)`（或物理路径）落盘，并生成确定性 `FAssetGuid`！
  4. **实现真正的“零外部 DCC / 零启动烘焙”生产工作流**：离线 1 次 `PCGGeom → BakePcgMeshToDisk` 产出 `.masset`，运行期直接 `ReadFileRange` 按页流送进 `GPUDriven` + `VoxelSDF`！

### 3. 全管线终极实机集成验收（`MahoRHIDemo` `P4.9` — 幻想风全管线联合跑通！）
在 `Samples/RHIDemo/Private/Main.cpp` 新增 **`P4.9: Fantasy World End-to-End Pipeline`**（把 M1–M4 全部 12 个独立插件在真实 GPU 帧里串成一条完整的幻想世界生产与渲染链，HighEnd & Mobile 均验证！）：
1. **PCG 资产生产阶段（0 外部手工模型！）**：
   - 用 `PCGGeom` 生成 **幻想古树（`MakeTree`）、浮空岩岛（`MakeRock(bFloatingIsland=true)`）、古石拱门（`MakeFantasyArch`）、尖塔（`MakeFantasyTower`）** 4 类真实资产；
   - 用 `PCGScatter::BakePcgMeshToDisk` 将 4 类资产全部离线烘焙成 **分页 `NanoMesh` `.masset` + `MeshSDF` `.masset`** 写入 VFS；
   - 用 `PCGMaterial` 烘焙自然 PBR 材质（`lush_grass` / `mossy_rock` / `ancient_bark` / `roof_shingle`）；
2. **生态世界布局阶段**：
   - 用 `Terrain` 生成幻想山谷高度场，交给 `PCGScatter::ScatterWorld`（带道路排斥样条 + 森林/岩石/建筑 3 层蓝噪声防穿插规则）生成整片生态世界的实例布局；
3. **全栈 HDR → LDR 真机渲染闭环**：
   - 将烘焙好的 `NanoMesh` 资产通过 `GPUDriven` 注册（含 `SpatialAccel` TLAS + Reverse-Z HZB + `VirtualTexture` RVT 地形）；
   - 同帧依次驱动：**`Atmosphere`（物理天空 + Froxel 3D 体积雾 + 4 级 CSM）→ `Terrain`（CDLOD + RVT）→ `GPUDriven`（PCG 古树/岩石/拱门/尖塔实例）→ `Foliage`（GPU 草海 + 风场 + 交互压弯）→ `Water`（湖泊反射/折射/焦散）→ `VolumetricCloud`（体积云海）→ `GPUParticles`（CurlNoise 花瓣/光尘 + VoxelSDF 碰撞）→ `PostProcess`（5 级 Bloom + 64-Bin 自动曝光 + AgX + FXAA）** 输出最终 LDR 帧并回读像素；
   - **硬核联合断言**：
     - 4 类 PCG 资产全部烘焙出 `.masset` 并成功从 VFS 读回验证；
     - `PCGScatter` 产出实例全部严格满足最小间距（零穿插）、道路样条排斥区 0 实例、陡坡/水下过滤 0 违规；
     - 最终合成 LDR 画面色彩丰富（非黑、非单色，`UniqueColorBuckets > 64`、`LitPixels > 50%`）、天空区与地表区色彩显著分化、**0 Vulkan Validation Error / Warning**、**0 泄漏 GPU 句柄**！

---

## 四、本机验收清单（执行器必须全部亲跑）

1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target PCGGeom PCGMaterial PCGScatter VolumetricCloud GPUParticles Terrain Water Foliage Atmosphere PostProcess VoxelSDF SurfaceCache SpatialAccel VirtualTexture NanoMesh GPUDriven MahoSandbox MahoRHIDemo MahoScene3DDemo --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target PCGGeom PCGMaterial PCGScatter VolumetricCloud GPUParticles Terrain Water Foliage Atmosphere PostProcess MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`，新增 `PCGGeom` 4 个自然/幻想生成器单测 + `TestPCGScatterPlugin()` 蓝噪声间距/跨层压制/样条排斥/PCG→NanoMesh+MeshSDF `.masset` 全闭环单测！）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`，包含 `P4.9` 全管线幻想世界闭环！）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
8. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=20 --test-hotreload`（`failures=0 validationErrors=0 validationWarnings=0`）
9. `build\editor\bin\Release\MahoAgentHost.exe --headless --frames=12 --test-assets --test-capture`（`failures=0 validationErrors=0 validationWarnings=0`，0 leaked handles）
10. `dumpbin /DEPENDENTS` 核实 `PCGGeom.dll`、`PCGMaterial.dll`、`PCGScatter.dll` 仅导入 `MahoCore.dll + CRT + KERNEL32.dll`；`git diff --stat -- Engine/ Plugins/RHI/ Plugins/Render/ Plugins/Asset/` 为空。
