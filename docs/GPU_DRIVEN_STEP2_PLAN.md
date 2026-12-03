# Maho — GPU-Driven Step 2 执行计划（`Plugins/GPUDriven`：SoA MegaGeometryPool + GPUScene + Compute 剔除 + MDI）

> **仓库根目录**：`<repo-root>`
> **前置**：Step 1 已提交（`84ef075`），`IRHI` 已有 `DrawIndexedIndirect(Count)` / `DispatchIndirect` /
> `FillBuffer` / Set 1 bindless，`IRDGBuilder` 已有 transient / external **buffer** 跟踪与自动屏障。
> **本阶段产物**：一个独立的引擎机制插件 `GPUDriven.dll`，把「CPU 逐个 DrawCall」变成
> 「一次 MDI + GPU 自己决定画什么」。

---

## 一、架构红线（与 Step 1 同一套）

1. 严格分层：只允许改 `Plugins/GPUDriven/**`（新增）、`Plugins/CMakeLists.txt`（加一行
   `add_subdirectory`）、以及验收用的 `Samples/RHIDemo/Private/Main.cpp`。
   `Engine/Core/`、`Engine/Runtime/`、`Plugins/RHI`、`Plugins/Render` **0 行改动**。
2. 零业务泄漏：本插件不认识 entity / level / material / 摄像机组件，只认识
   **mesh range / instance / view / draw args**。
3. 零第三方：GLSL 以字符串字面量存在于 `Private/`，经 `IRenderService::CompileGlslStageToSpirv`
   编译；PE 导入表只能是 `MahoCore.dll + CRT + KERNEL32.dll`。
4. 零跨插件 `.lib`：消费者只拿到纯头文件 `GPUDriven.Interfaces`，运行期 `GetService<IGPUDrivenService>()`。
5. `Type` 命名、`std::uint8_t` 冻结序号、句柄一律 8 字节 `{Index, Generation}` 或纯 `uint32` 稠密 id。
6. MSVC `/W4 /permissive-` 下 0 Error / 0 Warning；**含中文的源文件必须是合法 UTF-8**
   （Step 1 踩过 `C4828`：非 UTF-8 字节会变成警告）。

---

## 二、组件设计

| 组件 | 职责 | 落在哪个 Pass |
|---|---|---|
| **MegaGeometryPool** | 全部网格共享**一份** Position / Normal / UV0 顶点流 + **一份** 32 位索引流；一个网格 = 一段 `(FirstIndex, IndexCount, VertexBase)` | 上传统在 `RegisterMesh`（帧边界，一次性） |
| **GPUScene** | 每帧实例 SSBO：`Model`(mat4) + `Tint` + `Bounds`(xyz+radius) + `MeshRange` + `UserData` | `GPUDriven.Upload`（Setup 阶段） |
| **Cull（compute）** | 读实例 SSBO + mesh range SSBO，视锥 6 平面剔除，`atomicAdd` 出 draw count，并写出 indirect 命令 | `GPUDriven.Cull`（Scene3D 阶段，排在上传之后） |
| **MDI（graphics）** | **一次** `DrawIndexedIndirectCount`，`MaxDrawCount = MaxInstances`；VS 用 `gl_InstanceIndex` 取实例矩阵 | `GPUDriven.Draw` |
| **HZB（compute，2c）** | 上一帧深度 → min/max 金字塔；剔除时对实例包围球做深度区间测试 | `GPUDriven.Hzb` + 并入 `Cull` |

**为什么池化能配合 MDI**：`VkDrawIndexedIndirectCommand{IndexCount, InstanceCount, FirstIndex,
VertexOffset, FirstInstance}` 的 `FirstIndex`/`VertexOffset` 正好能寻址「共享索引流 + 共享顶点流」里
的一段。于是 N 个网格 = N 段区间 = N 条命令，**零 per-mesh buffer**。

---

## 三、公开 ABI（`Public/GPUDriven/IGPUDriven.h`，纯值）

```cpp
struct FGPUDrivenMeshDesc      { span<const FVec3> Positions, Normals; span<const FVec2> UV0;
                                 span<const std::uint32_t> Indices; std::string_view DebugName; };
struct FGPUDrivenInstanceDesc  { FMat4 Model; FVec4 Tint; FVec3 BoundsCenter; float BoundsRadius;
                                 std::uint32_t MeshId; std::uint32_t UserData; };
struct FGPUDrivenViewDesc      { FMat4 ViewProj; FVec4 FrustumPlanes[6]; FVec3 LightDir; FVec3 CameraPos; };
struct FGPUDrivenFrameStats    { std::uint32_t Instances, MeshRanges, DrawCalls, Visible; };

class IGPUDrivenService {
  Initialize(MaxInstances, MaxMeshRanges) / Shutdown / IsInitialized
  std::uint32_t RegisterMesh(const FGPUDrivenMeshDesc&)      // 稠密 MeshId
  ClearMeshes() / GetMeshRangeCount()
  SetInstances(span<const FGPUDrivenInstanceDesc>) / GetInstanceCount()
  SetView(const FGPUDrivenViewDesc&)
  SetRenderTargets(ColorTargetName, DepthTargetName)          // 具名持久 RT
  GetLastFrameStats() / GetGpuVisibleCount(uint32_t&)         // 后者是阻塞回读
};
```

