# GPU-Driven 管线收口与修复执行单（Batch A：核心正确性 + Bindless + Mobile 回退）

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 目标：把当前 GPU-Driven 管线里**已经定位清楚的硬伤**一次性按图修干净，并补齐 Phase 2 剩余两项（Bindless 材质贴图 + Mobile 1.1 CPU 回退）以及真正可验证的 Two-Phase HZB 恢复与保守采样。

---

## 一、硬性架构红线（不可违背）

1. **`Engine/` 零改动**：严禁修改 `Engine/` 下任何文件。
2. **零跨插件 `.lib` 依赖**：`GPUDriven.dll` 的 PE 导入表必须保持只有 `MahoCore.dll + CRT + KERNEL32.dll`。
3. **编辑纪律（重要！）**：**严禁用 PowerShell `.Replace()` 修改 C++ / GLSL 文件**（前面多次因此静默失配、截断代码、写入控制字符）。所有代码修改**必须使用 `edit` 或 `write` 工具**。
4. **0 Error / 0 Warning（`/W4`）**：不得用 `#pragma warning(disable)` 掩盖自身代码的警告。
5. **0 Vulkan Validation Error / 0 Warning / 0 泄漏句柄**：跑完 `MahoRHIDemo`（HighEnd + Mobile）必须 `validationErrors=0 validationWarnings=0 failures=0`，且日志中不得出现 `Shutdown reclaimed ... leaked GPU resource handle(s)`。

---

## 二、精确任务清单与根因说明（共 5 项，全部已完成根因定位）

### 任务 1：修好 Two-Phase HZB 恢复（`P3.2f` 真正生效 + 解决 `bOccluderExplicit` 与单点采样非保守）

**已经定位出的 3 个确切根因**：
1. **为什么之前 `P3.2f` 总是 `visible=0, deferred=1`**：
   - 查 `Plugins/GPUDriven/Private/GPUDrivenModule.cpp:2507`：`GPUDriven.Phase2Cull` 声明的是 `Pass.ReadBuffer(Commands, ERHIBufferState::StorageReadWrite)`（Read 而非 Write！但 `KPhase2Shader` 写 `uWords`）；更致命的是，`SetupPassesForFrame` 的第 2314 行（Phase-1 `Cull`）和第 2527 行（Phase-2 `Phase2Cull`）在 `Execute` body 里都在用同一个 `CullViewBuffers[ViewIndex][Slot]` 做 `UploadBuffer`；而且最关键的：**`GPUDriven.Phase2Cull` 没有 `DependsOn(LastChainTask)`**（上一轮被误回滚掉了！当前 `GPUDrivenModule.cpp:2501-2510` 根本没有 `DependsOn(LastChainTask)`，而且 `DepthToColor` 没有把任务句柄连到 `HzbBuild`，也没有连到 `Draw1` 后的显式依赖），并且 `KPhase2Shader` 采样 `uHzb` 时若 `Level1` 仍是上一帧或 `Undefined` 会误判。
   - **还有一个关键 bug**：在 `AddOcclusionChainAndPhase2`（`GPUDrivenModule.cpp:2449-2451`），当 `Level >= 2` 时，给 `Source` 传的 desc 是 `LevelDesc`（**当前级的宽高，错了一半**），并且每级都在循环里重新 `ImportExternalTexture(..., Undefined)` —— 应当像 `Level1Graph` 一样，保存上一级返回的 `FRDGTextureHandle PreviousLevel = Mirror0;`，下一级直接用 `PreviousLevel` 当 `Source`，绝不重新 Import！
   - **修复方案**：
     1. `AddDrawPass` 返回 `FTaskHandle`（`return Rdg.AddPass(...)`），把 `Draw1Task` 传给 `AddOcclusionChainAndPhase2`。
     2. `DepthToColor` `DependsOn(Draw1Task)`，记录 `DepthToColorTask`。
     3. `HzbBuild` 循环中维护 `FRDGTextureHandle PrevHandle = Mirror0` 和 `FTaskHandle PrevTask = DepthToColorTask`；每级 `Source = PrevHandle`，`DependsOn(PrevTask)`，更新 `PrevHandle = Destination`、`PrevTask = CurrentTask`；同时记录 `Level1Graph` 和 `LastChainTask`。
     4. `GPUDriven.Phase2Cull`：
        - 声明 `Pass.GetTaskBuilder().DependsOn(LastChainTask)`；
        - 声明 `Pass.WriteBuffer(Commands, ERHIBufferState::StorageReadWrite)`（不是 `ReadBuffer`！因为 `KPhase2Shader` 写 `uWords`）；
        - 声明 `Pass.WriteBuffer(Count, ERHIBufferState::StorageReadWrite)`；
        - 声明 `Pass.ReadTexture(CurrentHzb, ERHITextureState::ShaderRead)`（使用 `Level1Graph`，绝不二次 Import）；
        - **不要在 `Phase2Cull` 里重复 `UploadBuffer(CullViewBuffers[ViewIndex][Slot])`**——同一个 Slot 的 `CullViewBuffers` 已经在 `Cull` 阶段由同一帧的 `ViewBlock` 写好了，重复写反而与并行 Worker 产生数据竞争！直接 `BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot])` 即可。
     5. **验证 `KPhase2Shader` 中的 `uCounts` 逻辑**：
        - `KCullShader`（Phase 1）把被 HZB 拒掉的实例写入 `uWords[DeferredAt + Slot]`，其中 `Slot = atomicAdd(uCounts[K_BUCKETS], 1u)`。
        - `KPhase2Shader`（Phase 2）读取 `uCounts[K_BUCKETS]`，对每个 `Slot < Deferred` 重新测视锥 + **本帧 `CurrentHzb`**，通过的调用 `atomicAdd(uCounts[Bucket], 1u)` 追加到对应桶窗口的末尾。
        - 第二次 `AddDrawPass(..., Phase2Task, ..., /*bClear=*/false, SecondDrawName)` 随后绘制。
        - **注意**：检查 `KPhase2Shader`（`GPUDrivenShaders.h:178`）当 `Inst.Bounds.xyz == uView.uCameraPos.xyz` 时 `normalize(vec3(0))` 产生 NaN 的边界，改成 `length(Diff) > 1e-4 ? Diff / length(Diff) : vec3(0,0,1)`（`KCullShader` 同步加此保护）。
