# GPU-Driven + NanoMesh 执行单（任务 ② HZB 多级 Mip 采样 + 任务 ③ NanoMesh 纯 CPU 插件）

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `39eb1f4`（Batch A 已验收提交）

---

## 一、硬性架构红线（全部子任务共同遵守）

1. **`Engine/` 零改动**：严禁改动 `Engine/` 下任何文件。
2. **严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL 文件**：必须只用 `edit` 或 `write` 工具。
3. **零跨插件 `.lib` 依赖**：`NanoMesh.dll`、`GPUDriven.dll` 的 PE 导入表只能有 `MahoCore.dll + CRT + KERNEL32.dll`。
4. **零第三方库依赖**：`NanoMesh` 纯 C++20 自研实现（不引入任何外部库），且 `Public/NanoMesh/INanoMesh.h` 零 RHI / 零 Render / 零 Vulkan / 零平台头，只允许 `<Core/Module/ServiceRegistry.h>`、`<Math/IMath.h>` 与标准库。
5. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。
6. **不要执行 `git commit`**（留给架构师统一验收后提交）。

---

## 二、子任务 ②：HZB 真正的多级 Mip 纹理与屏幕面积自适应 Mip 采样

**负责修改的文件（严格限定，严禁触碰 `Plugins/NanoMesh`、`Plugins/CMakeLists.txt`、`Samples/Sandbox`）**：
- `Plugins/GPUDriven/Private/GPUDrivenInternal.h`
- `Plugins/GPUDriven/Private/GPUDrivenShaders.h`
- `Plugins/GPUDriven/Private/GPUDrivenModule.cpp`
- `Samples/RHIDemo/Private/Main.cpp`

### 核心设计与关键避坑点
当前 `HzbChain[2][4]` 是 4 张独立的单 mip 纹理，Cull / Phase2 永远只绑定并采样 Level 1，无法按物体屏幕矩形大小选择合适 Mip 层级（`KHzbChainLevels` 中 Level 2、Level 3 实际被闲置）。

**升级方案（利用本机 RHI 已有的 `BindStorageTextureMip` + 单纹理多 mip 视图）**：
1. **单张多 Mip 纹理双缓冲**：
   - 把 `GPUDrivenInternal.h` 中的 `std::array<std::array<FRHITextureHandle, KHzbChainLevels>, 2> HzbChain{};` 升级为 **2 张奇偶双缓冲的完整多 Mip 纹理**：
     ```cpp
     std::array<FRHITextureHandle, 2> HzbPyramid{};
     std::uint32_t HzbPyramidMipLevels = 0; // floor(log2(max(W, H))) + 1，上限 KMaxHzbLevels (12)
     std::uint32_t HzbChainWidth       = 0;
     std::uint32_t HzbChainHeight      = 0;
     ```
   - `EnsureHzbChain(Width, Height)` 创建纹理描述符：
     - `Width = Width`, `Height = Height`
     - `MipLevels = Hzb::ComputeLevelCount(Width, Height)`（上限 12，至少 1）
     - `Format = ERHIFormat::R8G8B8A8_UNorm`（继续使用 16 位 R/G 定点编码，保持与现有 `KDepthToColorShader`/`KHzbShader` 与 `ReadbackTexture` 完全兼容）
     - `Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled | ERHITextureUsage::TransferSrc`
     - RHI 在 `CreateTexture` 时已自动为 `Storage && MipLevels > 1` 分配逐级 `StorageMipViews`，`IRHICommandList::BindStorageTextureMip(Binding, Texture, MipLevel)` 可直接绑定任意单级 Mip！
