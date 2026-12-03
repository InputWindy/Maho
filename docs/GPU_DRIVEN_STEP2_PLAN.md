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

- **2a 骨架（已完成）**：插件 + 公开 ABI + MegaGeometryPool 的真实 GPU 缓冲 + 每 slot 实例 SSBO +
  注册 `Scene3D` 特性。验收：能编译、能装载、`RegisterMesh` 让池增长、`GetMeshRangeCount()` 正确。
- **2b 剔除 + MDI（已完成）**：上传 Pass、Cull compute（一实例一线程、6 平面球测试、`atomicAdd`）、
  一次 `DrawIndexedIndirectCount`、`GetGpuVisibleCount` 阻塞回读。
  **实测（RTX 5070 / HighEnd）**：64 实例、32 个在镜头后用视锥剔除掉 → GPU 计数回读 **恰好 32**，
  128×128 颜色目标有 **>100 个亮像素**，`validation 0 error / 0 warning`，RHIDemo `checks=224 failures=0`。
- **2c HZB 2-Pass（待做）**：上一帧深度 → 金字塔 → 深度区间剔除。验收：被墙挡住的实例 `Visible` 下降，
  且**画面像素不变**（剔除正确性的黄金标准）。

---

## 七、空间划分：为什么 2b/2c 不需要树，树在哪一步成为必需品

**先厘清一个容易混的前提：Cull 不需要空间树。** 树只降低「测试次数」，不参与「测试本身」。
2b 的剔除是 **per-instance 扁平剔除**：一个实例一个线程，读它的 112 B 实例记录 + 6 个视锥平面，
做「球 vs 半球空间」判定，命中就 `atomicAdd` 一个 draw 计数并写一条 indirect 命令。

成本模型（数量级估算，2b 落地后会用 GPU timestamp 实测替换）：

| 实例数 | 每帧读的实例字节 | 线程数 | 剔除测试本身 | 瓶颈在哪 |
|---|---|---|---|---|
| 1 万 | 1.1 MB | 10k | ~40 万 FLOP | 无（< 0.02 ms） |
| 10 万 | 11 MB | 100k | ~400 万 FLOP | 显存带宽（~0.02–0.05 ms） |
| 100 万 | 112 MB | 1M | ~4000 万 FLOP | **带宽 + 线程调度，扁平剔除开始不划算** |

也就是说：**盘面上 10^4–10^5 个实例，扁平剔除比任何树都快**——树的遍历有分支发散和指针跳转，
而扁平剔除是纯顺序读 + 无分支，正是 GPU 最擅长的形态。

**树在这四个条件下才成为必需品**（Step 3 的触发条件）：

1. 实例量级进入 10^6，每帧重读整套实例表本身就超过剔除的收益；
2. 要做 **HZB 分层遮挡**：一个节点 AABB 只需对一个「屏幕尺寸匹配」的 mip 做一次纹素比较，就能
   一次否掉 4^n 个实例——这是 HZB 真正省时间的地方，扁平剔除只能逐实例查深度；
3. 要做 **cluster / meshlet 级 LOD**（Nanite 那类）：DAG 本身就是层次结构，没有树无法表达
   「这组三角形用 LOD1」；
4. 要在 CPU 侧做流式加载 / 大世界分区（这时是 2D 网格或四叉树，跟渲染剔除是两套结构）。

**为什么顺序必须是「先扁平、后树」**：

- **扁平剔除是树的 oracle**。层次剔除最难的 bug 是「假阴性」——物体凭空消失，而且只在特定机位复现。
  有一个扁平实现就能在 debug 模式下每帧对比两边的可见集合，多一个少一个立刻定位。没有 oracle，
  树的 bug 只能靠肉眼。
- **树的收益必须相对基线测量**。没有扁平基线的 GPU 毫秒数，「BVH 快了 30%」这句话是没法验证的。
- 工程风险：扁平版是 ~150 行 compute + 一条 MDI；BVH 版是构建 / refit / 工作队列 / 三态遍历 /
  多级 LOD 选择，量级差 5–10 倍。先让「GPU 决定画什么」这条链路端到端跑通，再谈规模。

**Step 3 的树怎么设计**（先记录，不在本阶段实现）：

```
节点 SSBO（48 B / 节点）：{ vec4 Min; vec4 Max; uint FirstInstance, InstanceCount, ChildIndex0, ChildIndex1 }
构建：加载期自顶向下按最长轴中位数切分（可选 SAH），叶子 <= 32 实例
动态：每帧自底向上 refit（只重算 AABB），每 N 帧重建
剔除：工作队列式 DFS（SSBO 栈 + atomic 追加），每个节点三态
        全在视锥内 -> 批量 append 它覆盖的实例区间
        全在外     -> 剪枝
        部分相交   -> push 两个子节点
      每个节点带 mip 提示，HZB 测试只查那一级（这正是「分层」的收益来源）
```

**当前引擎里的空间结构现状**（已核对）：

- `Plugins/Physics` 有一个 **2D XZ 均匀网格**（4 m 格子，`CellOf` + 射线 DDA 遍历），只服务射线/LOS；
- `Plugins/ECS` 的 chunk 是**按 archetype 的数据布局**，不是空间划分；
- `Plugins/Render` 侧**没有任何空间结构**（这也是本阶段要从零建池的原因）。

---

## 八、验收命令

```powershell
cmake --build --preset runtime-release --parallel          # 0 Error / 0 Warning
.\build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend
.\build\runtime\bin\Release\MahoSandbox.exe                # 既有机制 0 回归
git diff --stat -- Engine/                                 # 必须为空
```

通过标准：构建 exit 0；RHIDemo `failures=0 / validationErrors=0 / validationWarnings=0`；
Sandbox `failures=0`；`Engine/` 零改动。

---

## 九、已知取舍（写进代码注释，不藏着）

1. **池增长 = 整池重传**。第一版用 `UploadBuffer` 在帧边界重传（关卡加载期一次性代价）；
   真正的解法是 capacity 预留 + 增量 staging 环，留到 Step 3。
2. **`UploadBuffer` 是阻塞一次性**（staging + fence wait）。2b 的实例上传发生在 Setup Pass 体内，
   与 `JimaoRender` 的每帧 UBO 上传同一套理由：该 ring slot 的 fence 已由 admission task 等过。
3. **Mobile 1.1 策略**：接口全部可用，`DrawIndexedIndirect*` 在 RHI 侧是安全 no-op。因此本插件在
   Mobile 上会「不画东西但不崩」——这正是 Step 1 已经验证过的契约。
