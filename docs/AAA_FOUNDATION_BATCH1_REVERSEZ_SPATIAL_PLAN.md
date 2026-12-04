# 工业级 3A 空间加速与近似底座总规划（Batch 1：Reverse-Z + RHI 3D/Cube + SpatialAccel）

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `0442536`（Step 0 + VG Visibility Buffer & 流送池 + 独立 VirtualTexture SVT/RVT 已验收提交）

---

## 一、硬性架构红线（所有批次共同铁律）

1. **`Engine/` 零改动**：严禁修改 `Engine/` 目录下任何文件。
2. **严格独立功能模块原则**：
   - `Plugins/SpatialAccel` 是纯通用树加速插件（只依赖 `Math` + `RHI.Interfaces` + `Render.Interfaces` + `Log.Interfaces`，**严禁**引用 `NanoMesh`、`GPUDriven`、`VirtualTexture`、`VoxelSDF`、`SurfaceCache`）；
   - `Plugins/VirtualTexture` 与 `Plugins/NanoMesh` 继续与 `SpatialAccel` 互不感知；
   - `Plugins/GPUDriven` 可仅通过纯头文件接口 `SpatialAccel.Interfaces` 接入 TLAS/BLAS 层次遍历，**严禁**链接任何插件 `.lib`；
   - `dumpbin /DEPENDENTS` 核实 `SpatialAccel.dll`、`GPUDriven.dll`、`NanoMesh.dll`、`VirtualTexture.dll`、`RenderKit.dll`、`MeshFeature.dll` 均只导入 `MahoCore.dll + CRT + KERNEL32.dll`。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！全部使用 `edit` 或 `write` 工具。
4. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。
5. **不要执行 `git commit`**（留给架构师逐批独立验收后统一提交）。

---

## 二、子任务 1A：全引擎统一切换工业级 Reverse-Z + RHI 原生 `Texture3D` & `TextureCube`

### Part 1A-1：全引擎 Reverse-Z（近平面 = `1.0`，远平面 = `0.0`，公里级大世界零 Z-Fighting）
1. **`Plugins/Math/Public/Math/IMath.h`**：
   - 保持 `FMat4::Perspective` 签名完全不变，改为 **Vulkan 右手 Reverse-Z**（`z_ndc = 1` at `NearZ`, `z_ndc = 0` at `FarZ`）：
     ```cpp
     // Reverse-Z (near -> 1.0, far -> 0.0, Vulkan Y-down):
     //   z_view = -NearZ => z_clip = NearZ * FarZ / (FarZ - NearZ) + ... => z_clip / NearZ = 1.0
     //   z_view = -FarZ  => z_clip = 0.0 => z_ndc = 0.0
     Result.At(0, 0) = Focal / SafeAspect;
     Result.At(1, 1) = -Focal;
     Result.At(2, 2) = SafeNear / (SafeFar - SafeNear);
     Result.At(2, 3) = -1.0f;
     Result.At(3, 2) = (SafeFar * SafeNear) / (SafeFar - SafeNear);
     Result.At(3, 3) = 0.0f;
     ```
   - 顺手新增 `FMat4::PerspectiveInfiniteReverseZ(float FovYRadians, float Aspect, float NearZ)`（`At(2,2) = 0.0f`, `At(3,2) = SafeNear`，大世界无限远平面的工业级标准选项！）。
   - 验证一下 `ExtractFrustumPlanes`（Gribb-Hartmann，在 `MeshFeatureModule.cpp` 与 `RHIDemo/Main.cpp` 中）：
     - 在 Vulkan NDC `z ∈ [0, 1]` 下，原 Standard-Z 近平面是 `Row2`（`z_clip >= 0`）、远平面是 `Row3 - Row2`（`z_clip <= w_clip`）；
     - 切到 Reverse-Z 后，`z_clip ∈ [0, w_clip]` 的区间**完全没变**！只不过 `z_clip <= w_clip`（`Row3 - Row2`）变成了近平面、`z_clip >= 0`（`Row2`）变成了远平面！6 个向内平面的集合完全等价，任何点在 `[0, w]` 内都同时满足全部 6 条平面不等式！
