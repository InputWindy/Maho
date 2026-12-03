# 多顶点流重构执行单：NanoMesh 通用属性流 + GPUDriven 接入 IVertexFactory

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `5036fee`（任务 ①②③④ 全部验收通过）

---

## 一、硬性架构红线（不可违背）

1. **`Engine/` 和 `Plugins/Render/` 零改动**：严禁改动 `Engine/` 和 `Plugins/Render/` 下任何文件（`VertexFactory.h` 已经完整提供了 `FMeshGeometry`、`IVertexFactory`、`EVertexAttributeType`、`EVertexFactoryPassType`）。
2. **纯 CPU 边界红线**：`Plugins/NanoMesh/` 严禁引入 `<RHI/IRHI.h>` 或 `<Render/VertexFactory.h>`！`NanoMesh.dll` PE 导入表必须保持只有 `MahoCore.dll + CRT + KERNEL32.dll`。
3. **零跨插件 `.lib` 依赖**：`GPUDriven.dll` PE 导入表必须保持只有 `MahoCore.dll + CRT + KERNEL32.dll`（所有跨插件交互均走纯头文件 `*.Interfaces` + `GetService`）。
4. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！必须全部使用 `edit` 或 `write` 工具。
5. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。
6. **100% 向后兼容**：原有全部 352 HighEnd / 277 Mobile / 1999 Sandbox 断言必须全部继续通过。
7. **不要执行 `git commit`**（留给架构师统一验收后提交）。

---

## 二、Part A：`Plugins/NanoMesh` 升级为通用 SoA 属性流表（纯 CPU，零 RHI 依赖）

### 1. 修改 `Plugins/NanoMesh/Public/NanoMesh/INanoMesh.h`
1. 新增两个纯值枚举（遵循引擎 `Type` 命名规则，绝不用 `Kind`）：
   ```cpp
   /// @brief Semantic identity of a per-vertex attribute stream (mirrors `EVertexAttributeType` ordinals
   ///        without pulling `<Render/VertexFactory.h>` or `<RHI/IRHI.h>` into this pure-CPU plugin).
   enum class ENanoAttributeType : std::uint8_t
   {
       Normal      = 1, ///< 3 floats (unit vector, re-normalized on edge collapse).
       Tangent     = 2, ///< 4 floats (xyz = unit tangent, w = handedness +/-1).
       UV0         = 3, ///< 2 floats.
       UV1         = 4, ///< 2 floats.
       Color       = 5, ///< 4 floats (RGBA).
       BoneIndices = 6, ///< 4 floats or packed indices (discrete dominant on collapse).
       BoneWeights = 7, ///< 4 floats (linear + re-normalize sum on collapse).
       Custom0     = 8, ///< 1..4 floats (caller-defined).
   };

   enum class ENanoInterpolationType : std::uint8_t
   {
       Linear           = 0, ///< Component-wise lerp (UV0 / UV1 / Color / Custom0).
       NormalizedVec3   = 1, ///< Lerp xyz then normalize (Normal).
       TangentVec4      = 2, ///< Lerp xyz then normalize; keep dominant endpoint's handedness w (+/-1).
       DiscreteDominant = 3, ///< Copy from the dominant endpoint without blending (BoneIndices / discrete IDs).
   };
   ```
2. 新增输入/输出属性流描述符：
   ```cpp
   /// @brief Non-owning view of one input attribute stream (SoA float array, `VertexCount * ComponentCount`).
   struct FNanoAttributeStreamView
   {
       ENanoAttributeType     AttributeType     = ENanoAttributeType::UV0;
       ENanoInterpolationType InterpolationType = ENanoInterpolationType::Linear;
       std::uint32_t          ComponentCount    = 0; ///< 1..4
       std::span<const float> Data;                  ///< Exact length == VertexCount * ComponentCount.
   };

   /// @brief Owned output attribute stream stored inside `FNanoMeshAsset`.
   struct FNanoAttributeStream
   {
       ENanoAttributeType     AttributeType     = ENanoAttributeType::UV0;
       ENanoInterpolationType InterpolationType = ENanoInterpolationType::Linear;
       std::uint32_t          ComponentCount    = 0; ///< 1..4
       std::vector<float>     Data;                  ///< Exact length == VertexCount * ComponentCount.
   };
   ```
