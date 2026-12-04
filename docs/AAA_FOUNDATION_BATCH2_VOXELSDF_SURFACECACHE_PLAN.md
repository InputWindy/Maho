# 工业级 3A 空间加速与近似底座总规划（Batch 2：独立插件 VoxelSDF + 独立插件 SurfaceCache）

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Batch 1 已验收提交（Reverse-Z + RHI 原生 `Texture3D` / `TextureCube` + 独立 `SpatialAccel` 64 B BVH + `GPUDriven` TLAS）。

---

## 一、硬性架构红线（所有批次共同铁律）

1. **`Engine/`、`Plugins/RHI/`、`Plugins/Render/`、`Plugins/Asset/` 零改动**。
2. **严格独立功能模块原则（100% 互不感知）**：
   - `Plugins/VoxelSDF`：**严禁**引用 `NanoMesh`、`GPUDriven`、`VirtualTexture`、`SpatialAccel`、`SurfaceCache`；只依赖 `Math` + `RHI.Interfaces` + `Render.Interfaces` + `Asset.Interfaces`（可选纯值 Codec 头，模块本身不强依赖 `Asset`）+ `Log.Interfaces`；
   - `Plugins/SurfaceCache`：**严禁**引用 `NanoMesh`、`GPUDriven`、`VirtualTexture`、`SpatialAccel`、`VoxelSDF`；只依赖 `Math` + `RHI.Interfaces` + `Render.Interfaces` + `Log.Interfaces`；
   - `dumpbin /DEPENDENTS` 核实 `VoxelSDF.dll` 与 `SurfaceCache.dll` 仅导入 `MahoCore.dll + CRT + KERNEL32.dll`。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！必须全部使用 `edit` 或 `write` 工具。
4. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。
5. **不要执行 `git commit`**（留给架构师验收后统一提交）。

---

## 二、子任务 2A：新建独立插件 `Plugins/VoxelSDF/`（2 级索引稀疏砖块 Volume + Toroidal Clipmap + Mesh SDF `.masset` + Global SDF Trace）

### 1. 插件落位与 CMake
- 新建 `Plugins/VoxelSDF/CMakeLists.txt`：
  ```cmake
  maho_add_plugin(
      NAME VoxelSDF
      TYPE Runtime
      HEADERS
          Public/VoxelSDF/IVoxelSDF.h
          Public/VoxelSDF/VoxelSDFCodec.h
          Private/MeshSdfBaker.h
      SOURCES
          Private/VoxelSDFModule.cpp
      INTERFACE_DEPS
          Math
          RHI.Interfaces
      PRIVATE_DEPS
          Render.Interfaces
          Asset.Interfaces
          Log.Interfaces
  )
  ```
- 在 `Plugins/CMakeLists.txt` 中 `Render` 之后添加 `add_subdirectory(VoxelSDF)`。

### 2. 工业级精修数据结构（`Public/VoxelSDF/IVoxelSDF.h`）

#### A. 通用 2 级索引稀疏砖块存储（类 UE Volumetric Lightmap，同时适用于 SDF / SH Lightmap / 局部雾 / 风场）
- 砖块规格常量：
  - `KVoxelBrickUsable = 6`（每砖块 `6×6×6` 有效体素）；
  - `KVoxelBrickBorder = 1`（双侧各 1 格保护边 → 硬件三线性插值 + 中心差分梯度零渗边！）；
  - `KVoxelBrickPhysical = 8`（`6 + 2 = 8`，`8×8×8` 对齐 GPU Compute 缓存块与 workgroup！）；
- **L1 索引体素编码（`R32_UInt` 3D Texture）**：
  - `bits 0..9`：`BrickX`（0..1023）
  - `bits 10..19`：`BrickY`
  - `bits 20..29`：`BrickZ`
  - `bits 30..31`：`EVoxelBrickState`：
    - `0 = Empty`（纯空气！**0 物理砖块消耗**，Sphere Trace 直接跳过整个砖块包围盒！）
    - `1 = Solid`（全实心内部！**0 物理砖块消耗**！）
    - `2 = Allocated`（指向 L2 物理砖块池中 `(BrickX, BrickY, BrickZ)` 的 `8×8×8` 物理块）