2. **默认深度清理值与比较操作全仓统一（Reverse-Z：`ClearDepth = 0.0f`，`DepthCompareOp = Greater / GreaterOrEqual`）**：
   - `Plugins/RHI/Public/RHI/IRHI.h`：
     - `FRHIGraphicsPipelineDesc::DepthCompareOp` 默认值改为 `ERHICompareOp::Greater`；
     - `FRHIRenderingDepthAttachment::ClearDepth` 默认值改为 `0.0f`；
   - `Projects/DefaultGame/Plugins/RenderKit/Private/RenderKitModule.cpp`：`ClearDepth = 0.0f`；
   - `Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp`：`DepthCompareOp = ERHICompareOp::Greater`；
   - `Projects/JimaoGame/Plugins/JimaoRender/Private/JimaoRenderPasses3D.cpp` & `JimaoRenderModule.cpp`：`ClearDepth = 0.0f`、`Less -> Greater`、`LessOrEqual -> GreaterOrEqual`（同时查一下 Jimao 天空盒如果写 `z = 1.0` 要改成 `z = 0.0`！请先 `grep` 检查 `JimaoRender` 里的天空盒 shader）；
   - `Plugins/GPUDriven/Public/GPUDriven/Hzb.h` & `Private/GPUDrivenShaders.h` & `Private/GPUDrivenModule.cpp`：
     - **HZB 归约与遮挡测试切为 Reverse-Z 保守 MIN 归约！**
       - `Hzb.h`：`BuildPyramid` 2×2 归约改为 **`MIN`**（父像素取 4 个子像素的最小深度 = 最远遮挡深度，奇边界忽略仍严格保守！）；`IsOccluded` 改为 `MaxZ < MinOccluder`（物体最近面在 Reverse-Z 下是最大 Z，物体整体在遮挡物之后 ⇔ `NearZ < MinOccluder`！）；
       - `KHzbShader`（`GPUDrivenShaders.h`）：2×2 归约改为 **`min`**；
       - `KCullShader` & `KPhase2Shader`：`OccludedByPyramid` 中 5 点采样取 **`min`**（`uint MinOccluder = 65535u; MinOccluder = min(MinOccluder, Sample16);`），判定改为 **`Near16 < MinOccluder`**（Reverse-Z 下更近的深度更大，当物体最近点 `Near16` 严格小于最远遮挡深度 `MinOccluder` 时才安全剔除！）；
       - `HzbFallback`（1×1 全远兜底纹理）：初始化字节改为 **`{0, 0, 0, 255}`**（Reverse-Z 下 `0` 代表最远背景，永不误剔！）；
       - `GPUDrivenModule.cpp`：绘制管线 `DepthCompareOp = ERHICompareOp::Greater`，`ClearDepth = 0.0f`；
   - **同步更新全部既有测试中的深度预期**：
     - `Samples/Sandbox/Private/Main.cpp:1014` 附近：`FMat4::Perspective` 断言更新为 Reverse-Z（近平面 `z_ndc ≈ 1.0f`，远平面 `z_ndc ≈ 0.0f`），并新增 `PerspectiveInfiniteReverseZ` + 10 km 远距深度分离精度断言（`z(9000m) > z(10000m)` 且精度无塌陷！）；
     - `Samples/RHIDemo/Private/Main.cpp`：
       - 检查所有硬编码 `ClearDepth = 1.0f`、`LessOrEqual`、以及合成 HZB 测试纹理（`P3.1` / `P3.2` / `P3.2e` / `P3.2g` / `P3.4DepthOnly`）：在 Reverse-Z 下，`0xFFFF` = 近（遮挡），`0x0000` = 远（背景/无遮挡），`DepthOnly` 读回断言非全 0（写入了 `> 0` 的几何深度）！逐个核对，确保每条 HZB 单元测试都在 Reverse-Z 语义下严格成立（绝不是放水改弱断言！）。

### Part 1A-2：RHI 原生 `Texture3D` 与 `TextureCube`（零破坏扩展 `FRHITextureDesc`）
**修改文件**：
- `Plugins/RHI/Public/RHI/IRHI.h`
- `Plugins/RHI/Private/VulkanTypes.h`
- `Plugins/RHI/Private/VulkanResources.h`
- `Plugins/RHI/Private/VulkanResources.cpp`
- `Plugins/RHI/Private/VulkanCommandList.cpp`