2. **帧内建链 Pass（`AddOcclusionChainAndPhase2`）**：
   - 整张 `HzbPyramid[ChainParity]` **只做一次** `RDG.ImportExternalTexture("GPUDriven.HzbPyramid", HzbPyramid[ChainParity], PyramidDesc, ERHITextureState::Undefined)`，得到唯一句柄 `PyramidGraph`。
   - **关键点（合并进单个 Compute Pass 录制全部 Mip，避免 RDG 同状态跳过 barrier！）**：
     - 注意：`RDGBuilder::FPassSetup::AddBarrier` 当 `TrackedState == DesiredState`（同为 `StorageWrite`）时不会插入图像屏障！如果把多级 `HzbBuild` 拆成多个独立 RDG Pass，级间会缺少 `COMPUTE_SHADER_WRITE -> COMPUTE_SHADER_READ` 内存屏障！
     - 因此在 **`GPUDriven.HzbBuild` 这 1 个 RDG Pass 的执行体中**：
       1. 声明 `Pass.GetTaskBuilder().DependsOn(Draw1Task)`、`Pass.ReadTexture(Depth, ERHITextureState::ShaderRead)`、`Pass.WriteTexture(PyramidGraph, ERHITextureState::StorageWrite)`；
       2. **Step 0**：绑定 `DepthToColorPipeline`，`BindSampledTexture(0, Depth)`，`BindStorageTextureMip(0, PyramidTex, 0)`，Dispatch 写入 **Mip 0**；
       3. **Step 1..MipLevels-1**：每级前调用 `List.TransitionTexture(PyramidTex, ERHITextureState::StorageWrite, ERHITextureState::StorageWrite)`（注意 `VulkanTypes.h` 的 `StorageWrite -> StorageWrite` 在 Sync2/Legacy 下都会发出 `COMPUTE_SHADER_WRITE -> COMPUTE_SHADER_READ|WRITE` 全 mip 内存屏障，layout 维持 `GENERAL` 不变！），然后绑定 `HzbPipeline`，`BindStorageTextureMip(0, PyramidTex, Level - 1)`，`BindStorageTextureMip(1, PyramidTex, Level)`，Push `{ DstW, DstH, SrcW, SrcH }`，Dispatch！
       4. 整条金字塔链（DepthToColor + Mip 1..N-1）在 1 个 Pass、1 条 CommandList 里串行录制完成，零同纹理双句柄冲突，零跨 Pass 屏障丢失！
   - 随后 `GPUDriven.Phase2Cull` 声明 `Pass.GetTaskBuilder().DependsOn(HzbBuildTask)` 和 `Pass.ReadTexture(PyramidGraph, ERHITextureState::ShaderRead)`（RDG 自动发出 `StorageWrite -> ShaderRead` 全 mip 转换！），绑定整张 `PyramidTex` 即可用 `textureLod(uHzbCurrent, Uv, Mip)` 任意采样所有 Mip！
   - 下一帧 `Cull`（`ViewIndex == 0`）导入 `HzbPyramid[SampleParity]`（初始状态 `ERHITextureState::ShaderRead`），同样采样整张多 Mip 金字塔！
   - 记得在 `ReleaseGpuResources` 里销毁 `HzbPyramid[0..1]`（零泄漏！）。
3. **着色器自适应 Mip 选择（`KCullShader` + `KPhase2Shader`）**：
   - 在 `OccludedByPyramid(sampler2D Pyramid, vec3 Center, float Radius, uint Near16)` 中，算出裁剪空间 `[Lo, Hi]` 屏幕矩形后：
     ```glsl
     const ivec2 BaseSize = textureSize(Pyramid, 0);
     const int   MaxMip   = max(textureQueryLevels(Pyramid) - 1, 0);
     const vec2  RectPx   = (Hi - Lo) * vec2(BaseSize);
     const float MaxDim   = max(RectPx.x, RectPx.y);
     // 选使 1 个 texel 边长 >= RectPx/2 的最小 Mip，确保 4 角点 + 中心 5 点采样完全覆盖整个矩形且不漏洞！
     const float RawMip   = (MaxDim > 1.0) ? ceil(log2(max(MaxDim * 0.5, 1.0))) : 0.0;
     const float MipLevel = clamp(RawMip, 0.0, float(MaxMip));
     ```
     然后 5 点均用 `textureLod(Pyramid, Samples[Index], MipLevel)` 采样！
   - **检验边界情况**：
     - 对 1×1 或 8×1 单 mip 显式测试纹理（`MaxMip == 0`），`MipLevel == 0.0`，原有 `P3.2` / `P3.2e` 测试行为 100% 保持。
     - 对真实 128×128 完整 8 级金字塔（`MaxMip == 7`），一个覆盖半个屏幕（~64×64 像素）的大球会选到 `Mip = 5`（4×4），其 4 角点完全覆盖中间任何细小缺口，**哪怕物体很大、中间藏着一根穿透缝隙，也不会漏检导致误剔**！