- **L2 物理砖块池（3D Texture，`ERHIFormat::R8_UNorm` 或 `R16_SFloat`，固定 VRAM 预算）**：
  - 物理池尺寸 = `(PoolBricksX * 8) × (PoolBricksY * 8) × (PoolBricksZ * 8)`；
  - 距离值压缩编码：`norm = clamp(dist / MaxDistance * 0.5 + 0.5, 0, 1)`，硬件 `sampler3D` 原生三线性插值无缝零接缝！
- **CPU 稀疏 Volume 容器 `FSparseVoxelVolume`**（同时提供 `AllocateBrick / FreeBrick / SetVoxel / SampleTrilinear / ComputeStats`）：
  - 统计 `TotalIndirectionCells / EmptyCells / SolidCells / AllocatedBricks / CompressionRatio`（证明稀疏压缩实打实省掉 80%+ 空气显存！）。

#### B. 纯 CPU Mesh SDF 烘焙器（`Private/MeshSdfBaker.h`）+ `.masset` 持久化（`Public/VoxelSDF/VoxelSDFCodec.h`）
- `struct FMeshSdfInput`：`std::span<const FVec3> Positions; std::span<const std::uint32_t> Indices; std::uint32_t Resolution = 16; float BoundsMargin = 0.25f;`
- `struct FMeshSdfAsset`（纯 CPU 值资产，零 RHI 依赖）：
  - `FVec3 BoundsMin, BoundsMax;`
  - `float MaxDistance = 1.0f;`（归一化编码量程）
  - `std::uint32_t ResolutionX, ResolutionY, ResolutionZ;`（例如 16×16×16 或 32×32×32）
  - `std::vector<std::uint8_t> Voxels;`（`R8_UNorm` 编码：`0 = -MaxDistance`, `127/128 ≈ 0 表面`, `255 = +MaxDistance`）
  - 提供确定性辅助 `SampleLocalDistance(LocalPos)` 与 **非均匀缩放安全**的 `SampleWorldDistance(WorldPos, InvModel, MinScale)`（严格乘 `min(scaleX, scaleY, scaleZ)` 绝不过步穿透！）。
- **烘焙算法（纯 C++20 精确有符号距离）**：
  - 点到三角形精确最近距离（Voronoi 区域投影）+ 伪法线/射线奇偶内外符号判定（或精确加权角伪法线判定，闭合网格内部严格 `< 0`、表面 `≈ 0`、外部严格 `> 0`！）；
  - 确定性保证：相同网格输入两次烘焙逐字节一致。
- **`.masset` 持久化（`VoxelSDFCodec.h`：`TAssetCodec<FMeshSdfAsset>`）**：
  - `KTypeName = "FMeshSdfAsset"`、Magic `"MSDF"`、Version 1、64 位前置剩余字节防 OOM 校验；
  - `VoxelSDFModule::Startup/Shutdown` 可选探测 `GetAssetService()` 注册/注销 `"FMeshSdfAsset"`（不强依赖 `Asset`，可脱离 `Asset` 独立运行！）。

