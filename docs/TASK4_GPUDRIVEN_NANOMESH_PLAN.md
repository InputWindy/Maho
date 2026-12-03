# 任务 ④ 执行单：GPU-Driven Pipeline 接入 NanoMesh Cluster-LOD

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Task 2（HZB 多级 Mip）与 Task 3（纯 CPU `NanoMesh` 插件）已验收提交。

---

## 一、硬性架构红线（不可违背）

1. **`Engine/` 零改动**：严禁改动 `Engine/` 下任何文件。
2. **零跨插件 `.lib` 依赖**：`GPUDriven.dll` 与 `NanoMesh.dll` 的 PE 导入表必须保持只有 `MahoCore.dll + CRT + KERNEL32.dll`。`Plugins/GPUDriven/CMakeLists.txt` 只能链接纯头文件接口 `NanoMesh.Interfaces`，绝不链接 `NanoMesh` 的 `.lib`。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**，必须只用 `edit` 或 `write` 工具。
4. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。
5. **100% 向后兼容**：原有全部 330 条 HighEnd / 256 条 Mobile / 1999 条 Sandbox 断言必须全部继续通过。
6. **不要执行 `git commit`**（留给架构师统一验收后提交）。

---

## 二、核心架构设计（零新增 SSBO，保持 Set 0 4 槽位不变）

### 1. CMake 与 ABI 扩展

- **`Plugins/GPUDriven/CMakeLists.txt`**：
  - `INTERFACE_DEPS` 增加 `NanoMesh.Interfaces`（纯头文件 target，只依赖 `Math`，且 `NanoMesh` 已在 `Plugins/CMakeLists.txt` 的 `GPUDriven` 之前配置）。
- **`Plugins/GPUDriven/Public/GPUDriven/IGPUDriven.h`**：
  - 引入 `#include <NanoMesh/INanoMesh.h>`（纯值头，无任何 GPU/RHI/三方依赖，完全守住 `IGPUDriven.h` 零 GPU 类型的红线）。
  - 新增纯值句柄：
    ```cpp
    struct FGPUDrivenNanoMeshHandle
    {
        std::uint32_t FirstRangeId = KGPUDrivenInvalidMeshId;
        std::uint32_t ClusterCount = 0;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return FirstRangeId != KGPUDrivenInvalidMeshId && ClusterCount > 0u;
        }
    };
    static_assert(std::is_trivially_copyable_v<FGPUDrivenNanoMeshHandle>);
    ```
  - 在 `IGPUDrivenService` 新增 4 个虚函数：
    1. `virtual FGPUDrivenNanoMeshHandle RegisterNanoMesh(const FNanoMeshAsset& Asset) = 0;`
       - 校验 `Asset.IsValid()`、顶点/索引流合法、且 `Ranges` 剩余容量 `>= Asset.Clusters.size()`（**注意**：NanoMesh 全部 Cluster 必须分配在连续的 range 槽 `[FirstRangeId, FirstRangeId + ClusterCount)`，如果中间回收空洞不够连续则直接追加到 `Ranges` 末尾，并校验不超过 `MaxMeshRanges`）。
       - **共享一次上传**：将 `Asset.Positions / Normals / UV0 / Indices` 作为**一个连续池窗口**量化并上传到 MegaPool（只占 1 份顶点显存 + 1 份索引显存，`UploadPoolWindow` 增量上传！）。
       - 为每个 `Cluster` 写入一条 `FGPUDrivenMeshRangeGpu`（`Flags = 1u`，`FirstIndex = PoolIndexBase + Cluster.FirstIndex`，`IndexCount = Cluster.IndexCount`，`VertexBase = PoolVertexBase`，`Min.xyz = MeshMin`，`Min.w = Cluster.SelfError`，`Extent.xyz = MeshExtent`，`Extent.w = Cluster.ParentError`，`LocalBounds = {Cluster.Bounds.Center, Cluster.Bounds.Radius}`，`ParentBounds = {Cluster.ParentBounds.Center, Cluster.ParentBounds.Radius}`）。
       - 记录一个内部 `FNanoMeshAllocation`（保存 `FirstRangeId`、`ClusterCount`、`VertexBase`、`VertexCount`、`IndexBase`、`IndexCount`），方便 `UnregisterNanoMesh` 一次性完整归还窗口。
    2. `virtual bool UnregisterNanoMesh(FGPUDrivenNanoMeshHandle Handle) = 0;`
       - 把整个共享顶点/索引窗口归还给 `VertexAllocator` / `IndexAllocator`，把全部 `ClusterCount` 个 range 标记为 dead（`RangeLive[i] = false`、`Ranges[i].IndexCount = 0`），并调用 `UploadMeshRanges()`。安全支持重复调用（幂等）。
    3. `virtual void AppendNanoMeshInstances(FGPUDrivenNanoMeshHandle Handle, const FGPUDrivenInstanceDesc& Template, std::vector<FGPUDrivenInstanceDesc>& OutInstances) const = 0;`
       - 便捷展开助手：给定一个物体的世界矩阵 `Template.Model`、材质、桶与 `Handle`，为该 NanoMesh 的每个 Cluster 生成一条 `FGPUDrivenInstanceDesc`：
         - `MeshId = Handle.FirstRangeId + ClusterIdx`；
         - `Model / Tint / Bucket / MaterialId / UserData` 继承 `Template`；
         - `BoundsCenter` = `Template.Model * vec4(Cluster.LocalBounds.xyz, 1.0)`（世界空间中心）；
         - `BoundsRadius` = `Cluster.LocalBounds.w * MaxBasisLength(Template.Model)`（世界空间半径，用于视锥与 HZB 剔除！）。
    4. `virtual void SetLodErrorThreshold(float NormalizedScreenError) = 0;` 与 `[[nodiscard]] virtual float GetLodErrorThreshold() const noexcept = 0;`
       - 控制 GPU Cluster-LOD 切面的归一化屏幕空间误差阈值（默认 `0.005f`，钳制到 `[1e-5f, 1.0f]`）。