4. **RHIDemo 新增多级 Mip 验收断言（`P3.2g`）**：
   - 构造一张 **8×8 多 Mip（4 级）** 显式遮挡金字塔纹理：Mip 0 中间 `(4,4)` 藏着一个“远像素（0xFFFF）”，周围全是“近像素（0x0000）”，而 Mip 1/2/3 由保守 MAX 规则生成（顶层与覆盖 `(4,4)` 的粗级必然全为 `0xFFFF`）。
   - 用一个覆盖全屏（四个角点全落在近像素 `0x0000`，中心也落在 `0x0000`？让 `(4,4)` 偏离中心，例如 `(2,5)` 是唯一远像素，角点与中心在 Mip 0 全是近像素 `0x0000`！）的大包围球去测：
     - 如果 shader 错误地固定采 Mip 0（4 角+中心全撞 0x0000），就会把大球**误剔**（`Visible == 0`）；
     - 如果 shader 正确按屏幕矩形选到了粗 Mip（如 Mip 2/3），MAX 归约把 `(2,5)` 的 `0xFFFF` 传播到了父 texel，大球**被保守保留**（`Visible == 1`）！
     - 再对照一张全近 8×8 多 Mip 金字塔，断言同大球被正确剔除（`Visible == 0`）。
   - 这条测试用数学反例**铁证** GPU 端真的在选粗 Mip 而不是固定 `lod = 0.0`！

---

## 三、子任务 ③：新建纯 CPU `NanoMesh` 插件（`Plugins/NanoMesh/`）

**负责创建/修改的文件（严格限定，不触碰 `Plugins/GPUDriven/` 与 `Samples/RHIDemo/`）**：
- 新建 `Plugins/NanoMesh/CMakeLists.txt`
- 新建 `Plugins/NanoMesh/Public/NanoMesh/INanoMesh.h`
- 新建 `Plugins/NanoMesh/Private/NanoMeshBuilder.h`（内部算法实现）
- 新建 `Plugins/NanoMesh/Private/NanoMeshModule.cpp`
- 修改 `Plugins/CMakeLists.txt`（在 `Math` 之后、`GPUDriven` 之前 `add_subdirectory(NanoMesh)`）
- 修改 `Samples/Sandbox/CMakeLists.txt`（添加 `NanoMesh` 构建顺序依赖与 `NanoMesh.Interfaces` 头文件链接）
- 修改 `Samples/Sandbox/Private/Main.cpp`（新增 `TestNanoMeshPlugin()` 完整单测）

### `NanoMesh` 架构与接口规范

1. **CMake（模仿 `Plugins/Physics/CMakeLists.txt`）**：
   ```cmake
   maho_add_plugin(
       NAME NanoMesh
       TYPE Runtime
       HEADERS
           Public/NanoMesh/INanoMesh.h
           Private/NanoMeshBuilder.h
       SOURCES
           Private/NanoMeshModule.cpp
       INTERFACE_DEPS
           Math
       PRIVATE_DEPS
           Log.Interfaces
   )
   ```
   依赖极简：PE 导入表只能是 `MahoCore.dll + CRT + KERNEL32.dll`。