3. 扩展 `FNanoMeshBuildInput`（**完全保留原有 `Normals` / `UV0` 字段向后兼容**）：
   - 新增：`std::span<const FNanoAttributeStreamView> ExtraAttributes;`
   - 校验规则：
     - 每条 `ExtraAttributes` 的 `ComponentCount` 必须在 `[1, 4]`，`Data.size()` 必须等于 `Positions.size() * ComponentCount`，且全部元素 `std::isfinite`；
     - 不允许重复的 `AttributeType`（如果与显式非空的 `Normals` / `UV0` 语义冲突，或 `ExtraAttributes` 内部重名，直接返回 `false` 拒绝）。
4. 扩展 `FNanoMeshAsset`（**完全保留原有 `Normals` / `UV0` 字段向后兼容**）：
   - 新增：`std::vector<FNanoAttributeStream> Attributes;`（按 `AttributeType` 升序存放**全部**属性流：包含 `Normal`、`UV0` 以及所有 `ExtraAttributes`！同时为向后兼容，同步填充旧的 `Asset.Normals` / `Asset.UV0` 字段）。
   - 新增便捷查询方法：
     ```cpp
     [[nodiscard]] const FNanoAttributeStream* FindAttribute(ENanoAttributeType Type) const noexcept;
     [[nodiscard]] bool HasAttribute(ENanoAttributeType Type) const noexcept { return FindAttribute(Type) != nullptr; }
     ```
   - `Clear()` 同步清空 `Attributes`。

### 2. 升级 `Plugins/NanoMesh/Private/NanoMeshBuilder.h`
- 统一在构建期用 `std::vector<FNanoAttributeStream> Streams` 存放所有属性流（包括 `Normal` / `UV0` 和 `ExtraAttributes`）：
  - 若输入未提供 `Normal`（既没填 `Input.Normals` 也没在 `ExtraAttributes` 提供 `Normal`），自动推导平滑法线并放入 `Streams`；
  - 若输入未提供 `UV0`，自动生成全 0 `UV0` 并放入 `Streams`；
  - 所有 `ExtraAttributes` 全部校验并拷贝进 `Streams`。
- **QEM 边坍缩通用插值**（`InterpolateAttributes(Streams, IdxA, IdxB, WeightB)`）：
  - 当边 `(A, B)` 坍缩到新位置 `P_new` 时，计算权重 `t = clamp(dot(P_new - P_A, P_B - P_A) / max(|P_B - P_A|^2, 1e-12), 0, 1)`（即中点为 0.5，端点 A 为 0，端点 B 为 1），遍历每条流按 `InterpolationType` 写入新顶点：
    - `Linear`：逐分量 `(1 - t) * a + t * b`；
    - `NormalizedVec3`：前 3 分量 lerp 后归一化（退化时回退端点 A 或 `{0,0,1}`）；
    - `TangentVec4`：前 3 分量 lerp 后归一化，第 4 分量取 `t < 0.5f ? a[3] : b[3]`（绝不对 `±1` 手性做线性平均变成 0！）；
    - `DiscreteDominant`：整条属性直接从 `t < 0.5f ? A : B` 拷贝（绝不把骨骼索引混成小数！）。
- 构建结束后：
  - `OutAsset.Attributes` 按 `AttributeType` 升序存储全部流（确定性顺序）；
  - 同步镜像 `Normal` → `OutAsset.Normals`、`UV0` → `OutAsset.UV0`，保证老代码 100% 兼容。