### 2. GPU 结构与着色器同步（必须 3 处 Shader 全部同步为 80 B！）

- **`Plugins/GPUDriven/Private/GPUDrivenInternal.h`**：
  - `FGPUDrivenMeshRangeGpu` 升级为 **80 B**（`static_assert(sizeof(FGPUDrivenMeshRangeGpu) == 80)`）：
    ```cpp
    struct FGPUDrivenMeshRangeGpu
    {
        std::uint32_t FirstIndex = 0;
        std::uint32_t IndexCount = 0;
        std::uint32_t VertexBase = 0;
        std::uint32_t Flags      = 0; ///< bit 0 == 1: NanoMesh cluster (evaluate LOD cut)
        FVec4 Min{};                  ///< xyz = object AABB min, w = SelfError (object-space)
        FVec4 Extent{};               ///< xyz = object AABB extent, w = ParentError (object-space)
        FVec4 LocalBounds{};          ///< xyz = cluster local sphere center, w = radius
        FVec4 ParentBounds{};         ///< xyz = parent group local sphere center, w = radius
    };
    inline constexpr std::uint32_t KMeshRangeBytes = 80;
    static_assert(sizeof(FGPUDrivenMeshRangeGpu) == KMeshRangeBytes);
    ```
  - **UBO 零扩张技巧**：`FGPUDrivenCullView` 仍是 192 B！目前 `ViewBlock.CameraPos.W` 固定填 `1.0f` 没用到，改为传 **`LodErrorThreshold`**（`ViewBlock.CameraPos = FVec4{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z, LodErrorThreshold };`）！
  - 注意：`RegisterMesh`（传统整网格）写 `Range.Flags = 0u`、`Range.Min.W = 0.0f`、`Range.Extent.W = 1.0e30f`，保持 100% 向后兼容；注意原来 `RegisterMesh` 把 `RangeSlot` 存在 `Range.UserData` 再返回，改成局部变量 `const std::uint32_t RangeSlotId = static_cast<std::uint32_t>(RangeSlot);` 返回，不要覆盖 `Range.Flags`！
  - `UnregisterMesh` 对属于 NanoMesh 的 range 拒绝单独释放（避免误释放共享顶点窗口），或者按 `RangeVertexCount[MeshId] == 0` 跳过 `VertexAllocator.Free`（推荐后者 + `UnregisterNanoMesh` 统一归还共享窗口）。