2. **Public ABI（`Public/NanoMesh/INanoMesh.h`）**：
   - 纯 C++20 POD / 值类型，零 RHI / 零 Render / 零三方头：
   - 常量：
     - `inline constexpr std::uint32_t KNanoMeshMaxClusterTriangles = 128;`
     - `inline constexpr std::uint32_t KNanoMeshMaxClusterVertices  = 64;`（或 `256`，推荐 `MaxClusterVertices = 128` 方便独立三角形切分，确保默认 `MaxTriangles <= 128`）
     - `inline constexpr std::uint32_t KNanoMeshInvalidGroup = 0xFFFFFFFFu;`
   - `struct FNanoMeshBuildInput`：
     - `std::span<const FVec3> Positions;`
     - `std::span<const FVec3> Normals;`
     - `std::span<const FVec2> UV0;`
     - `std::span<const std::uint32_t> Indices;`（3 的倍数）
     - `std::string_view DebugName;`
   - `struct FNanoMeshBuildOptions`：
     - `std::uint32_t MaxClusterTriangles = 64;`（限制在 `[4, 128]`）
     - `std::uint32_t MaxClusterVertices  = 128;`（限制在 `[12, 256]`）
     - `std::uint32_t MaxLodLevels        = 8;`
     - `float         TargetReduction     = 0.5f;`（每级组内目标减面比例，默认 50%）
   - `struct FNanoBoundingSphere`：`FVec3 Center{}; float Radius = 0.0f;`
   - `struct FNanoNormalCone`：`FVec3 Axis{ 0.0f, 0.0f, 1.0f }; float Cutoff = 1.0f;`（`Cutoff >= 1.0` 表示锥角 ≥ 90°，不可背面锥剔除）
   - `struct FNanoCluster`（trivially copyable）：
     - `std::uint32_t FirstIndex   = 0;`（在 `FNanoMeshAsset::Indices` 中的起始偏移）
     - `std::uint32_t IndexCount   = 0;`（三角形数 × 3）
     - `std::uint32_t VertexOffset = 0;`（在 `FNanoMeshAsset::Positions` 等数组中的基准顶点偏移，或直接引用共享顶点表，设 `VertexOffset = 0`、索引全局寻址更简洁高效！明确约定：`Indices[FirstIndex .. FirstIndex+IndexCount)` 直接索引 `FNanoMeshAsset::Positions`，`VertexOffset = 0`）
     - `std::uint32_t LodLevel     = 0;`
     - `std::uint32_t GroupId      = 0;`（所属简化分组）
     - `std::uint32_t GeneratingGroupId = KNanoMeshInvalidGroup;`（生成它的子分组，LOD 0 为 `Invalid`）
     - `FNanoBoundingSphere Bounds{};`（本 Cluster 自身包围球）
     - `FNanoBoundingSphere ParentBounds{};`（父 Group 的联合包围球——用于连续 LOD 切面判定，保证同组所有 Cluster 用同一球计算投影误差！）
     - `float SelfError   = 0.0f;`（LOD 0 为 `0.0f`，代表无误差）
     - `float ParentError = 1.0e30f;`（根 Cluster 设为 `+inf` / `1.0e30f`，代表永不再向上切；非根 Cluster 的 `ParentError` 严格 `>= SelfError`，且等于所属 Group 的单调误差）
     - `FNanoNormalCone NormalCone{};`
   - `struct FNanoClusterGroup`（trivially copyable）：
     - `std::uint32_t FirstCluster = 0;`
     - `std::uint32_t ClusterCount = 0;`
     - `std::uint32_t LodLevel     = 0;`
     - `FNanoBoundingSphere Bounds{};`
     - `float MaxParentError = 0.0f;`
   - `struct FNanoMeshAsset`（值语义容器，移动高效）：
     - `std::vector<FVec3> Positions;`
     - `std::vector<FVec3> Normals;`
     - `std::vector<FVec2> UV0;`
     - `std::vector<std::uint32_t> Indices;`（按 Cluster 连续排列，直接兼容 GPU MegaPool 一次上传！）
     - `std::vector<FNanoCluster> Clusters;`
     - `std::vector<FNanoClusterGroup> Groups;`
     - `std::uint32_t LodCount = 0;`
     - `FNanoBoundingSphere TotalBounds{};`
     - `[[nodiscard]] bool IsValid() const noexcept { return !Clusters.empty() && !Indices.empty(); }`
   - `class INanoMeshService`：
     - `virtual bool BuildClusterHierarchy(const FNanoMeshBuildInput& Input, const FNanoMeshBuildOptions& Options, FNanoMeshAsset& OutAsset) const = 0;`
     - `virtual void SelectCut(const FNanoMeshAsset& Asset, float ErrorThreshold, std::vector<std::uint32_t>& OutClusterIndices) const = 0;`（给定一个简化版统一误差阈值，评估 DAG 切面：`SelfError <= ErrorThreshold && ParentError > ErrorThreshold` —— 纯 CPU 参考切面，GPU 端用屏幕投影误差做完全同构判定！）
   - `[[nodiscard]] inline INanoMeshService* GetNanoMesh() noexcept { return GetService<INanoMeshService>(); }`