2. **修复 `bOccluderExplicit` 死开关**：
   - 在 `FGPUDrivenModule::SetOcclusionSource(FRHITextureHandle HzbTexture, bool bEnabled)`（`GPUDrivenModule.cpp:1406`）补上：
     ```cpp
     HzbOccluder       = HzbTexture;
     bOcclusionEnabled = bEnabled;
     bOccluderExplicit = bEnabled && HzbTexture.IsValid();
     ```
   - 并在 `SetupPassesForFrame`（`GPUDrivenModule.cpp:2289`）中：当 `bOccluderExplicit` 为 `true` 时，也要把显式 `HzbOccluder` 导入 RDG（初始状态 `ERHITextureState::ShaderRead`），不要走 `HzbFallback`！
     ```cpp
     if (bOcclusionEnabled && HzbOccluder.IsValid())
     {
         // 显式外部遮挡图已由 UploadTexture 置为 ShaderRead；帧内链则在上帧结束时处于 StorageWrite
         const ERHITextureState InitialState = bOccluderExplicit
             ? ERHITextureState::ShaderRead
             : ERHITextureState::StorageWrite;
         OccluderGraph = RDG.ImportExternalTexture("GPUDriven.Occluder", HzbOccluder, OccluderDesc, InitialState);
     }
     ```
   - **注意**：当 `bOccluderExplicit` 为 `true` 且是合成 1×1 测试纹理（如 `P3.2` 的 `NearHzb`）时，`AddOcclusionChainAndPhase2` 在 `P3.2` 单帧里会用本帧空白深度把被 `NearHzb` 拒掉的实例给救回来！因此：
     - `P3.2` 原本那个测试（测 Phase 1 单步：`NearHzb` 拒掉 → `Seen == 0 && Deferred == 1`）如果 `AddOcclusionChainAndPhase2` 跑了，Phase 2 会把 target 救回来变成 `Seen == 1 && Deferred == 1`！
     - **语义理清**：
       - 当 `bOccluderExplicit == true`（外部显式覆盖遮挡图，如单元测试或固定静态 HZB）：只跑 Phase 1（不覆盖外部图，不跑帧内自动 HZB 链 + Phase 2）；这样 `P3.2` 的三方向单元测试（全近拒掉 `Seen == 0, Deferred == 1` / 全远保留 / 关开关恢复）语义完全纯粹。
       - 当 `bOccluderExplicit == false && bOcclusionEnabled == true`（正式两段自动遮挡模式）：跑完整的 **Phase 1 Cull → Draw 1 → DepthToColor → HZB Chain → Phase 2 Cull → Draw 2**！
     - **新增 `P3.2f` 真正 Two-Phase 恢复测试**（在 `Samples/RHIDemo/Private/Main.cpp`）：
       - 自动两段模式 `SetOcclusionSource({}, true)`；
       - 前 3 帧发布 `[Target, Blocker]`（Blocker 挡住 Target），让奇偶双缓冲的 HZB 链都写入 Blocker 的近深度；
       - 第 4 帧移走 Blocker（仅发布 `[Target]`），跑 1 帧：
         - 断言 `Deferred == 1u`（Phase 1 用上一帧旧金字塔拒绝了 Target）；
         - 断言 `Visible == 1u`（Phase 2 用本帧空金字塔成功救回了 Target！）；
         - 断言回读颜色目标中 `LitPixels > 20u`（第二次 Draw2 真的把救回来的 Target 画到了屏幕上！）；
       - 帧号注意：严格递增，不要和 `P4.1` 的 `BenchFrame` 撞号（建议把 `P3.2f` 放在 `BaseFrame + 34..39`，把 `P4.1` 的 `BenchFrame` 从 `40u` 挪到 `60u`，恢复帧挪到 `80..82u`）。