- **`Plugins/GPUDriven/Private/GPUDrivenShaders.h`**：
  - **同时更新全部 3 处 `struct MeshRange` 为 80 B**：`KPhase2Shader`、`KCullShader`、`KVertexShader`！
    ```glsl
    struct MeshRange
    {
      uvec4 Range;        // x = FirstIndex, y = IndexCount, z = VertexBase, w = Flags (bit0 = ClusterLOD)
      vec4  Min;          // xyz = object-space AABB min, w = SelfError
      vec4  Extent;       // xyz = object-space AABB extent, w = ParentError
      vec4  LocalBounds;  // xyz = cluster local sphere center, w = radius
      vec4  ParentBounds; // xyz = parent group local sphere center, w = radius
    };
    ```
  - 在 `KCullShader` 和 `KPhase2Shader` 中新增完全同构的 `PassesClusterLodCut(Instance Inst, MeshRange Range)`：
    ```glsl
    bool PassesClusterLodCut(Instance Inst, MeshRange Range)
    {
      if ((Range.Range.w & 1u) == 0u)
      {
        return true; // traditional non-cluster mesh
      }
      const float Threshold = max(uView.uCameraPos.w, 1.0e-5);
      // Max uniform/non-uniform scale from the 3 basis columns of Model
      const float Sx = length(Inst.Model[0].xyz);
      const float Sy = length(Inst.Model[1].xyz);
      const float Sz = length(Inst.Model[2].xyz);
      const float MaxScale = max(max(Sx, Sy), Sz);

      // Transform the PARENT GROUP's joint sphere to world space.
      // CRITICAL: every child cluster in a group shares the EXACT same ParentBounds and ParentError,
      // and the generated parent cluster uses its own SelfError == that same MonotonicError.
      // To guarantee zero cracks at the exact transition boundary, evaluate BOTH SelfProj and ParentProj
      // using a consistent conservative sphere distance:
      //   - SelfError   projected at cluster's own sphere (or parent sphere: note for a valid cut
      //     where child's ParentError == parent's SelfError, evaluating BOTH with the group sphere
      //     that generated that error guarantees child exits at the EXACT frame parent enters!).
      // Here:
      //   - `ParentError` is the error of THIS cluster's parent group -> project with `Range.ParentBounds`;
      //   - `SelfError`   is the error of THIS cluster itself (generated by its child group, whose sphere
      //     is enclosed in `Range.LocalBounds` / `Range.ParentBounds`) -> project with `Range.LocalBounds`
      //     for SelfError, OR better: use `Range.LocalBounds` for SelfError and `Range.ParentBounds` for
      //     ParentError; and when `Range.Extent.w >= 1.0e29` (root cluster), ParentProj = 1.0e30 (always > Threshold).
      // Wait: to be mathematically watertight and prevent ANY gap/overlap when a child group's ParentBounds
      // is slightly larger than its generated parent cluster's LocalBounds:
      //   Use `Distance(ParentCenter) - ParentRadius` for ParentProj, and `Distance(LocalCenter) - LocalRadius`
      //   for SelfProj; note since LocalBounds is inside ParentBounds, let's check:
      //   Even simpler & 100% crack-free (exact UE Nanite formula!):
      //   In `NanoMeshBuilder`, a parent cluster's `Bounds` encloses its triangles, and its `GeneratingGroup`
      //   had `GeneratingGroup.Bounds` == every child's `ParentBounds`.
      //   If we simply compute `Dist = max(length(WorldCenter - Eye) - WorldRadius, 1.0e-3)` using:
      //   - for `SelfProj`:   `WorldSelfCenter / WorldSelfRadius` (when SelfError == 0 -> SelfProj = 0)
      //   - for `ParentProj`: `WorldParentCenter / WorldParentRadius` (when ParentError >= 1e29 -> 1e30)
      //   AND `ProjScaleY = abs(uView.uViewProj[1][1])` (cot(fovY/2); fallback 1.0 if 0).
      const float ProjScale = max(abs(uView.uViewProj[1][1]), 0.1);

      const vec3  SelfCenter   = (Inst.Model * vec4(Range.LocalBounds.xyz, 1.0)).xyz;
      const float SelfRadius   = Range.LocalBounds.w * MaxScale;
      const float SelfDist     = max(length(SelfCenter - uView.uCameraPos.xyz) - SelfRadius, 1.0e-3);
      const float SelfProj     = (Range.Min.w <= 0.0)
        ? 0.0
        : (Range.Min.w * MaxScale * ProjScale) / SelfDist;

      const vec3  ParentCenter = (Inst.Model * vec4(Range.ParentBounds.xyz, 1.0)).xyz;
      const float ParentRadius = Range.ParentBounds.w * MaxScale;
      const float ParentDist   = max(length(ParentCenter - uView.uCameraPos.xyz) - ParentRadius, 1.0e-3);
      const float ParentProj   = (Range.Extent.w >= 1.0e29)
        ? 1.0e30
        : (Range.Extent.w * MaxScale * ProjScale) / ParentDist;

      return (SelfProj <= Threshold) && (ParentProj > Threshold);
    }
    ```
  - **关键位置**：在 `KCullShader` 中，**在视锥剔除之后、HZB 遮挡测试之前**调用 `if (!PassesClusterLodCut(Inst, Range)) { return; }`（不在当前 LOD 切面的 Cluster 直接丢弃，既不画也不进 Phase-2 延迟队列！）。
  - 在 `KPhase2Shader` 中，**同样**在视锥剔除之后、HZB 重测之前调用 `if (!PassesClusterLodCut(Inst, Range)) { return; }`。
  - **在 Mobile 1.1 CPU 剔除分支（`GPUDrivenModule.cpp` `AddDrawPass` 的 `else` 分支）中**，同步加上完全一致的 CPU 版 `PassesClusterLodCut` 判定！