**精确设计**：
1. **`IRHI.h`**：
   - 新增维度枚举：
     ```cpp
     enum class ERHITextureDimension : std::uint8_t
     {
         Texture2D   = 0,
         Texture3D   = 1,
         TextureCube = 2,
     };
     ```
   - `FRHITextureDesc` 末尾追加带默认值的 2 个字段（100% 向后兼容所有现有 2D 纹理）：
     ```cpp
     std::uint32_t        Depth     = 1;
     ERHITextureDimension Dimension = ERHITextureDimension::Texture2D;
     ```
   - 约定：
     - `Texture3D`：`Depth >= 1`，`VK_IMAGE_TYPE_3D`，`VK_IMAGE_VIEW_TYPE_3D`，`arrayLayers = 1`；若带 `Storage` 且 `MipLevels > 1`，每级 `StorageMipViews` 同样用 `VK_IMAGE_VIEW_TYPE_3D` + `baseMipLevel = Mip, levelCount = 1`；
     - `TextureCube`：`Width == Height`，`Depth = 1`，`VK_IMAGE_TYPE_2D`，`flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT`，`arrayLayers = 6`，主视图 `VK_IMAGE_VIEW_TYPE_CUBE`（`layerCount = 6`）；若带 `Storage`，`StorageMipViews` 使用 `VK_IMAGE_VIEW_TYPE_2D_ARRAY`（`layerCount = 6`）以便 Compute Shader 用 `image2DArray` 写 6 个面！
2. **`VulkanTypes.h`**：
   - `RecordImageBarrier` 增加可选参数 `std::uint32_t BaseArrayLayer = 0, std::uint32_t LayerCount = VK_REMAINING_ARRAY_LAYERS`（默认 `VK_REMAINING_ARRAY_LAYERS` 覆盖全部 6 个 Cube 面，防止 Cube 纹理转换漏层报 Validation Error！）；
   - 注意核查 `VulkanResources.cpp` 中所有 `RecordImageBarrier` 与 `CopyThroughStagingToImage`：
     - `CopyThroughStagingToImage` 和 `FVulkanCommandList::CopyBufferToTexture` 对 `Texture3D` 正确计算 3D 字节数 `Width * Height * Depth * bpp`（`Region.Extent.Depth == 0` 时解析为 `max(1u, Entry.Depth >> Region.MipLevel)`！）、对 `TextureCube` 正确支持 `Region.BaseArrayLayer ∈ [0, 5]` 和 `Region.LayerCount`（默认 1 层上传指定面，或 6 层一次上传全部 6 面，总字节 `W * H * LayerCount * bpp`）！
3. **`RHIDemo` 新增 `S0_Texture3DAndCube` 真机单测（HighEnd & Mobile 均运行！）**：
   - **Texture3D 验证**：创建 `8×8×8` `R8_UNorm`（`Sampled | Storage | TransferDst`）3D 纹理，用 `CopyBufferToTexture` 非阻塞写入局部 `4×4×4` 子砖块（偏移 `(2,2,2)`），Compute Shader 用 `sampler3D` 采样验证读出值精确匹配（且 `BlockingUploadCounter` 增量 0），再用 `image3D` Compute 写入并验证读写闭环；
   - **TextureCube 验证**：创建 `8×8` `R8G8B8A8_UNorm` `TextureCube`（6 面，`Sampled | TransferDst`），用 `CopyBufferToTexture` 给 6 个面分别上传 6 种唯一颜色（`BaseArrayLayer = 0..5`），Compute Shader 用 `samplerCube` 朝 `±X / ±Y / ±Z` 6 个方向采样写回 `GpuToCpu` 缓冲，断言 6 个方向采样结果与 6 个面颜色**逐像素 100% 匹配**；
   - 销毁所有临时资源，断言 `validationErrors == 0`、`0 leaked handles`。

---

## 三、子任务 1B：新建独立插件 `Plugins/SpatialAccel/`（64 B 双子节点内联 BVH + SAH BLAS + Refit/LBVH TLAS + GPU 层次遍历）