3. **把 HZB 采样从"单点中心采样"升级为"保守屏幕空间 AABB + 4 角点采样"**：
   - 在 `KCullShader` 和 `KPhase2Shader` 中，不要只采球心单点 `Uv`：
     - 计算包围球在 NDC 中的保守半宽/半高（利用投影矩阵对角元 `uView.uViewProj[0][0]` 和 `uView.uViewProj[1][1]` 与 `Clip.w`，或投影世界空间 6 个轴极点 `Center ± Radius * Axis` 取 `MinUv / MaxUv`），**推荐直接投影 8 个 AABB 角点（`Center + vec3(±R, ±R, ±R)`）** 求精确的屏幕 `MinUv / MaxUv` 和最小 `NearZ`（若任一角点 `Clip.w <= 0.0` 即跨近平面，直接保守判可见、不剔除！）；
     - 在 `[MinUv, MaxUv]` 的 4 个角点 + 中心共 5 点上采样 `uHzb`，取 **5 点中的最大深度 `MaxOccluder`**（标准深度下，取最大才是保守的：只有当 `Near16 > MaxOccluder`，即整个包围盒比覆盖区域里最远的遮挡物还远，才允许剔除/延迟！）。
   - 在 `RHIDemo` 补一条**部分遮挡不误剔（保守性）测试**：一个大球中心被窄物体挡住、但边缘露出来时，不得被误剔（或者用 8×8/4×4 棋盘 HZB 验证跨深浅交界的对象不被剔除）。

---

### 任务 2：修 `EnsurePoolCapacity` 的 `PoolNormal` 2× 显存浪费
- 位置：`Plugins/GPUDriven/Private/GPUDrivenModule.cpp:603-620`。
- 当前 `NewNormal` 复用了 `NewPosition` 的 `Desc`（`sizeof(FGPUDrivenQuantizedPosition) == 8 B`），而 `FGPUDrivenQuantizedNormal` 只有 **4 B**。
- 改为：`NewPosition` 独立 `8 B * NewVertexCapacity`；`NewNormal` 和 `NewUV` 各独立 `4 B * NewVertexCapacity`（`sizeof(FGPUDrivenQuantizedNormal)` 与 `sizeof(std::uint32_t)`）。

---

### 任务 3：补齐 `P2.1b` Bindless 材质贴图采样（并给出精确避坑方案）