### 3. `RHIDemo` 端到端真机闭环验收（`P3.3`：NanoMesh → GPUDriven）

- **`Samples/RHIDemo/CMakeLists.txt`**：
  - `add_dependencies(MahoRHIDemo ... NanoMesh)`，并在 `target_link_libraries` 增加 `NanoMesh.Interfaces`（纯头文件）。
- **`Samples/RHIDemo/Private/Main.cpp`**：
  - 在 `RunGPUDrivenPoolTest` 中（确保 `NanoMesh` 已在 `StartupModules` 或通过 `Modules.Install("NanoMesh")` 可解析，先检查 `RHIDemo` 如何安装 `GPUDriven`，照样加上 `"NanoMesh"`！）；
  - 新增 **`P3.3: NanoMesh Cluster-LOD on GPU`** 验收块（位于 `P2.1b` 之后、`S2b` 最终画图断言之前，跑完后务必恢复 `Culled` 场景）：
    1. 用 `Maho::GetNanoMesh()` 对一个 16×16 曲面网格（512 三角形、`Z = 0.35 * sin(pi*x) * cos(pi*y)`，缩放至半径 ~2 m）调用 `BuildClusterHierarchy` 构建多层 DAG（`LodCount >= 2`）；
    2. 调用 `Driven->RegisterNanoMesh(NanoAsset)` 注册进 MegaPool，断言句柄合法、`ClusterCount == NanoAsset.Clusters.size()`；
    3. 调用 `Driven->AppendNanoMeshInstances(NanoHandle, Template, NanoInstances)` 展开并 `Driven->SetInstances(NanoInstances)`（**全过程只上传一次几何和一次实例表！**）；
    4. 设置合理阈值（例如 `Driven->SetLodErrorThreshold(0.01f)`）；
    5. **近处相机（`Eye = {0, 0, 3.0f}`）** 跑帧并回读：
       - 断言 `NearVisible > 0` 且在 HighEnd 下颜色目标真的光栅化出曲面像素（`NearLit > 100u`）；
    6. **远处相机（`Eye = {0, 0, 45.0f}`，不重新 `SetInstances`、只 `SetView`！）** 跑帧并回读：
       - 断言 **`FarVisible > 0 && FarVisible < NearVisible`**（同一份常驻 GPU Scene，仅拉远相机，GPU Compute Shader 自动无缝切换到更粗的 LOD Cluster 切面，可见 Cluster 数严格减少！）；
       - 同时校验稳态 G1：`BlockingUploadCount` 与 `ReadbackCount`（不含诊断回读）均为 0；
    7. 调用 `Driven->UnregisterNanoMesh(NanoHandle)` 释放全部共享池窗口与 range，断言返回 `true` 且 `GetPoolVertexCount()` 回到注册前水平（零泄漏）；
    8. 恢复默认 `SetLodErrorThreshold(0.005f)` 和 `Culled` 场景跑 3 帧，确保后续既有断言全绿。

---

## 三、本机验收命令（执行器必须全部亲跑）

1. `cmake --preset runtime`（刷新 RHIDemo 依赖）
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset editor-release --target NanoMesh GPUDriven MeshFeature MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
4. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`，`P3.3` 近/远 LOD 切换 + 光栅化全部通过）
5. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
6. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`）
7. `git diff --stat -- Engine/` 为空。