### 1. 插件落位与 CMake
- 新建 `Plugins/SpatialAccel/CMakeLists.txt`：
  ```cmake
  maho_add_plugin(
      NAME SpatialAccel
      TYPE Runtime
      HEADERS
          Public/SpatialAccel/ISpatialAccel.h
          Private/BvhBuilder.h
      SOURCES
          Private/SpatialAccelModule.cpp
      INTERFACE_DEPS
          Math
          RHI.Interfaces
      PRIVATE_DEPS
          Render.Interfaces
          Log.Interfaces
  )
  ```
- 在 `Plugins/CMakeLists.txt` 中 `Render` 之后加入 `add_subdirectory(SpatialAccel)`；
- **严格独立红线**：`Plugins/SpatialAccel` **严禁**引用 `NanoMesh`、`GPUDriven`、`VirtualTexture`；PE 导入表只能是 `MahoCore.dll + CRT + KERNEL32.dll`。

### 2. 工业级 64 B 缓存行对齐节点布局（`Public/SpatialAccel/ISpatialAccel.h`）
```cpp
/// @brief 64-byte cache-line aligned BVH2 node with INLINED child AABBs + Stackless MissLink.
///
/// Layout (std430, exact 64 B == 1 GPU cache line):
///   vec4 LeftMin_LeftIdx   (xyz = left child AABB min,  w = floatBitsToUint: left child node idx, or ~(firstLeaf) if leaf)
///   vec4 LeftMax_RightIdx  (xyz = left child AABB max,  w = floatBitsToUint: right child node idx, or ~(firstLeaf) if leaf)
///   vec4 RightMin_Counts   (xyz = right child AABB min, w = bitfield: bits 0..15 = leftLeafCount, bits 16..31 = rightLeafCount)
///   vec4 RightMax_MissLink (xyz = right child AABB max, w = floatBitsToUint: DFS preorder skip/miss node index, 0xFFFFFFFF = end)
struct alignas(16) FSpatialBvhNode
{
    FVec3         LeftMin{};
    std::uint32_t LeftChild  = 0xFFFFFFFFu; ///< internal node index, or leaf start index when LeftCount > 0
    FVec3         LeftMax{};
    std::uint32_t RightChild = 0xFFFFFFFFu; ///< internal node index, or leaf start index when RightCount > 0
    FVec3         RightMin{};
    std::uint32_t LeafCounts = 0;           ///< low 16b = LeftCount (0 => internal), high 16b = RightCount (0 => internal)
    FVec3         RightMax{};
    std::uint32_t MissLink   = 0xFFFFFFFFu; ///< stackless skip link (next sibling / ancestor right)
};
static_assert(sizeof(FSpatialBvhNode) == 64 && std::is_trivially_copyable_v<FSpatialBvhNode>);
```
- **纯值构建数据结构**：
  - `FSpatialAabb { FVec3 Min; FVec3 Max; }`
  - `FSpatialRay { FVec3 Origin; FVec3 Direction; float TMin = 0.0f; float TMax = 1.0e30f; }`
  - `FSpatialHit { std::uint32_t PrimitiveId = 0xFFFFFFFFu; float Distance = 1.0e30f; bool bHit = false; }`
  - `FSpatialBvh`（含 `std::vector<FSpatialBvhNode> Nodes;`、`std::vector<std::uint32_t> PrimIndices;`、`std::vector<std::uint32_t> ParentNode;`、`std::vector<FSpatialAabb> LeafBounds;`、`FSpatialAabb RootBounds;`）