**架构师已查明之前失败的根因**：
- 之前失败是因为在测试里创建 Albedo 纹理后，`UploadTexture` 把它转到 `ShaderRead`，然后 `RegisterBindlessTexture` 写入 Set 1 —— 到这里都是对的；但为什么当时报 `VUID-vkCmdDraw-None-09600: expects COLOR_ATTACHMENT_OPTIMAL, current UNDEFINED`？
- 因为 `KFragmentShader` 里 `const uint Slot = uint(Mat.Params.z);`：**float 无法精确表示 `0xFFFFFFFFu`（4294967295.0f 舍入成 `4294967296.0f = 2^32`），在 GLSL 中 `uint(4294967296.0)` 溢出/UB 成 `0`！**
- 所以**默认材质 0（无贴图）把 `0xFFFFFFFF` 存进 `float Params.z` 后，着色器读出来的 `Slot` 变成了 `0`（不是 `0xFFFFFFFFu`），于是去采样了 Set 1 的 0 号槽（那个槽里是上一段测试销毁/残留或刚被占用的纹理）**，直接炸出 27 条失败和 validation error！
- **真因就是这个 `float` 精度溢出！**

**正确实现方案**：
1. **`FGPUDrivenMaterialGpu`（64 B 不变）**：
   - 把 `FVec4 Reserved;` 或 `Params` 拆出精确的整型字段：
     ```cpp
     struct FGPUDrivenMaterialGpu
     {
         FVec4         BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
         FVec4         Emissive{ 0.0f, 0.0f, 0.0f, 0.0f };
         float         Roughness   = 0.5f;
         float         Metalness   = 0.0f;
         std::uint32_t AlbedoSlot  = KInvalidBindlessIndex; // 精确 uint32，严禁用 float 存槽位！
         std::uint32_t Flags       = 0;
         FVec4         Reserved{};
     };
     static_assert(sizeof(FGPUDrivenMaterialGpu) == 64);
     ```
   - GLSL `struct Material` 同步改为：
     ```glsl
     struct Material
     {
       vec4  BaseColor;
       vec4  Emissive;
       float Roughness;
       float Metalness;
       uint  AlbedoSlot;
       uint  Flags;
       vec4  Reserved;
     };
     ```
2. **`IGPUDrivenStage.h`**：
   - `FGPUDrivenMaterialDesc` 新增 `FRHITextureHandle Albedo{};` 和 `ERHISamplerType Sampler = ERHISamplerType::LinearRepeat;`。
   - `IGPUDrivenMaterialRegistry` 新增 `[[nodiscard]] virtual bool IsBindlessMaterialsSupported() const noexcept = 0;`。
3. **`GPUDrivenModule.cpp`**：
   - 在 `EnsureGpuResources` 中（`bIndirectSupported = ...` 旁边）读取 `bBindlessMaterials = InRHI.GetCapabilities().bBindless;`。
   - `CreatePipelines` 编译 Fragment Shader 时：
     - **关键**：GLSL 的 `#version 450` 必须在第 1 行！**不能**在 `#version 450` 前面拼接 `#define GD_BINDLESS_MATERIALS 1\n`（否则 glslang 报错或行为异常）。应该把 `#version 450\n` 提出来，或者直接提供两段独立清晰的开头字符串，把 `#define GD_BINDLESS_MATERIALS 1` 放在 `#version 450` **之后**！
     - 同时确保 `#extension GL_EXT_nonuniform_qualifier : enable` 紧跟在 `#version 450` 之后（`ShaderCompiler.cpp:75` 会自动识别 `GL_EXT_nonuniform_qualifier` 并在需要时重试 Vulkan 1.2 target）。
   - `EnsureDrawPipeline` 设置 `Desc.bUseBindlessSet1 = bBindlessMaterials;`。
   - `RegisterMaterial`：当 `bBindlessMaterials && Desc.Albedo.IsValid()` 时调用 `RHI->RegisterBindlessTexture(Desc.Albedo, Desc.Sampler)`，把返回的 `uint32_t` 精确存入 `Record.AlbedoSlot` 和 `MaterialBindlessSlots[Slot]`；否则存 `KInvalidBindlessIndex`（`0xFFFFFFFFu`）。
   - `UnregisterMaterial` 和 `ReleasePipelineResources`：调用 `RHI->UnregisterBindlessTexture(...)` 释放所有已注册的 Bindless 槽位（零泄漏）。