### 3. `MahoSandbox` 新增多属性流单测（`Samples/Sandbox/Private/Main.cpp`）
在 `TestNanoMeshPlugin()` 中新增一组断言：
- 构造 16×16 曲面并附带 **`Tangent`（4 floats，`TangentVec4`，手性 `+1.0f`）、`UV1`（2 floats，`Linear`）、`Color`（4 floats，`Linear`）、`BoneIndices`（4 floats，`DiscreteDominant`，整数值如 `3.0f / 7.0f`）** 四条 `ExtraAttributes`；
- 校验：
  1. 负向测试：长度错配 / 重复 `AttributeType` / `ComponentCount == 0` / NaN 均被拒绝返回 `false`；
  2. 构建成功，`HasAttribute(Tangent/UV1/Color/BoneIndices)` 全为 `true`，每条流长度精确等于 `Asset.Positions.size() * ComponentCount`；
  3. 遍历简化出的父级顶点：
     - `Tangent` 的 `xyz` 均为单位长度（`|len - 1| < 1e-3`），`w` 严格等于 `+1.0f`（没有被平均成非 `±1`）；
     - `Color` 与 `UV1` 全部落在输入值域内且有限；
     - `BoneIndices` 每一个分量都严格属于输入的离散整数集合（没有被插值成小数！）；
  4. 两次构建全部 `Attributes` 字节级确定性一致。

---

## 三、Part B：`Plugins/GPUDriven` MegaPool 多流化 + 接入 `IVertexFactory`

### 1. 架构设计（利用引擎已有 `Plugins/Render/Public/Render/VertexFactory.h`，零改动 `Render`）
1. **MegaPool 支持 5 条独立 SoA 流**（兼容现有 3 条量化流 + 新增 2 条可选扩展流）：
   - `Position`：`UNorm16x4`（8 B/顶点，loc 0，必选）
   - `Normal`：`SNorm16x2`（4 B/顶点，loc 1，必选）
   - `UV0`：`UNorm16x2`（4 B/顶点，loc 2，必选）
   - **`Tangent`**：`Float4`（16 B/顶点，loc 3，对齐 `FLocalVertexFactory` / `FJimaoVertexFactory`！当网格未提供 Tangent 时填默认 `{1, 0, 0, 1}`）
   - **`Color`**：`Float4`（16 B/顶点，loc 5，顶点色流！当网格未提供 Color 时填默认 `{1, 1, 1, 1}`；**注意**：`GetVertexAttributeLocation(Color) == 5`，与 `VertexFactory.h:129` 严格一致！）
   - （同样保持按需增量上传 `UploadPoolWindow`——注意 `P1.2` 的字节计数断言！**重要细节**：为了不破坏原有 `P1.2` 精确字节计数断言 `8 * (8+4+4) + 36*4 = 272 B/cube`：**仅当至少注册过一个带 `Tangent` 或 `Color` 扩展流的网格时才惰性创建并上传对应的扩展池缓冲**，或者 `GetUploadedBytesTotal()` 仍然如实统计所有实际上传字节，而在无扩展流时 `TangentBuffer`/`ColorBuffer` 不做无意义的默认上传——**推荐惰性扩展流策略**：
     - 基础 3 流（Position / Normal / UV0）+ Index 始终存在；
     - `TangentBuffer` 和 `ColorBuffer` **按需创建**（或创建后只对携带该属性的网格上传；或者在 `EnsurePoolCapacity` 中，只有 `bHasTangentStream` / `bHasColorStream` 为 true 时才分配并上传，未注册过带扩展属性的网格时 **0 字节额外显存、0 字节额外上传**，完美兼容 `P1.2` 的 272 B 精确断言，同时一旦注册带 Tangent/Color 的网格，自动补齐历史顶点默认值并切入多流模式！）。）