- **核心算法（全部纯 C++20 确定性实现于 `Private/BvhBuilder.h`）**：
  1. **静态 Binned-SAH 构建（`BuildStaticBvh`）**：16-Bin Surface Area Heuristic，自动选最优切分轴与桶，叶子最大 4 个图元，生成 64 B 双子节点内联节点 + 完整 DFS `MissLink`；
  2. **动态 Morton LBVH 构建（`BuildDynamicLBVH`）**：30-bit Morton Code 排序 + 确定性基数树构建，专为每帧大规模增删动态 TLAS 设计；
  3. **原地 $O(N)$ Refit（`RefitBvh`）**：接收更新后的 `LeafBounds`，自底向上原地重算所有内部节点 `LeftMin/LeftMax/RightMin/RightMax`（零内存分配！）；
  4. **CPU 精确查询（供物理/射线/测试 Oracle 验证）**：
     - `QueryRay(Bvh, Ray, OutHit)`（使用短栈/无栈遍历 + 距离近端优先排序，返回精确最近命中）；
     - `QueryFrustum(Bvh, FrustumPlanes[6], OutPrimitiveIds)`（整子树视锥拒绝剪枝！）；
     - `QuerySphere(Bvh, Center, Radius, OutPrimitiveIds)`；
  5. **GPU 侧 TLAS 上传与标准 GLSL 遍历代码常量（`KSpatialBvhGlsl`）**：
     - `UploadBvhToGpu(const FSpatialBvh& Bvh, FRHIBufferHandle& InOutNodeBuffer, FRHIBufferHandle& InOutPrimBuffer)`（复用/按需扩容 `Storage | TransferDst` 缓冲，返回句柄，并配 `DestroyGpuBvh(...)` 防止泄漏）；
     - `KSpatialBvhGlsl`：提供 GPU Compute 可直接包含的 64 B `BvhNode` struct、Ray-AABB slab 测试、Frustum-AABB 测试与遍历辅助函数！

### 3. `Plugins/GPUDriven` 接入 `SpatialAccel`：TLAS 层次实例剔除（1 物体 = 1 行层次剪枝！）
- `Plugins/GPUDriven/CMakeLists.txt`：`PRIVATE_DEPS` 加入纯头文件接口 `SpatialAccel.Interfaces`（**零 `.lib`，PE 导入表不变**）。
- 在 `Plugins/GPUDriven/Private/GPUDrivenModule.cpp`：
  - 当场景实例数达到阈值或启用 TLAS 模式时（在 `IGPUDrivenService` 新增开关 `SetHierarchicalCullingEnabled(bool bEnabled)`，默认 `true`，并新增查询 `GetLastFrameBvhStats()` 返回 `{ NodeCount, CulledSubtrees, TestedNodes }` 或通过统计接口暴露）：
  - 当实例集变化（`SetInstances`）时，调用 `GetSpatialAccel()->BuildDynamicLBVH(InstanceBounds, SceneTlas)` 构建 64 B TLAS；当增量更新（`UpdateInstances`）时，调用 `RefitBvh` 原地更新！
  - 上传 TLAS 节点缓冲到 GPU，并在 `GPUDriven` 中提供 **GPU 层次剔除 Pass（`GPUDriven.BvhCull`）**：对高密大场景（如 `P4.1` 100k 实例），Compute Shader 从 TLAS 顶层做视锥剪枝，整棵视锥外子树直接跳过，不再让每个视锥外实例单独跑完整流程！
  - **严格兼容**：如果进程未安装 `SpatialAccel.dll`（`GetSpatialAccel() == nullptr`），自动无缝退回现有平铺 `KCullShader`，不报错、不回归！

---

## 四、验收命令（必须全部亲跑，0 Error / 0 Warning / 0 Leak）

1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target SpatialAccel NanoMesh GPUDriven VirtualTexture RenderKit MeshFeature MahoSandbox MahoRHIDemo MahoScene3DDemo --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target SpatialAccel NanoMesh GPUDriven VirtualTexture RenderKit MeshFeature MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`，包含 Reverse-Z 10 km 精度断言 + `TestSpatialAccelPlugin()` 全面单测：SAH BLAS vs 暴力 Oracle 100% 一致、LBVH、Refit 后重测一致、Frustum/Sphere 剪枝率验证、确定性）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`，含 `S0_Texture3DAndCube` + Reverse-Z 全部 HZB/VisBuffer/VG/VT 测试 + `SpatialAccel` GPU BVH 剔除验证）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
8. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=20 --test-hotreload`（Reverse-Z 下全绿，0 错 0 泄漏）
9. `build\editor\bin\Release\MahoAgentHost.exe --headless --frames=12 --test-assets --test-capture`（Reverse-Z 下真实渲染出图 `captureOverBackdrop > 0`，`failures=0 validation 0/0`，0 泄漏）
10. `dumpbin /DEPENDENTS` 核实 `SpatialAccel.dll`、`GPUDriven.dll` 仅导入 `MahoCore.dll + CRT + KERNEL32.dll`；`git diff --stat -- Engine/` 为空。