3. **工业级核心算法要求（全自研、零三方、完全确定性）**：
   - **Step 1 · 空间聚类切分（Meshlet Partitioning）**：
     - 对输入三角形按质心做 **Morton Code（Z-order 空间填充曲线）排序**，再按 `MaxClusterTriangles` 贪心合并为空间紧凑的 LOD 0 Clusters（完全确定性，同一输入两次构建逐字节一致！）。
     - 为每个 Cluster 计算精确 `FNanoBoundingSphere`（Ritter 或质心最大半径包围球，确保包住全部顶点）与 `FNanoNormalCone`。
   - **Step 2 · 邻接分组（Cluster Grouping）**：
     - 将当前层 Clusters 按共享顶点/空间邻近打包成每组 **2~4 个 Cluster** 的 `FNanoClusterGroup`（单剩余 Cluster 合并到最近组，若本层仅剩 1 个 Cluster 则收敛为根并终止循环）。
   - **Step 3 · 锁边界 QEM 边坍缩减面（Boundary-Locked Quadric Error Simplification）**：
     - 找出本组内部共享边 vs **组外边界边**（某条边只被组内 1 个三角形引用，或端点被组外其他 Cluster 的三角形引用 → 标记为**锁定边界顶点**）。
     - 计算每个顶点的 Garland-Heckbert **4×4 对称二次误差矩阵（Quadric）**（10 个 float）。
     - 优先队列按坍缩代价值从小到大迭代坍缩**非边界内部边**，目标将组内三角形数减半（约 `TargetReduction`），同时更新顶点位置/法线/UV（法线归一化）与 Quadric，记录本次简化的最大几何误差 `GroupError = sqrt(maxQuadricCost)`（加上极小 epsilon 确保严格单调：`MonotonicError = max(ChildMaxSelfError, GroupError) + 1e-5f`）。
     - **核心硬约束**：边界顶点绝对不移动、不坍缩，保证不同 Group 之间拼合时**零裂缝（Zero T-junctions / Cracks）**！
     - 若某组所有边都被锁死无法继续减面（例如极简模型或纯边界片），安全终止该层收敛，绝不死循环。
   - **Step 4 · 误差单调性与 ParentBounds 传播（Nanite DAG 切面完备性铁律）**：
     - 同一个 Group 内所有子 Cluster 共享完全相同的 `ParentBounds`（该组全部顶点的联合包围球）与 `ParentError = MonotonicError`；
     - 简化后重新切分出的父级 Cluster 继承 `SelfError = MonotonicError`；
     - 最终所有顶层（最高 LOD）Cluster 设 `ParentError = 1.0e30f`。
     - **数学保证**：对任意 `Threshold >= 0`，满足 `SelfError <= Threshold && ParentError > Threshold` 的 Cluster 集合构成 DAG 的一个**完备、无重叠、无遗漏的合法切面（Valid Cut）**！

4. **`MahoSandbox` 完整单测（`TestNanoMeshPlugin()`）**：
   - 独立安装 `NanoMesh.dll`（零 RHI/Render/Platform），验证 `GetNanoMesh()` 匿名解析成功；
   - 负向校验：空网格、非法索引、流长度不匹配均安全返回 `false`；
   - **真实高密网格构建**：程序生成一个 16×16 曲面网格（512 三角形）或 UV 球（~1024 三角形），调用 `BuildClusterHierarchy`：
     - 断言 `LodCount >= 2`（确实构建出多层 DAG，不只是平铺一层）；
     - 断言 LOD 0 全部 Cluster 三角形总数 `==` 输入三角形总数，且每个 Cluster `IndexCount/3 <= MaxClusterTriangles`；
     - 断言**误差严格单调**：每个 Cluster 满足 `ParentError > SelfError`，且父级三角形总数显著少于 LOD 0；
     - 断言**DAG 切面完备性**：
       - `Threshold = 0.0f` 时，`SelectCut` 恰好选出全部 LOD 0 Cluster；
       - `Threshold = 1.0e20f` 时，`SelectCut` 恰好选出全部顶层根 Cluster；
       - 中间多个随机/分位阈值下，`SelectCut` 非空且三角形数随阈值增大单调不增；
     - 断言**边界锁死**：所有跨组边界顶点坐标在简化后的父级 Cluster 中依然存在且未漂移；
     - 断言**确定性**：相同输入构建两次，Cluster 数量、索引数、Bounds、Error 完全一致；
   - 卸载后验证 `GetNanoMesh() == nullptr`。

---

## 四、验收命令（子任务完成后必须亲跑）

- **子任务 ②（HZB 多级 Mip）**：
  - `cmake --build --preset runtime-release --target GPUDriven MahoRHIDemo --parallel`（0 error / 0 warning）
  - `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`，包含新的 `P3.2g` 多级 Mip 反例断言）
  - `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
- **子任务 ③（NanoMesh 插件）**：
  - `cmake --preset runtime`（生成 NanoMesh 工程）
  - `cmake --build --preset runtime-release --target NanoMesh MahoSandbox --parallel`（0 error / 0 warning）
  - `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`，且总 checks 显著增加，包含 `TestNanoMeshPlugin` 全部断言）