#### C. GPU 2 级稀疏 Volume + 4 级 Toroidal 3D Clipmap Global SDF + Sphere Trace
- `IVoxelSDFService`（`GetVoxelSDF()`）：
  - **CPU 接口（无 RHI 即可用，供 `MahoSandbox` 独立测试）**：
    - `BakeMeshSdf(Input, OutAsset)`
    - `BuildSparseVolume(GridDim, VoxelSize, WorldOrigin, SamplerFn, OutVolume)`
    - `SampleSparseVolume(Volume, WorldPos)`
  - **GPU 接口（初始化后启用 `IRenderFeature`）**：
    - `Initialize(const FVoxelSdfConfig& Config)` / `Shutdown()` / `IsInitialized()`
      - 创建 **L1 稀疏索引 3D 纹理（`R32_UInt`）** + **L2 物理砖块池 3D 纹理（`R8_UNorm`, `Sampled | Storage | TransferDst`）**；
      - 创建 **4 级嵌套 Toroidal 3D Clipmap 纹理**（`R8_UNorm` 3D，例如每级 `32×32×32`，覆盖半径 `16 m / 64 m / 256 m / 1024 m`，随相机滚动只标记脏边界切片，**零全量重烘**！）；
      - `ReleaseResources` 幂等销毁全部 3D 纹理与缓冲（**0 泄漏**！）。
    - `UploadSparseVolumeToGpu(const FSparseVoxelVolume& Volume)`（用 `CpuToGpu` staging + `CopyBufferToTexture` **非阻塞**上传 L1 索引 3D 与 L2 物理砖块池，0 `WaitIdle`！）；
    - `RegisterSdfInstance(const FSdfInstanceDesc& Desc)` / `UpdateClipmapCenter(FVec3 CameraWorldPos)`（驱动 Toroidal 3D 环形滚动：计算 `(DeltaVoxelX, Y, Z)`，记录 `ClipmapOriginVoxels` 与增量脏切片统计 `DirtySlicesUpdated`）；
    - `GetIndirectionTexture()` / `GetBrickPoolTexture()` / `GetClipmapTexture(CascadeIndex)` / `GetStats()`（`AllocatedBricks / EmptyCells / SolidCells / ClipmapUpdates / TotalDirtySlices`）；
    - 标准 GLSL 片段常量 **`KVoxelSdfGlsl`**（提供 `SampleSparseVolume(uIndirection, uBrickPool, ...)` 含 Empty/Solid 短路与 1-texel border UV 映射 + `SampleToroidalClipmap(...)` + `SphereTraceGlobalSdf(ro, rd, tMax)`！）。

---

## 三、子任务 2B：新建独立插件 `Plugins/SurfaceCache/`（Mesh Cards 6 面正交投影 + Buddy Atlas + G-Buffer/Relighting 分离 + Octahedral Probe / Cube IBL）

### 1. 插件落位与 CMake
- 新建 `Plugins/SurfaceCache/CMakeLists.txt`：
  ```cmake
  maho_add_plugin(
      NAME SurfaceCache
      TYPE Runtime
      HEADERS
          Public/SurfaceCache/ISurfaceCache.h
          Private/MeshCardBuilder.h
          Private/BuddyAtlasAllocator.h
      SOURCES
          Private/SurfaceCacheModule.cpp
      INTERFACE_DEPS
          Math
          RHI.Interfaces
      PRIVATE_DEPS
          Render.Interfaces
          Log.Interfaces
  )
  ```
- 在 `Plugins/CMakeLists.txt` 中 `Render` 之后添加 `add_subdirectory(SurfaceCache)`。

### 2. 工业级精修架构（`Public/SurfaceCache/ISurfaceCache.h`）

1. **纯 CPU 6 面 Mesh Cards 生成器（`Private/MeshCardBuilder.h`）**：
   - 输入物体局部 AABB（或网格顶点+法线），自动生成最多 **6 张轴对齐正交投影卡片（`+X / -X / +Y / -Y / +Z / -Z`）**：
     - 若提供了网格三角形/法线，自动跳过**无朝向三角形的面**（如平板只生成 `+Y` 1 张卡而非浪费 6 张！）；
     - 每张 `FMeshCardDesc`（`trivially_copyable`）包含：`LocalCenter`、`LocalExtent`、`AxisX/Y/Z`（正交投影基）、`DirectionIndex (0..5)`、`ResolutionX/Y`（按投影面积自动分档 `16 / 32 / 64 / 128` 2 的幂！）。
2. **变尺寸 2D Binary Buddy / Quadtree Atlas 分配器（`Private/BuddyAtlasAllocator.h`）**：
   - 管理固定大小的物理 Atlas（如 `512×512` 或 `1024×1024`，最小叶块 `16×16`）：
     - `Allocate(Size)` 按 2 的幂向下分裂直到恰好匹配尺寸；
     - `Free(Rect)` 释放后**自动合并兄弟空闲块（Coalesce）**，确保反复分配/释放碎片率归零！
     - 支持 LRU 淘汰最久未用的卡片并归还 Atlas 区域。