4. **`RHIDemo` 端到端验收（`P2.1b`）**：
   - 在 HighEnd（`bBindless == true`）下：创建两张 4×4 RGBA8 纹理（纯红、纯绿），`UploadTexture` 上传，注册两个 **`BaseColor = {1,1,1,1}`（纯白）**、分别绑定红/绿 Albedo 的材质，赋给交替实例（实例 `Tint` 也设为纯白 `{1,1,1,1}`，避免被 `Tint` 掩盖！注意之前 `Culled` 的 `Tint` 是橙色 `{0.9, 0.5, 0.2}`，测材质贴图时给对应帧的实例用白色 `Tint`），回读断言：
     - 画面同时存在红主导像素（`> 20`）和绿主导像素（`> 20`）——**只有 Bindless 贴图采样真正生效才会出现红绿两色**；
     - `validationErrors == 0`、`validationWarnings == 0`；
     - 结束时 `UnregisterMaterial` + `DestroyTexture`，零泄漏。
   - 在 Mobile（`bBindless == false`）下：`IsBindlessMaterialsSupported() == false`，仍可注册材质并使用 `BaseColor` 着色不报错。

---

### 任务 4：补齐 `P2.3` Mobile（Vulkan 1.1）CPU 剔除 + `DrawIndexed` / `DrawIndexedIndirect` 回退

**架构师已查明之前 Mobile 总是 `lit=0` 的根因**：
- 看 `Plugins/RHI/Private/VulkanCommandList.cpp:1102`：
  ```cpp
  // Mobile 1.1: GPU-driven indirect path intentionally left as a safe no-op stub.
  if (Context.Capabilities().FeatureLevel == ERHIFeatureLevel::Mobile)
  {
      return;
  }
  ```
- **连 `DrawIndexedIndirect` 在 Mobile 档也是个直接 `return;` 的 no-op stub！**（此前实现误以为只有 `DrawIndexedIndirectCount` 是 no-op，所以在 Mobile 上调 `DrawIndexedIndirect` 当然永远画出 0 个像素！）
- **正确的 Mobile 1.1 回退方案**：
  - 在 `AddDrawPass` 的 `else` 分支（`!bIndirectSupported`，即 Mobile 1.1）：
    - 在 CPU 上用与 `KCullShader` 相同的 `ViewBlock.Planes` 对 `InstanceTable` 做视锥球剔除；
    - 对每个存活实例，直接调用 **`List.DrawIndexed(Range.IndexCount, 1u, Range.FirstIndex, static_cast<std::int32_t>(Range.VertexBase), InstanceIndex)`**（`VulkanCommandList.cpp:1082` 的 `DrawIndexed` 在 Mobile 1.1 上是完整实现的真绘制，并且第 5 个参数 `FirstInstance = InstanceIndex` 会直接传给 `KVertexShader` 的 `gl_InstanceIndex`！）；
    - 注意：Mobile 路径下 `Scene` SSBO 仍然通过 `GPUDriven.Upload` + `GPUDriven.Scatter`（Compute 在 Vulkan 1.1 上是完整支持的！）更新常驻场景，或者在 Mobile 下也可以照常跑 `Scatter`（只需要确认 `KCullShader` 里的 `FillBuffer` 在 Mobile 是 no-op，不影响 `Scatter` 和 `DrawIndexed`！）。
    - **重要检查**：在 Mobile 档，不需要为 `AddDrawPass` 的 `else` 分支再分配 10 MB 的 `CpuCommandBuffers`（省内存、零额外缓冲），直接按桶（0..3）遍历存活实例发 `List.DrawIndexed(...)` 即可！同时把 CPU 剔除出来的存活数写回 `LastStats.Visible` 和 `LastStats.DrawCalls`。
  - **在 `RHIDemo` 更新 Mobile 验收断言**：
    - 取消之前 Mobile 档 `"S2b (Mobile): nothing is rasterized"` 的空洞断言；
    - 改为在 Mobile 档也断言 **`LitPixels > 100u`** 且 **`RedPixels > 20u && GreenPixels > 20u`**（证明 Mobile 1.1 的 CPU 剔除 + `DrawIndexed` 回退真正把带材质颜色的 32 个立方体光栅化到了屏幕上，且 `validationErrors == 0`）！