2. **公开 `FMeshGeometry` 快照与内置 `FGPUDrivenVertexFactory`（`IVertexFactory` 真正接入！）**：
   - 在 `Plugins/GPUDriven/Public/GPUDriven/IGPUDrivenStage.h`（这里已有 `<RHI/IRHI.h>`，可安全引入 `<Render/VertexFactory.h>` —— 注意检查 `Plugins/GPUDriven/CMakeLists.txt` 把 `Render.Interfaces` 加入 `INTERFACE_DEPS`，它是纯头文件接口，不引入任何 `.lib`！）：
     - 在 `IGPUDrivenStage.h` 新增只读查询接口（或加到现有接口 / 新纯接口 `IGPUDrivenGeometryView`）：
       - 建议在 `IGPUDrivenStage.h` 中新增一个轻量的 `IGPUDrivenVertexPolicy` 或直接扩展 `FGPUDrivenMeshDesc` / `IGPUDrivenStageRegistry`？为了不破坏任何已有调用方：
       - 在 `IGPUDriven.h`（保持零 RHI！）：
         - `FGPUDrivenMeshDesc` 新增可选字段（默认空 span，向后兼容）：
           - `std::span<const FVec4> Tangents;`（可选，空表示无切线）
           - `std::span<const FVec4> Colors;`（可选，空表示无顶点色）
         - `FGPUDrivenViewDesc` 新增可选字段：
           - `bool bDepthOnly = false;`（**`true` 时该视图自动走 `EVertexFactoryPassType::PositionOnly` 深度/阴影纯位置绘制路径**——只绑定 Position 1 条流，不绑 Normal/UV0/Tangent/Color，也不输出颜色附件或用极简 DepthOnly Fragment/VS！）
       - 在 `IGPUDrivenStage.h`（已有 RHI，增加 `#include <Render/VertexFactory.h>`）：
         - 新增纯接口 `IGPUDrivenVertexFactoryAccess`（通过 `GetGPUDrivenVertexFactoryAccess()` 匿名解析）：
           - `[[nodiscard]] virtual FMeshGeometry GetPoolGeometry() const noexcept = 0;`（把当前 MegaPool 的全部活跃流实时组装成标准引擎 `FMeshGeometry`！）
           - `[[nodiscard]] virtual const IVertexFactory* GetActiveVertexFactory() const noexcept = 0;`
           - `virtual void SetVertexFactory(const IVertexFactory* CustomFactory) = 0;`（`nullptr` 切回内置默认 `FGPUDrivenVertexFactory`，非空时允许项目——如 `DefaultGame` / `JimaoGame`——直接插入自定义 `IVertexFactory`！）
3. **内置 `FGPUDrivenVertexFactory : public IVertexFactory`**：
   - 实现于 `GPUDrivenModule.cpp` 内部，遵守 `VertexFactory.h` 的全部契约：
     - `EVertexFactoryPassType::PositionOnly`：只绑 `EVertexAttributeType::Position`（1 条绑定、1 个属性、8 B/顶点，`location = 0`）+ IndexBuffer；
     - `EVertexFactoryPassType::Default`：按顺序绑定 `Position (loc 0)`、`Normal (loc 1)`、`UV0 (loc 2)`，以及当 `Geometry` 携带时自动追加 `Tangent (loc 3)`、`Color (loc 5)`！
   - **`EnsureDrawPipeline` 和 `AddDrawPass` 彻底去掉手写 `Bindings[3]/Attributes[3]` 和手写 `BindVertexBuffer(0..2) + BindIndexBuffer`**！
     - 改由 `ActiveFactory->BuildInputLayout(PoolGeometry, PassType, Layout)` 派生 PSO 的 `VertexBindings` / `VertexAttributes`；
     - 改由 `ActiveFactory->BindStreams(List, PoolGeometry, PassType)` 完成绘制期顶点流 + 索引缓冲绑定！
   - **着色器多流 + `PositionOnly` 支持（`GPUDrivenShaders.h`）**：
     - `KVertexShader` 升级为 header + body 变体（跟 `KFragmentShader` 一样干净，确保 `#version 450` 始终在首行）：
       - `PositionOnly` 变体（深度/阴影专用）：只声明 `layout(location = 0) in vec3 aPosition;`，只输出 `gl_Position`，配合极简空 Fragment（或单输出颜色），验证只绑 1 条流即可无 Validation Error 渲染深度！
       - `Default` 变体：基础 3 流 + 可选 `#define GD_VERTEX_TANGENT 1`（`location = 3 in vec4 aTangent`）+ `#define GD_VERTEX_COLOR 1`（`location = 5 in vec4 aColor`，在 FS 里乘进最终颜色 `vVertexColor.rgb`！这样当网格带了顶点色流并通过 `IVertexFactory` 绑定后，就能在回读像素里直接验证顶点色真的流进了着色器！）。
     - **PSO 缓存自动跟随流组合**：`EnsureDrawPipeline` 同时缓存/区分 `(ColorFormat, DepthFormat, PassType, StreamMask, FactoryTypeId)`（用一个小 `std::vector` 或 map 缓存，避免切 `PositionOnly` 或切多流时反复重建/覆盖句柄）。