3. **静态 G-Buffer 捕获与分帧 Compute Relighting 彻底分离（UE5 Lumen 核心机制！）**：
   - 物理 Surface Cache Atlas 组（同 Atlas 像素坐标索引）：
     - `AlbedoAtlas`（`R8G8B8A8_UNorm`，`Sampled | Storage | TransferDst`）
     - `NormalAtlas`（`R8G8B8A8_UNorm`，`Sampled | Storage | TransferDst`）
     - `DepthAtlas`（`R16_SFloat` 或 `R8_UNorm`，存卡片局部线性深度 `[0,1]`，用于**防薄墙漏光深度校验**！）
     - `RadianceAtlas`（`R16G16B16A16_SFloat` HDR，由分帧 Compute Relighting Pass 写出！）
   - **Capture（注册时仅 1 次）**：调用方（或内置 CPU/GPU 卡片光栅/写入接口 `UploadCardGBuffer(...)`）把物体 6 面静态 `Albedo + Normal + Depth` 写入 Atlas 分配出的矩形（通过 `CopyBufferToTexture` **非阻塞上传**）；
   - **Relighting（每帧时间片 Compute，受 `MaxRelightCardsPerFrame` 预算控制！）**：
     - `SurfaceCache` 作为 `IRenderFeature`（`ERenderFeatureStage::Setup`）运行 `SurfaceCache.Relight` Compute Pass：
     - 根据每帧动态变化的 `FSurfaceCacheLightingParams`（`SunDirection`、`SunColorHdr`、`SkyAmbientColor`、`BounceFactor`、`TemporalHysteresis`），只对当帧轮询预算内的卡片执行纯 Compute 重光照（读取 `AlbedoAtlas / NormalAtlas / DepthAtlas` → 算直射光 + 天光 + 上一帧辐射度时域平滑 → 写入 HDR `RadianceAtlas`）！
     - **零几何重绘**：太阳转动或灯光变色时，纯 Compute 几微秒刷新全场景卡片辐射度！
   - **深度防漏光 + 法线权重 6 面混合采样（标准 GLSL `KSurfaceCacheGlsl`）**：
     - 给定命中物体的 `(WorldPos, WorldNormal, ObjectId)`，遍历该物体 6 张卡片，投影到每张卡的局部 `(u, v, localDepth)`：
       - `float cardDepth = texture(uDepthAtlas, atlasUv).r;`
       - **深度防漏光闸门**：`abs(localDepth - cardDepth) < DepthTolerance` 才参与混合（彻底拒绝山洞背面漏光！）；
       - **法线权重**：`w = pow(max(dot(WorldNormal, CardNormal), 0.0), 4.0)`，归一化输出 `FinalRadiance`！
4. **八面体 Probe Atlas（DDGI 底座）+ 天空 `TextureCube` IBL / L2 SH 预滤波工具**：
   - **Octahedral Probe Atlas**：提供标准 CPU+GLSL 八面体编解码（含 **1 px 八面体镜像保护边**，每探针 `8×8 + 2 = 10×10`，无缝双线性滤波）+ `FProbeAtlasDesc`（支持 Radiance + Mean/Variance Depth 防漏光 Chebyshev 权重）；
   - **Sky `TextureCube` IBL + 9 系数 L2 球谐函数（SH）**：
     - 复用 Batch 1A 刚落地的 RHI 原生 `ERHITextureDimension::TextureCube`！
     - 提供 `BakeSkyCubeAndSH(SunDir, SkyZenithColor, SkyHorizonColor, GroundColor, OutCubeTexture, OutSH[9])`：在 GPU Compute（用 `image2DArray` 6 层）或非阻塞上传生成原生 `TextureCube` 环境贴图，并计算出 9 系数 L2 SH 漫反射天光，直接供幻想风全场景照明与反射使用！
   - `ReleaseResources` 幂等销毁全部 Atlas 纹理、Cube 纹理与缓冲（**0 泄漏**！）。

---

## 四、本机验收清单（执行器必须全部亲跑）