---

## 四、Pass 拓扑（挂在宿主扁平 RDG 的 `Scene3D` 阶段）

```
Setup        GPUDriven.Upload   WriteBuffer(instances, StorageReadWrite)   // 每 slot 一份 SSBO
             ↓ 显式 DependsOn
Scene3D      GPUDriven.Cull     ReadBuffer(instances, ShaderRead)
                                ReadBuffer(meshRanges, ShaderRead)
                                WriteBuffer(commands, StorageReadWrite)
                                WriteBuffer(count, StorageReadWrite)
                                + FillBuffer(count, 4, 0) 前置清零
             ↓ StorageReadWrite -> IndirectRead（RDG 自动推导，这是 Step 1 验证过的那条路径）
             GPUDriven.Draw     ReadBuffer(commands, IndirectRead) + ReadBuffer(count, IndirectRead)
                                WriteTexture(Color, ColorAttachment) + WriteTexture(Depth, ...)
                                DrawIndexedIndirectCount(commands, 0, count, 0, MaxInstances)
```

**关键点**：Cull 写 → Draw 读之间必须是 `StorageReadWrite -> IndirectRead`；Step 1 已验证
`StorageReadWrite -> StorageReadWrite` 的 UAV 屏障是强制发射的，`IndirectRead` 走普通推导。

---

## 五、GPU 数据布局（全部 std430，`static_assert` 钉死）

| 结构 | 字节 | 字段 |
|---|---|---|
| `FGPUDrivenInstanceGpu` | 112 | `mat4 Model` / `vec4 Tint` / `vec4 Bounds(xyz,radius)` / `uvec2 MeshRange,UserData` / 8B pad |
| `FGPUDrivenMeshRangeGpu` | 32 | `uvec2 FirstIndex,IndexCount` / `uvec2 VertexBase,UserData` / `vec4 Bounds` |
| `FGPUDrivenDrawCommand` | 20 | `VkDrawIndexedIndirectCommand` 逐字段兼容 |
| count buffer | 4 | 一个 `uint32`，每帧 `FillBuffer(…,0)` |

Set 0 绑定：`12 = instances`、`13 = meshRanges`、`14 = commands`、`15 = count`。

---

## 六、分片（每片都要单独编译 + 真机验收）

- **2a 骨架（本次）**：插件 + 公开 ABI + MegaGeometryPool 的真实 GPU 缓冲 + 每 slot 实例 SSBO +
  注册 `Scene3D` 特性（此时 `SetupPasses` 提前返回，不产 Pass）。验收：能编译、能装载、
  `RegisterMesh` 让池增长、`GetMeshRangeCount()` 正确。
- **2b 剔除 + MDI**：上传 Pass、Cull compute、Draw `DrawIndexedIndirectCount`、统计回读。
  验收：N 个实例，镜头外的被剔除（`Visible < Instances`），画面非黑，`validation 0/0`。
- **2c HZB 2-Pass**：上一帧深度 → 金字塔 → 深度区间剔除。验收：被墙挡住的实例 `Visible` 下降，
  且**画面像素不变**（剔除正确性的黄金标准）。

---

## 七、验收命令

```powershell
cmake --build --preset runtime-release --parallel          # 0 Error / 0 Warning
.\build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend
.\build\runtime\bin\Release\MahoSandbox.exe                # 既有机制 0 回归
git diff --stat -- Engine/                                 # 必须为空
```

通过标准：构建 exit 0；RHIDemo `failures=0 / validationErrors=0 / validationWarnings=0`；
Sandbox `failures=0`；`Engine/` 零改动。

---

## 八、已知取舍（写进代码注释，不藏着）

1. **池增长 = 整池重传**。第一版用 `UploadBuffer` 在帧边界重传（关卡加载期一次性代价）；
   真正的解法是 capacity 预留 + 增量 staging 环，留到 Step 3。
2. **`UploadBuffer` 是阻塞一次性**（staging + fence wait）。2b 的实例上传发生在 Setup Pass 体内，
   与 `JimaoRender` 的每帧 UBO 上传同一套理由：该 ring slot 的 fence 已由 admission task 等过。
3. **Mobile 1.1 策略**：接口全部可用，`DrawIndexedIndirect*` 在 RHI 侧是安全 no-op。因此本插件在
   Mobile 上会「不画东西但不崩」——这正是 Step 1 已经验证过的契约。