4. **`RegisterNanoMesh(const FNanoMeshAsset& Asset)` 自动读取多流**：
   - 从 `Asset.FindAttribute(ENanoAttributeType::Tangent)` 和 `Asset.FindAttribute(ENanoAttributeType::Color)` 自动提取扩展顶点流，上传进 MegaPool 的 `TangentBuffer` / `ColorBuffer`，从而让 **`NanoMesh` 多属性流 → `GPUDriven` MegaPool → `IVertexFactory` → Shader 像素** 全链路彻底打通！

### 2. `RHIDemo` 端到端真机验收（`P3.4`：多顶点流 + `IVertexFactory` + `PositionOnly`）
在 `Samples/RHIDemo/Private/Main.cpp` 新增 `P3.4` 验收块（放在 `P3.3` 之后、恢复 `Culled` 之前）：
1. **验证 `IGPUDrivenVertexFactoryAccess`**：
   - 匿名解析 `GetGPUDrivenVertexFactoryAccess()` 非空；
   - `GetActiveVertexFactory()` 非空；
   - `GetPoolGeometry()` 有效且包含 `Position / Normal / UV0` 3 条流；
   - `Factory->BuildInputLayout(Geom, PositionOnly, PosLayout)` 断言 **`PosLayout.Bindings.size() == 1 && PosLayout.Attributes.size() == 1`**（严格 1 条流，8 B stride！）；
   - `Factory->BuildInputLayout(Geom, Default, DefLayout)` 断言包含全部基础流。
2. **验证 `NanoMesh` 带 `Tangent` + `Color` 多属性流端到端渲染**：
   - 构建一个 16×16 曲面 `NanoMesh`，通过 `ExtraAttributes` 传入 `Tangent`（4 floats）和 **纯蓝顶点色 `Color = {0.05, 0.15, 0.95, 1.0}`**（4 floats）；
   - `RegisterNanoMesh` 后断言 `GetPoolGeometry()` 的 `FindElement(Tangent) != nullptr && FindElement(Color) != nullptr`（流数增至 5）；
   - 实例 `Tint = {1,1,1,1}`、材质为默认白材质 0（**唯一蓝色来源就是通过 `IVertexFactory` 绑定的 `Color` 第 5 号顶点属性流！**）；
   - 渲染并回读颜色目标，断言 **蓝主导像素 `BluePixels > 100u`**（HighEnd 与 Mobile 均需通过！）；
3. **验证 `PositionOnly` 深度视图渲染**：
   - 发布一个 `bDepthOnly = true` 的视图（目标指向临时深度 RT，1 条流 `PositionOnly` 绑定），渲染 1 帧，用 `HzbProbe->ConvertDepthAndRead` 回读其深度，断言深度图非全 255（真的写进了几何深度）且 **`validationErrors == 0`**；
4. 清理临时资产、销毁临时 RT、恢复默认视图与 `Culled` 场景，确保后续既有断言与 0 泄漏全部成立。

---

## 四、验收命令（执行器必须全部亲跑）

1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target NanoMesh GPUDriven MahoRHIDemo MahoSandbox --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target NanoMesh GPUDriven MeshFeature MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`，含 `NanoMesh` 多流单测）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`，含 `P3.4` 蓝顶点色 + `PositionOnly` 深度验证）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，无 `reclaimed`）
8. `$env:MAHO_GPU_DRIVEN="1"; build\editor\bin\Release\MahoAgentHost.exe --headless --frames=10`（`validationErrors=0`，0 leaked handles）
9. `git diff --stat -- Engine/ Plugins/Render/` 必须为空；`dumpbin /DEPENDENTS` 验证 `NanoMesh.dll` 与 `GPUDriven.dll` 零跨插件 `.lib`。