### 子任务 2A（`VoxelSDF`）验证
- `MahoSandbox` 新增 `TestVoxelSdfPlugin()`：
  1. 独立安装 `VoxelSDF.dll`（零 RHI 依赖），验证 `BakeMeshSdf` 对单位球/盒子网格烘焙出精确有符号距离（球心 `< 0`、球面 `≈ 0`、外部 `> 0`）、非均匀缩放保守距离不穿透、构建确定性；
  2. 验证 2 级稀疏砖块 `BuildSparseVolume`：`EmptyCells > 0 && AllocatedBricks < TotalCells`（空气零分配）、1-texel border 三线性插值连续无跳变；
  3. 验证 `FMeshSdfAsset` `.masset` 内存 + 磁盘 Hub 持久化往返逐字节一致 + 负向损坏输入拒绝。
- `MahoRHIDemo` 新增 `P3.8`（HighEnd & Mobile 双档运行，独立安装 `"VoxelSDF"`）：
  1. 非阻塞上传 2 级稀疏 Volume 到 `R32_UInt` L1 3D 纹理 + `R8_UNorm` L2 物理砖块池 3D 纹理（`BlockingUploadCounter` 增量 0！）；
  2. Compute Shader 包含 `KVoxelSdfGlsl` 执行真实 GPU **Empty-Brick 跳过 + 1-texel Border 三线性采样 + Sphere Trace**，断言射线准确命中球体表面、空白区直接短路跳过、结果与 CPU Oracle 精确一致；
  3. 验证 **4 级 Toroidal 3D Clipmap 滚动**：调用 `UpdateClipmapCenter` 移动相机后，仅更新边界脏切片（`TotalDirtySlices > 0` 且远小于全量），`validation 0/0`、0 泄漏！

### 子任务 2B（`SurfaceCache`）验证
- `MahoSandbox` 新增 `TestSurfaceCachePlugin()`：
  1. 独立安装 `SurfaceCache.dll`，验证 6 面 Mesh Cards 生成（封闭盒生成 6 卡、朝上平面只生成 1 卡）+ 确定性；
  2. 验证 2D Binary Buddy Atlas 分配器：混合分配 `16 / 32 / 64 / 128` 不重叠、全部释放后**自动合并回完整根块**（0 碎片残留！）；
  3. 验证八面体编解码往返精度与 1 px 镜像保护边对称性。
- `MahoRHIDemo` 新增 `P3.9`（HighEnd & Mobile 双档运行，独立安装 `"SurfaceCache"`）：
  1. 注册 6 面卡片物体，非阻塞上传静态 G-Buffer（`Albedo / Normal / Depth`）到 Buddy Atlas（`BlockingUploadCounter` 增量 0！）；
  2. 太阳方向 A 跑帧 → GPU `SurfaceCache.Relight` Compute Pass 重光照写入 HDR `RadianceAtlas` → 采样着色器用 `KSurfaceCacheGlsl` 采样正面与背面（**验证背面因深度校验防漏光被拒绝，正面精确输出受光颜色！**）；
  3. **动态转动太阳方向 B（不重新上传 G-Buffer！）** → 分帧 Relighting 实时刷新 `RadianceAtlas`，断言采样亮度随太阳角度真实改变；
  4. 验证 `BakeSkyCubeAndSH` 生成原生 `TextureCube` + 9 系数 L2 SH，GPU `samplerCube` 采天顶/地平/地面 3 个方向颜色精确匹配，**0 Validation Error、0 泄漏**！

### 全局验收命令（Batch 2 完成后全部亲跑）
1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target VoxelSDF SurfaceCache SpatialAccel NanoMesh GPUDriven VirtualTexture MahoSandbox MahoRHIDemo MahoScene3DDemo --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target VoxelSDF SurfaceCache SpatialAccel NanoMesh GPUDriven VirtualTexture RenderKit MeshFeature MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
8. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=10`（`failures=0 validationErrors=0 validationWarnings=0`）
9. `build\editor\bin\Release\MahoAgentHost.exe --headless --frames=12 --test-assets --test-capture`（`failures=0 validationErrors=0 validationWarnings=0`，0 leaked handles）
10. `dumpbin /DEPENDENTS` 核实 `VoxelSDF.dll`、`SurfaceCache.dll` 仅导入 `MahoCore.dll + CRT + KERNEL32.dll`；`git diff --stat -- Engine/ Plugins/RHI/ Plugins/Render/ Plugins/Asset/` 为空。