---

### 任务 5：清理并真接通 `IGPUDrivenStageRegistry`（至少 `Post` / `Cull` / `Draw` 钩子调用链）+ 修复 `MeshFeature` 接入的 3 处缺陷

1. **Stage Hook 真实调用**：
   - 在 `SetupPassesForFrame` 的关键节点构造 `FGPUDrivenFramePayload` 并调用已注册的 `Hook->OnStageRecord(RDG, Payload)`（按 `Gather` / `Prepare` / `Cull` / `Classify` / `Args` / `Draw` / `Post` 顺序，在对应阶段遍历 `Hooks.Slots[Stage]`）。
   - 在 `RHIDemo` 里把 `FRHIDemoStageHook` 的计数改成真断言：`OnStageRecord` 的调用次数在跑完 3 帧后 `== 3`（不再是空壳）。
2. **`MeshFeature` 接入修复（`Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp`）**：
   - **补齐视锥平面提取**：在 `PublishToGPUDriven` 里根据 `View.ViewProj` 提取 6 个 Gribb-Hartmann 视锥平面填入 `View.FrustumPlanes`（不再全 0 关掉剔除）；
   - **修复每帧全量 `SetInstances`**：缓存上一帧发布的 `LastPublishedInstances`（或实体数 + 变更检查），如果实体数量不变则只对变换/颜色发生变化的条目调用 `Driven->UpdateInstances(Updates)`，仅在数量变化或首帧调用 `SetInstances`；
   - **补齐 `BoundsRadius` 缩放**：从 `ObjectMatrix` 三轴基向量长度取最大缩放 `MaxScale`，`BoundsRadius = 0.87f * MaxScale`；
   - **消除 `AgentHost` 里最后 1 个泄漏句柄**（检查 `MahoAgentHost` 关闭时是哪个句柄未释放，若是 `GPUDriven` 或 `MeshFeature` 引入的则补齐释放，若不是则在汇报中标明来源）。

---

## 三、本机验证命令与完成定义（DoD）

执行器必须在返回前亲自跑通以下命令，且结果全部符合预期：

1. **构建（0 Error / 0 Warning）**：
   ```powershell
   cmake --build --preset runtime-release --parallel
   cmake --build --preset editor-release --target GPUDriven MeshFeature MahoMCP MahoAgentHost --parallel
   ```
2. **真机运行验收**：
   ```powershell
   build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend
   build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile
   build\runtime\bin\Release\MahoSandbox.exe
   ```
   - `MahoRHIDemo` HighEnd：`failures=0`、`validationErrors=0`、`validationWarnings=0`、**0 leaked handles**、包含 `P2.1b`（Bindless 贴图两色同帧）、`P3.2f`（Two-Phase 真正救回 `Deferred==1 && Visible==1 && LitPixels>20`）、`P3.2` 保守性（部分遮挡不误剔）、`StageHook` 真调用次数断言、`P4.1` 100k 基准通过。
   - `MahoRHIDemo` Mobile：`failures=0`、`validationErrors=0`、`validationWarnings=0`、**0 leaked handles**、且**真的光栅化出几何体和红绿材质色**（`LitPixels > 100`）。
   - `MahoSandbox`：`failures=0`。
3. **Editor / AgentHost 接管验证**：
   ```powershell
   $env:MAHO_GPU_DRIVEN = "1"
   build\editor\bin\Release\MahoAgentHost.exe --headless --frames=6
   Remove-Item Env:\MAHO_GPU_DRIVEN
   ```
   - `validationErrors=0 validationWarnings=0`，日志出现 `GPU-Driven took the frame`。
4. **边界检查**：
   - `git diff --stat -- Engine/` 为空。
   - 完成后先不要 `git commit`（等架构师独立验收 PASS 后再决定提交），或保持干净改动供审阅。
