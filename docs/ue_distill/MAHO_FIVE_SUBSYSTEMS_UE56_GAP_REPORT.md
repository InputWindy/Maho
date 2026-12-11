# Maho 五子系统 × UE 5.6 工业实践差距蒸馏报告

> **报告性质**：只读源码审计汇总（技术总编代理整理），不修改任何 Maho / UE 代码文件。
> **审计基线**：Maho `<repo-root>`；参考引擎 5.6 源码目录 `<REFERENCE_ENGINE_ROOT>`。
> **证据规则**：本报告全部路径与行号逐字继承自 5 份侦察员 JSON，不做改写、不做合并、不做推测性补全；同一文件在不同子系统中的相对/绝对写法保持原样。
> **统计口径**：差距 77 项（P0 10 / P1 38 / P2 22 / P3 7）；可复用 UE 数学与算法 91 项（direct-port 63 / adapt-interface 20 / reference-only 8）。
> **日期**：2026-12-05。

---

## 目录

- [1. 执行摘要与五子系统成熟度总览表](#1-执行摘要与五子系统成熟度总览表)
  - [1.1 五句话结论](#11-五句话结论)
  - [1.2 成熟度总览表](#12-成熟度总览表)
  - [1.3 十个 P0：必须先止血的正确性/安全问题](#13-十个-p0必须先止血的正确性安全问题)
  - [1.4 全局判断：差距的本质不是算法，而是四条连线](#14-全局判断差距的本质不是算法而是四条连线)
- [2. 跨子系统架构共性短板](#2-跨子系统架构共性短板)
- [3. 分模块深度审计](#3-分模块深度审计)
  - [3.1 VoxelSDF](#31-voxelsdf)
  - [3.2 SurfaceCache / SurfaceCard](#32-surfacecache--surfacecard)
  - [3.3 SpatialAccel](#33-spatialaccel)
  - [3.4 VirtualTexture](#34-virtualtexture)
  - [3.5 NanoMesh](#35-nanomesh)
- [4. 分阶段加固与迭代路线图](#4-分阶段加固与迭代路线图)
- [附录 A：证据索引与路径对照](#附录-a证据索引与路径对照)
- [附录 B：评审检查清单](#附录-b评审检查清单)

---

# 1. 执行摘要与五子系统成熟度总览表

## 1.1 五句话结论

1. **五个子系统都不是"玩具"，而是"骨架正确、闭环缺失"的半成品**：数据格式、CPU 参考实现、确定性、边界校验普遍达到可交付水准；缺的是把数据送进 GPU、把需求读回 CPU、把变化增量同步、把多个模块接成一条链的工程闭环。
2. **最危险的缺陷不是"慢"，而是"静默错"**：clipmap 纹理从未被写入（VoxelSDF）、卡片在物体局部空间求光（SurfaceCache）、反馈 VtId 8 bit 回绕（VirtualTexture）、桶溢出直接丢几何（NanoMesh）、SAH 浮点转无符号 UB（SpatialAccel）——这些都不会崩溃、不会报错，只会让画面或数据"悄悄不对"。
3. **十个 P0 中有 9 个可以在 1–3 天内以极小改动止血**（清零/门控、单一分母、整型夹取、双段栈、抖动、IO 出线程、增量脏页、世界变换入记录）；只有 NanoMesh 的层级遍历与 VoxelSDF 的 GPU compose 属于结构性补齐。
4. **追赶 UE 5.6 不需要引入任何第三方**：91 项可复用算法全部是纯数学/纯容器/纯着色器代码，62 项可直接移植；Maho 自己的 SpatialAccel BVH 足以替代 Embree，Maho 的 RDG/RHI 足以承载 UE 的 pass 结构，缺的是"移植决策 + 验收指标"。
5. **最大的战略资产是确定性**：五套系统都能做到"同输入两次构建逐字节一致"，这是 UE 因 ParallelFor + 哈希容器而明确不保证的能力；任何并行化/增量化的改造都必须把它作为不可退让的 CI 门槛，否则会在获得性能的同时失去唯一的回归武器。

## 1.2 成熟度总览表

成熟度采用 L1–L5 五级：L1 仅有接口/资源创建；L2 可运行原型（单场景可出图，但闭环缺失）；L3 最小可用（正确性闭合，性能/规模受限）；L4 工业级（有预算、有反馈、有退化策略）；L5 与 UE 同级（GPU-driven、跨模块闭环、可观测）。

| 子系统 | 规模与形态（实测） | 现状定位 | 成熟度 | 核心差距等级 | 首要 P0/P1 加固项 | 跨子系统联动缺口 |
|---|---|---|---|---|---|---|
| **VoxelSDF** | 5 文件 / 2009 行；纯 CPU 烘焙 + 两层稀疏 brick 体 + 4 级环绕 clipmap 记账 + 非阻塞整卷上传 | CPU 烘焙与编码契约正确、字节可复现；GPU 侧只完成"资源创建 + 记账"，clipmap 纹理创建后从未被写入；instance 只进 CPU vector | **L2**（CPU L3 / GPU L1） | **P0×2 / P1×6 / P2×4 / P3×2** | ① cascade 清零 + `bClipmapValid` 门控 ② 绝对取模 + FullBakeOrigin 锚定 ③ 脏 brick scatter 上传 ④ GPU compose + GPU object buffer ⑤ brick 自由表 | 需要 SpatialAccel BVH 替代 `O(res³×tri)` 暴力烘焙（`IVoxelSDF.h:948` 已提到 `KSpatialBvhGlsl`）；需要 GPUDriven 的对象裁剪/compose 协议；需要与 VT/NanoMesh 共用 feedback ring、page allocator、telemetry |
| **SurfaceCache / SurfaceCard** | 5 文件 / 约 4600 行（ISurfaceCache.h 1483、MeshCardBuilder.h 460、BuddyAtlasAllocator.h 308、SurfaceCacheModule.cpp 1640） | Lumen 的"外壳"完整：六面卡 + 静态 G-Buffer + 时间切片 relight + 采样 snippet；缺世界空间正确性、按需分页、真实遮蔽、多次弹射 | **L2** | **P0×1 / P1×6 / P2×5 / P3×1** | ① 96 B 记录扩到 112 B，加 WorldToLocal + bAxisXFlipped ② 页表 + 距离 LOD + 重分配滞后 ③ per-object `CardLookup[6]` ④ staging 配额/一次性大 staging ⑤ RegisterObject 失败路径清记录 | 与 VirtualTexture 共用"页表 + 反馈压缩 + 驻留调节器"；与 VoxelSDF/RSMD 共用阴影与 SDF 查询；与 GPUDriven 共用实例表与 cull 结果 |
| **SpatialAccel** | 4 文件；64 B BVH2 节点 + 16-bin SAH + 30-bit LBVH + 逆 preorder refit + 三查询 + 两块 GPU buffer + 单一 GLSL 片段 | 机制纯度、布局纪律、确定性三项最好；但停在"一次性结构"：无时间切片、无脏跟踪、无增量插入、无 fat AABB、无全局旁路、无 GPU 精确射线、64 深栈静默丢子树、`MissLink` 是死字段 | **L3−**（机制 L4 / 闭环 L2） | **P0×3 / P1×5 / P2×4 / P3×1** | ① SAH 整型 UB 单一入口 ② 双段栈 + LBVH 深度钳制 ③ 可选 `PrimAabb` 或 1 prim/leaf ④ TOI 序压栈 ⑤ refit 脏段上传 | 是 VoxelSDF 烘焙、NanoMesh TLAS、SurfaceCache 遮挡查询的共同底座；缺"统一 query 协议（ray/sweep/pairs）"与"GPU 精确几何"能力位 |
| **VirtualTexture** | 3 文件 / 2787 行（IVirtualTexture.h 425、VirtualTextureCodec.h 601、VirtualTextureModule.cpp 1761） | 单物理池 + 每纹理多 mip 页表 + 持久映射反馈环的极简 VT；"永不黑洞"由构造保证；缺抖动、压缩、增量页表、异步 IO、LOD、多层、驻留调节 | **L2** | **P0×3 / P1×10 / P2×3 / P3×1** | ① 反馈 1/256 抖动 + 容量 4096 ② IO 出录制线程 ③ 页表增量重建 ④ VtId 世代化 ⑤ 跨帧请求队列 ⑥ 多层页表 | 与 NanoMesh 共用异步 IO 队列、页池、反馈环、LRU；与 SurfaceCache 共用页表分配器与压缩反馈；需要 RHI 补显式 fence |
| **NanoMesh + GPUDriven 消费侧** | NanoMesh 4 文件（约 3900 行）+ GPUDriven 6 文件（约 9000 行） | Builder 的工程骨架（纯机制、确定性、边界门、页目录前置）可交付；运行时缺节点层级、压缩编码、异步流式、SW 光栅；**P0：LOD cut 用两个不同球比较同一条误差 ⇒ 父子同绘带** | **L3−**（Builder L3 / 运行时 L2） | **P0×1 / P1×11 / P2×6 / P3×2** | ① 单分母 LOD cut 止血 ② 4-wide 节点层 + 持久遍历 ③ 页含已量化顶点 ④ 属性 quadric + 边约束 ⑤ 16bit 引用 + 每簇量化 ⑥ 组规模 8..32 | 依赖 SpatialAccel TLAS；与 VirtualTexture 共用流式协议/反馈优先级/批量安装；依赖 RHI 的 indirect、64-bit VisBuffer、subgroup |

**总体判定**：五子系统平均处于 **L2+**，距离 UE 5.6 的工业闭环约 **1–2 个代际**——几何处理（NanoMesh 简化/DAG/编码）差 1–2 代；GPU-driven 与流式闭环（VoxelSDF/VT/NanoMesh 消费侧）差 2 代；数据结构与布局纪律（SpatialAccel/VoxelSDF 格式）基本同级，个别点（确定性、边界门）反超 UE。

## 1.3 十个 P0：必须先止血的正确性/安全问题

| # | 子系统 | 缺陷 | 一句话影响 | 最小止血动作 | 验收断言 |
|---|---|---|---|---|---|
| P0-1 | VoxelSDF | clipmap 纹理创建后从未被写入（无 upload / 无 compute / 无 clear） | 采样即脏显存；4 级 cascade 白占显存 | 初始化后逐 cascade 填 255；`GetClipmapTexture` 加 `bClipmapValid` 门控 | 空场景采样恒为 `+MaxDistance`；未 Update 过返回空句柄 |
| P0-2 | VoxelSDF | 环绕寻址锚点与 CPU origin 语义不一致，且无 full recapture | 相机一动场就与世界解耦（遮挡滑动、AO 抖动、传送后整片错） | GLSL 改绝对取模 `frac((P-O)/Voxel/R)`；CPU 记 `FullBakeOrigin`；`abs(delta) > R/2` 置 `bFullRecapture` | 连续移动 3R 后与 CPU `SampleTrilinear` 误差 < 1 量化步；R+3 传送后哨兵值残留为 0 |
| P0-3 | SurfaceCache | GPU 卡记录只存局部 OBB，无世界变换；直接光/天空在物体局部空间求值 | 物体绕 Z 旋转 90° 后，世界朝 +X 的面仍按局部 +Y 取光 | 记录扩到 112 B：`WorldToLocal` 3×3 + origin + `bAxisXFlipped`；中继 shader 全程世界法线 | 8 组旋转 oracle：旋转后各面 radiance 与未旋转容差 ≤ 1e-3 |
| P0-4 | SpatialAccel | SAH 分箱 `(uint32)((Value-Origin)*Scale)` 未夹取负值/inf，浮点转无符号是 UB | 构建结果依赖编译器与优化等级，破坏确定性；换 Clang 后整棵树拓扑变化 | 抽唯一 `ComputeBin`：`if (!(Norm > 0)) return 0;` 再夹上界；`AxisExtent > 1e-3` 才分箱 | UBSan/`/fsanitize=float-cast-overflow` 全量单测零报告；1000 次乱序 fuzz 逐字节一致 |
| P0-5 | SpatialAccel | 64 深固定栈溢出静默丢子树；LBVH 无深度上限；注释宣称"安全"不成立 | 1e6 图元或退化分布时 GPU 静默少画、CPU 可能爆栈 | 双段栈（inline 64 + heap）；LBVH `KMaxLbvhDepth=48`，超限 median；上传前断言 maxDepth ≤ 60 | 栈溢出计数恒 0；构造共线/共面极端场景可见集完整 |
| P0-6 | SpatialAccel | GPU 端无法做精确 ray：per-primitive AABB 从不上传，多图元叶带统一返回 band 入口距离 | 同一棵树 CPU/GPU 射线答案必然分歧；GPU 拾取/阴影射线错 | 加可选 `PrimAabbBuffer`（f16 量化 + 头，10⁵ 图元约 1.2 MB）或静态树强制 1 prim/leaf | 静态 + 动态各 10⁴ 条随机射线，CPU/GPU 命中集完全一致 |
| P0-7 | VirtualTexture | 反馈逐像素对同一 uint `atomicAdd`，无抖动/去重/权重；环仅 256 条且溢出静默 | 1080p 全屏缺页约 200 万次同地址原子；几帧内环打满，最需要预取时全丢 | 移植 1/256 像素 tile 抖动；容量 256→4096；加 `FeedbackOverflow` 计数 | `Overflow==0 && LostPages==0`；全屏缺页 GPU 增量 < 0.15 ms |
| P0-8 | VirtualTexture | SVT 图块在 RDG 执行体内同步 `ReadFileRange`，每页 73984 B，无异步/转码/批量 | 命令列表录制线程被磁盘 IO 阻塞，最坏帧尖峰 | 新增 `FVTUploadQueue`，Setup 前提交 IO；execute 只做已完成 memcpy | 稳态 120 帧 `GetBlockingUploadCount/ReadbackCount` 不变；最坏帧 CPU 录制增量 < 0.3 ms |
| P0-9 | VirtualTexture | 页表全量重建 + 全链重传（`Mip×Y×X` 三重循环 + 祖先遍历） | 16384² 纹理最坏约 167k 次随机访存/纹理；8 张同时变化 2.5–6 ms/帧 | 只重建/只上传脏页及其祖先链；后续对齐 UE 的 painter/masked 矩形 + GPU 光栅化 | 全量脏 vs 8 页脏耗时比 < 50×；稳态每页表一个 pass |
| P0-10 | NanoMesh | GPU LOD cut 用"子簇自己的球"与"父组联合球"两个分母比较同一条误差，Self/Parent 两半不再互补 | 不产生空洞，但整段过渡距离父子同绘 ⇒ 过度绘制 + LOD 抖动/缝合线闪烁 | 两半统一用 `ParentBounds` 作分母（K 在组内共享）；根治为节点层遍历 | 组内误差跨度 4× 的合成资产扫 200 个距离，每簇被选中次数恒为 1，同绘计数为 0 |

> **P0 修复顺序建议**：P0-7/P0-8/P0-9（VT 三条，互相独立）→ P0-4/P0-5/P0-6（SpatialAccel，纯 CPU/ABI 改动）→ P0-3（SurfaceCache，一处记录 + 一处 shader）→ P0-1/P0-2（VoxelSDF，两步走）→ P0-10（NanoMesh，一行止血 + 后续节点层）。

## 1.4 全局判断：差距的本质不是算法，而是四条连线

把五个子系统的差距按"缺失的连线"归类，会得到比"按模块列清单"更清晰的结论：

| 缺失的连线 | 表现 | 涉及子系统 | UE 5.6 的对应机制 | 补齐后的收益 |
|---|---|---|---|---|
| **L1 instance → field** | SDF instance 只进 CPU vector，从不进 GPU buffer；clipmap 无数据源 | VoxelSDF | `CullObjectsToClipmapCS` + `GlobalDistanceFieldCompositeObjects.usf` + packed object/data buffer | API 承诺成立；clipmap 才有内容可写 |
| **L2 dirty → GPU** | 整卷 dense 展开 + 全纹理拷贝；页表全量重建；refit 整树重传 | VoxelSDF / VirtualTexture / SpatialAccel / NanoMesh | scatter uploader、页表 painter、脏段/脏项上传、批量安装 | 单帧成本与"变化量"成正比，而非与"总量"成正比 |
| **L3 demand → residency** | 无 mip、无 per-asset 状态机、无 GPU 反馈回读、无预算降级、无逐出 | VoxelSDF / SurfaceCache / VirtualTexture / NanoMesh | wanted-mips 回读环、页表 + LRU + `PageFreeThreshold`、优先级 + 父页闭包、驻留调节器 | 大场景可渐进加载；显存可控；不卡顿 |
| **L4 geometry → raster** | 逐簇扁平评估、无节点层、无 SW 光栅、无深度/材质分桶 | NanoMesh + GPUDriven | 4-wide 层级 + 持久工作队列 + HW/SW 分流 + 材质/深度 bin | 剔除与光栅成本随"屏幕覆盖"而非"资产规模"增长 |

这四条连线同时解释了为什么"每个模块单看都还行，合起来就是不成"：**Maho 目前是五个高质量的单向管道，而不是一张有反馈的图**。第 4 节的路线图就是按这四条连线组织的，而不是按模块组织的。

---

# 2. 跨子系统架构共性短板

## 2.1 硬编码容量上限：配置即重编，规模天花板写在公共头文件里

五个子系统都存在"关键容量编译期常量 + 无 resize/迁移"的问题，且多数上限远低于格式本身允许的值：

| 子系统 | 硬编码上限（证据） | 格式允许 / UE 对照 | 后果 |
|---|---|---|---|
| VoxelSDF | `KVoxelSdfMaxInstances=256`（`IVoxelSDF.h:65`）、`KVoxelSdfClipmapCascades=4`（`:62`）、Bricks/轴 clamp 64（`VoxelSDFModule.cpp:503-505`）、`KMeshSdfMaxResolution=512`（`VoxelSDFCodec.h:56`） | UE：clipmap 6、per-asset 分辨率 256 默认但格式可扩、atlas 按需增长 | 内容超 384³ 体素必须改码重编；instance 上限对植被/道具明显不足 |
| SurfaceCache | `MaxCards=64`（`ISurfaceCache.h:83`）、`MaxCardResolution=128`（`:71`）、图集 ≤ 4096 | UE：页 128²、ResLevel 3..11、卡上限 512、`MaxCardsPerMesh=32` | 近处 128 上限、远处同占显存；显存效率与画质同时次优 |
| SpatialAccel | `KGPUDrivenMaxInstances=1<<18`（`IGPUDriven.h:63`）、`KGPUDrivenMaxMeshRanges=4096`（`:58`） | UE：primitive 20 bit（1,048,576）、instance 24 bit | 2¹⁸ 成为真实瓶颈；4096 range 与写入 16 bit 不一致 |
| VirtualTexture | `KVTMaxPhysicalTilesPerAxis=32`（`IVirtualTexture.h:79`）、`KVTMaxFeedbackRequests=256`（`:82`）、staging 固定约 1.88 MB/slot（`VirtualTextureModule.cpp:72-73`） | UE：`LOG2_MAX_PAGETABLE_SIZE=12`→4096、反馈按视口自适应、staging 按格式分池租约 | 池最多 1024 页（4352² RGBA8=75 MB/层）；反馈容量与分辨率脱钩 |
| NanoMesh | `KMaxClustersPerPage` 默认 8（`INanoMesh.h:177`）、`KMaxClustersPerGroup=4`（`NanoMeshBuilder.h:93`）、`MaxLodLevels=16`（`INanoMesh.h:66`）、`StreamingPagesPerFrame=4`（`GPUDrivenInternal.h:1301`）、VisBuffer 解析上限 4096（`GPUDrivenShaders.h:1407`） | UE：root 64 / streaming 256 簇/页、组 8..32、页预算按字节、VisBuffer64 | 页数量级差 30×；组宽导致层数膨胀；4096 硬顶限制单资产簇数 |

**共性根因**：这些上限大多是"实现时为了先跑通"设的防御值，但没有被提升为 `FConfig` 字段，也没有"配置变更时重建 + 内容迁移"的路径。UE 的做法不是"没有上限"，而是"上限可推导 + 超限可退化"（按占用率定 page atlas 尺寸、按距离桶截断预算、按页字节预算而非页数）。

## 2.2 CPU 线性扫描、全量重建与同步阻塞：复杂度的量级错误

这是五子系统里**最一致、也最容易被低估**的共性问题：几乎每个"每帧/每次变化"的路径都写成"对全表扫一遍"，而 UE 对应路径都是"与变化量成正比"。

| 位置 | 当前复杂度（证据） | 触发规模 | UE 对应 | 目标复杂度 |
|---|---|---|---|---|
| VoxelSDF brick 分配/释放 | `AllocateBrick` 全表扫 + `FreeBrick` 求最高已用 slot（`IVoxelSDF.h:288-347`），嵌在 `BuildSparseVolume` 的每 brick 循环里（`VoxelSDFModule.cpp:442-452`）⇒ **O(N²)** | Bricks=64³=262,144 时最坏约 3.4×10¹⁰ 次比较 | `FDistanceFieldBlockAllocator` 自由链 + 高水位（`DistanceFieldStreaming.cpp:460-489`） | O(1) 摊销 |
| VoxelSDF 上传 | `BuildDenseUploadImages` 无条件整池展开（`VoxelSDFModule.cpp:752-804`），每次上传重跑（`:828`） | 最大配置 128 MiB 池 + 4×128 MiB staging | 按 brick scatter + 每帧 8 MB 预算（`DistanceFieldStreaming.cpp:326-393, 906-987`） | O(脏 brick) |
| SurfaceCache 采样 | `SurfaceCacheBlendRadiance` 对 `Index < CardCount` 全表循环，每卡 load 96 B（`ISurfaceCache.h:1456-1480`） | 64 卡满表 ≈ 每着色点 6 KB 带宽 | per-object `CardLookup[6]` + 页表一次间接（`LumenCardCommon.ush:199-248`） | O(6) |
| SurfaceCache 注册回滚 | 失败路径不清已写 `CardRecords`（`SurfaceCacheModule.cpp:970-1014`） | 每次失败泄漏 1 槽（上限 64） | 先规划后提交，失败整体放弃（`LumenSceneRendering.cpp:831-866`） | 无部分状态 |
| SpatialAccel refit | 改每个节点 AABB 就整棵树重传（`BvhBuilder.h:788-803` + `SpatialAccelModule.cpp:230-241`） | 10⁵ 实例 ≈ 每次 6.8 MB 上行 | 脏项 scatter + 并行填 shader data（`GPUScene.cpp:1259-1273`） | O(脏段) |
| VirtualTexture 页表 | `RebuildPageTable` 三重循环 + 逐页祖先链（`VirtualTextureModule.cpp:1302-1343`） | 16384²×8 mip ≈ 167k 次随机访存/纹理 | 排序键 + 二分 EqualRange 的 painter/masked（`TexturePageMap.cpp:471-534`） | O(脏页 log N) |
| VirtualTexture 去重 | 线性查 `PendingPages`（`VirtualTextureModule.cpp:1064-1073`） | 一次 21845 页 → 约 4.8 亿次比较 | 开放寻址哈希表（`UniquePageList.h:26-84`） | O(1)/条 |
| NanoMesh 页查找 | `FindPageOfCluster` 线性扫所有页 × 每簇 × 每组成员（`GPUDrivenModule.cpp:5575-5711`） | 10k 簇 / 5k 组 / 100 页 ≈ 5×10⁹ 次比较 | `GPUPageToLastPendingPageIndex` + 页索引（`NaniteStreamingManager.cpp:1942-2060`） | O(1) 查表 |
| NanoMesh 流式去重 | 双重 O(n²)：遍历所有资产 + 线性查 Pending（`GPUDrivenModule.cpp:5884-5912`） | 每帧 256 条请求 | 优先级 + 范围合并 + 哈希（`NaniteStreaming.ush:19-47`） | O(n) |

**共性根因**：Maho 的容器多是 `std::vector` + 线性查找，缺少"索引/自由链/哈希/堆"这层基础设施；而 UE 把这些基础设施做成了可复用的模板（`FBinaryHeap`、`TStaticHashTable`、`FDisplacementMap`、block allocator）。移植算法时若只移植公式不移植数据结构，复杂度不会改善。

**同步阻塞**同样跨模块：VT 的同步 `ReadFileRange`（`VirtualTextureModule.cpp:1572-1595`）、NanoMesh 的 `StreamPageIn` 在录制线程直接读盘（`GPUDrivenModule.cpp:5714-5751`）、VoxelSDF 的整卷 `CopyBufferToTexture`、SpatialAccel 的整树 `UploadBuffer`——四条路径都把"IO/传输"放在帧线程上。UE 的统一答案是"异步任务 + 暂存池 + 就绪页批量安装"。

## 2.3 GLSL 硬编码绑定槽与 ABI 漂移：三份实现、无能力协商

Maho 的着色器是"字符串拼接 + 固定 binding"模式，跨模块复用时没有槽位注册表，也没有 ABI 版本校验：

| 证据 | 问题 |
|---|---|
| `ISurfaceCache.h:1411` `layout(std430, binding=12)` 全局可见 SSBO，无 per-instance 索引表 | 槽位 12 被 SurfaceCache 独占；新增模块只能继续往后占，冲突靠人工记忆 |
| `ISurfaceCache.h:1101-1115` 96 B 记录 + `sizeof/offsetof` 双向 `static_assert`，GLSL 逐字段对应（`:1401-1409`） | 这是正确做法，但只在模块内自洽；跨模块（如 GPUDriven 的 80 B range、VT 的 32 B 页表项）没有统一的打包/版本协商 |
| `VoxelSDFModule.cpp` 的 GLSL 常量块与 C++ 常量逐一对齐 + `static_assert`（`IVoxelSDF.h:154-157`） | 同上，单模块内很严，跨模块无契约 |
| `GPUDrivenModule.cpp:3069-3072` 描述符 ABI 固定为 **4 SSBO / 8 采样纹理** | 这是宿主 RHI 的硬约束；任何新模块想复用 cull pass 都必须挤进这个预算，没有"能力位"可查 |
| NanoMesh 的 LOD cut 在 **三处**重复实现：`GPUDrivenShaders.h:185-221`、`:520-556`、`GPUDrivenModule.cpp:1574-1615` | 三份拷贝导致 P0 缺陷必须三处同改；UE 的对应逻辑只有 shader 侧一份（`NaniteClusterCulling.usf:288-338`） |

**建议的跨模块契约**（Phase 2 落地）：
1. 新增 `MahoShaderBindingRegistry.h`：集中声明每个 binding 的 `(set, binding, type, owner, version)`，构建期生成校验表，运行期 `static_assert`/日志双保险。
2. 每个 GLSL 片段带 `MAHO_ABI_VERSION` 与结构体 `sizeof` 断言；宿主在拼接时校验，不匹配直接拒绝创建 PSO（而不是运行期读到错位数据）。
3. 把"重复三份"的数学抽成单一片段常量（如 `KSpatialBvhGlsl`、`KClusterLodCutGlsl`），由各 pass 拼接，从结构上消除漂移。

## 2.4 缺失的 GPU-Driven 闭环与跨模块联动协议

按 1.4 的四条连线展开，五个子系统在"闭环成熟度"上的分布极不均衡：

| 闭环能力 | VoxelSDF | SurfaceCache | SpatialAccel | VirtualTexture | NanoMesh/GPUDriven |
|---|---|---|---|---|---|
| GPU 侧对象裁剪 | 无 | 无（全表采样） | 有（节点并行 prune，但不下降） | N/A | 有（逐实例球-视锥 + HZB） |
| GPU 生成流式请求 | 无 | 无 | 无 | 有（但逐像素原子、无去重） | 有（但无优先级/范围/父页） |
| GPU→CPU 回读环 | 无 | 无 | 无 | 有（单环、无 fence/epoch） | 有（持久映射、单缓冲） |
| 页表/驻留状态机 | 无（整卷） | 无（单级 buddy） | 无 | 有（单级、全量重建） | 有（页池，但无优先级/LRU 位） |
| 每帧预算与退化 | 无 | 仅 8 卡/帧 round-robin | 无 | 有（单预算 8，混用 SVT/RVT） | 有（4 页/帧，硬编码） |
| 间接调度 / 压实 | 无 | 无 | 无（掩码贴图） | 无（CPU 逐 mip copy） | 有（4 桶 MDI，但无深度/材质桶） |
| 跨模块共享协议 | 无 | 无 | 无 | 无 | 无 |

**关键结论**：五个子系统各自都"有一半闭环"，但两两之间没有共享协议。最明显的三个重复建设机会：
- **反馈环**：VT 的 `FeedbackBuffers`、NanoMesh 的 `StreamingFeedbackBuffers`、未来 VoxelSDF 的 wanted-mips 回读，本质是同一个"GPU 写请求 → CPU 惰性读 → 去重 → 优先级排序"的组件。
- **页/槽分配器**：VT 的 `PhysicalSlots` LRU、SurfaceCache 的 buddy、VoxelSDF 的 `BrickPoolIndex`、NanoMesh 的 page pool，都是"固定容量 + 驱逐 + 锁定"的变体。
- **对象/实例 GPU 表**：VoxelSDF 的 `FSdfInstanceDesc`、SurfaceCache 的 96 B card 记录、GPUDriven 的 112 B instance，都是"world transform + bounds + flags + asset index"的不同拼写。

Phase 3 应把它们抽成三个 Pure-Mechanism 组件：`MahoStreamingCore`（反馈环 + 优先级 + 回读）、`MahoPageAllocator`（页/槽 + LRU + 锁定 + 阈值）、`MahoInstanceTable`（打包 ABI + 上传 + 能力位）。

## 2.5 压缩、量化与显存/带宽效率：普遍落后 2–9×

| 子系统 | Maho 存储形态 | UE 5.6 形态 | 倍率（估算） |
|---|---|---|---|
| VoxelSDF | 8 bit/体素，但编码范围是 `±maxExtent/2`（全 AABB），无窄带；brick 6 usable + 2×1 texel（75% 效率） | 8 bit + 窄带 `MaxEnc = voxelDiag×4`；brick 7 usable + 2×0.5 texel（87.5%） | 同显存下表面精度差约 1 个数量级；存储效率差 1.17× |
| SurfaceCache | Albedo RGBA8 + Normal RGBA8 + Depth R8 + Radiance RGBA16F；无 mip、无 BC | 5 层 G-Buffer（RGBA8/BC7、RG8/BC5、G8、G16、R11G11B10/BC6H）+ mip + 页表 | 显存/带宽约 2–4× |
| SpatialAccel | 64 B/节点，2-wide，全 fp32；无压缩、无 LOD 元数据 | Nanite 52 dword/4-wide（约 52 B/孩子），含 LOD 误差/页索引位域 | 每孩子带宽约 1.6×，信息密度差一代 |
| VirtualTexture | 136² RGBA8 = 73984 B/页；无 BC/ASTC；无 sRGB/线性双视图 | 128² BC1 = 8192 B、BC5/BC7 = 16384 B；UAV 别名直压 | 显存/IO/采样带宽 4–9× |
| NanoMesh | u32 索引 + 每顶点约 20 B 原始属性（量化后 16 B）；整资产 AABB + UNORM16 | 16 bit 顶点引用 + zigzag delta + 每簇 21 bit/轴 + 14 bit UV float | 体积约 3–5× |

**共性根因**：五套格式都停留在"先能存下"的阶段，没有把"位宽预算"当成一等设计变量。UE 的做法是先定"每顶点/每页/每节点多少 bit"，再反推哪些信息必须保留——这正是 91 项可复用算法里占比最大的一类（位域打包、量化启发式、zigzag、自定义浮点、BC 解包）。

## 2.6 资源生命周期、帧序与线程安全：隐式契约多于显式保证

| 风险 | 证据 | UE 对照 |
|---|---|---|
| staging 环无 fence | VoxelSDF 4 槽取模（`VoxelSDFModule.cpp:833-834`）；SurfaceCache 4 槽但单次可传 64 卡（`SurfaceCacheModule.cpp:48-56, 1178-1194`）；VT 回读注释断言"fence has been waited"但插件不持 fence（`VirtualTextureModule.cpp:1086-1093`） | RDG 生命周期、`FFeedbackGPUFencePool`、per-frame Lock/Unlock |
| 立即销毁 | `DestroyGpuBvh` 立即 `DestroyBuffer`（`SpatialAccelModule.cpp:199-209`）；`EnsureBuffer` 先 Release 再 Create，失败即清空调用方 handle（`:175-197`） | RDG 统一回收；先建后删 |
| 数据竞争 | VT `RequestPage/MarkRegionDirty` 任意线程读 `Textures[]`，帧线程 `std::move` 整体赋值（`VirtualTextureModule.cpp:914, 970, 988-1042`）；VoxelSDF `Stats` 非原子、scratch 是 mutable 成员（`VoxelSDFModule.cpp:187-188, 872-877`） | `FRecursiveMutex`、TryLock 批刷、渲染线程提交队列 |
| 隐式"帧末等待" | VT 反馈读回的 Correctness 依赖宿主 `Wait(GetLastSubmitTaskHandle())`，接口未表达 | 显式 fence + epoch 校验 |

**共性根因**：Maho 的 RHI 只有"slot 隐式等待"，没有暴露 `FRHIFence`/timeline；插件层于是各自发明"我相信宿主会等"的隐式契约。Phase 1 必须在 RHI 补显式 fence（或复用 slot timeline semaphore），否则所有流式/回读路径都无法独立验证。

## 2.7 数值防御、确定性与"静默失败"

**确定性是 Maho 的强项，但正在被"静默失败"侵蚀**。五套系统里至少 8 处缺陷属于"不崩溃、不报错、结果错"：

| 静默失败 | 证据 | 表现 |
|---|---|---|
| clipmap 从未写入 | `VoxelSDFModule.cpp:582-603` vs 唯一 Copy 目标 `:860-870` | 随机闪烁/漏光/整屏错误遮蔽 |
| 环绕锚点错位 | `IVoxelSDF.h:1029-1031` vs `VoxelSDFModule.cpp:925-931` | 遮挡跟随相机滑动 |
| 卡片局部空间求光 | `SurfaceCacheModule.cpp:110-116` | 物体一旋转直接光/天空全错 |
| 注册回滚留悬垂记录 | `SurfaceCacheModule.cpp:970-1014` | 槽位缓慢泄漏 + 统计失真 |
| SAH 整型 UB | `BvhBuilder.h:371-383, 445-458` | 换编译器后拓扑变化、剔除率下降 |
| 栈溢出丢子树 | `BvhBuilder.h:889-892, 973-976, 1070-1073` | 特定关卡布局少画 |
| VtId 8 bit 回绕 | `IVirtualTexture.h:366-370` + `VirtualTextureModule.cpp:903` | 第 256 次注册后反馈永久失效，纹理停在 root mip |
| 预算截断丢请求 | `VirtualTextureModule.cpp:1077-1080, 1169-1180` | RVT 画笔只更新前 8 页，其余永久旧内容 |
| 桶溢出丢几何 | `GPUDrivenShaders.h:732-737` | 画面缺一块但无指标 |
| codec Inf 边界 | `VoxelSDFCodec.h:164-239` vs `:100-108` | 恶意/损坏资产 → 全场 NaN |

**共性根因**：错误处理策略是"返回 false / 静默 return"，没有"计数器 + 高水位 + 日志通道"的统一约定。UE 的对应做法是 `INC_DWORD_STAT`、`UE_LOG` 限流、GPU 高水位回读告警。Maho 需要一套跨模块的 `FMahoDiag`（计数 + 一次性告警 + CSV），否则 P0 修完之后仍然无法防止新的静默失败。

**确定性资产清单**（必须保留）：
- VoxelSDF：固定 z→y→x 遍历 + 无并行 + 保守量化（`MeshSdfBaker.h:241-278`）。
- SurfaceCache：平局按三角形顺序、buddy 最低索引扫描、`IsLayoutSound()` 不变量（`MeshCardBuilder.h:141-301`；`ISurfaceCache.h:546-612`）。
- SpatialAccel：稳定两趟划分 + 固定 tie-break + `(code,id)` 全序（`BvhBuilder.h:434-471, 709-719`），已有 `SameTree` 单测。
- VirtualTexture：`.mvtex` 结构证明（`VirtualTextureCodec.h:399-585`）。
- NanoMesh：Morton+三角形号全序、quadric cost+顶点号全序、构建两次逐字节对拍（`NanoMeshBuilder.h:972-980, 1813-1825`）。

## 2.8 可观测性与可证伪性：计数器有，但"代价"没有

| 子系统 | 已有 | 缺失 |
|---|---|---|
| VoxelSDF | `FVoxelSdfStats` 13 个计数（`IVoxelSDF.h:813-828`） | 上传字节、CPU/GPU 耗时、trace 步数、占用率 |
| SurfaceCache | `Stats`（SkyBakes 等）+ 从树重算统计 | 每帧捕获耗时、无效 invocation、按需页命中率 |
| SpatialAccel | `FSpatialQueryStats` 的 `VisitedNodes`（`ISpatialAccel.h:81-91`） | 构建耗时、上传字节、栈溢出计数、脏段比例 |
| VirtualTexture | `StreamedInPages/EvictedPages/RvtBakedPages/FeedbackRequests`（`IVirtualTexture.h:173-192`） | 丢失反馈、唯一页数、反馈延迟、MipBias、DeferredPages |
| NanoMesh | `FGPUDrivenFrameStats/BvhStats/StreamingStats`（`IGPUDriven.h:478-554`） | 桶溢出计数、上传字节增量、每页安装耗时 |

**共性根因**：统计停留在"数量"，没有"代价"（字节/微秒/步数）与"丢失"（overflow/lost/stale）。没有代价就无法做性能回归，没有丢失就无法发现静默失败。

## 2.9 重复实现与单一真相源：三份拷贝是 P0 的温床

| 重复项 | 份数 | 证据 | 风险 |
|---|---|---|---|
| NanoMesh LOD cut | 3 | `GPUDrivenShaders.h:185-221`、`:520-556`、`GPUDrivenModule.cpp:1574-1615` | P0 必须三处同改；已出现"CPU 孪生复制了同一缺陷" |
| VoxelSDF 解码 | 4 | CPU 体素、CPU 采样、GLSL（`IVoxelSDF.h:975-985`）、codec | 目前一致（有 `static_assert`），但新增 mip/page 时易漂移 |
| 页表位布局 | 2 | `VirtualTextureModule.cpp:82-87` 与 `IVirtualTexture.h:355-363` | 已是"必须严格一致"的注释契约，无编译期校验 |
| SurfaceCache 记录布局 | 2 | C++ `:1101-1115` 与 GLSL `:1401-1409` | 有 `sizeof/offsetof` 断言，但仅在 C++ 侧 |
| SpatialAccel 节点布局 | 3 | C++ 结构、`offsetof` 断言、GLSL 片段（`ISpatialAccel.h:109-127, 284-478`） | 有断言；但 `MissLink` 字段"写了没人读"说明契约也会腐化 |

**建议**：把"格式即契约"从口号变成机制——单一 `constexpr` 布局描述 + 代码生成（C++ struct / GLSL 片段 / 校验函数三者同源），至少在 Phase 2 覆盖 VoxelSDF page/mip、VT 多层页表、NanoMesh 节点表这三个即将扩展的格式。

# 3. 分模块深度审计

**统一约定**：
- 每个模块先给"真实实现画像"（只写源码能证明的事实），再给"差距清单"（按 P0/P1/P2/P3 分级），再给"可复用算法移植清单"，最后给"值得保留的架构亮点"。
- 严重度定义：**P0-Critical** = 正确性/安全/UB，可能产出错误画面或未定义行为，必须在任何内容生产前修复；**P1-High** = 结构性缺失，阻断规模化/流式/AAA 闭环，应在当前里程碑修复；**P2-Medium** = 画质/效率/健壮性差距，排在 P0/P1 之后；**P3-Low** = 可观测性/格式卫生，可 opportunistic 处理。
- 路径写法严格继承侦察员原文：VoxelSDF 的 Maho 文件为绝对路径清单 + 文件名简写；其余模块为相对 Maho 根目录；UE 为相对 UE 根目录。所有 `文件:行号` 均为实读证据，不是推测。

## 3.1 VoxelSDF

### 3.1.1 Maho 当前真实实现画像

**审计文件（Maho，全量通读，5 文件 / 2009 行）**

| 文件 | 行数 | 角色 |
|---|---|---|
| `Plugins/VoxelSDF/Public/VoxelSDF/IVoxelSDF.h` | 1131 | 纯机制契约：常量、两层稀疏体、烘焙资产、GPU 配置/统计、GLSL 片段 |
| `Plugins/VoxelSDF/Private/MeshSdfBaker.h` | 284 | CPU 精确烘焙器（Voronoi 最近点 + 广义绕数） |
| `Plugins/VoxelSDF/Private/VoxelSDFModule.cpp` | 1009 | 模块 + 服务实现（上传、clipmap、instance） |
| `Plugins/VoxelSDF/Public/VoxelSDF/VoxelSDFCodec.h` | 247 | `.masset` 编解码 |
| `Plugins/VoxelSDF/CMakeLists.txt` | 43 | 依赖红线 |

**UE 5.6 审计文件（17 个）**

```text
Engine/Source/Runtime/Engine/Public/DistanceFieldAtlas.h
Engine/Source/Runtime/Engine/Private/DistanceFieldAtlas.cpp
Engine/Source/Runtime/Renderer/Private/DistanceFieldStreaming.cpp
Engine/Source/Runtime/Renderer/Private/DistanceFieldObjectManagement.cpp
Engine/Source/Runtime/Renderer/Private/GlobalDistanceField.cpp
Engine/Source/Runtime/Renderer/Private/DistanceFieldAmbientOcclusion.cpp
Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush
Engine/Shaders/Private/DistanceField/GlobalDistanceFieldUtils.ush
Engine/Shaders/Private/DistanceField/GlobalDistanceFieldUpdate.ush
Engine/Shaders/Private/DistanceField/GlobalDistanceField.usf
Engine/Shaders/Private/DistanceField/GlobalDistanceFieldCompositeObjects.usf
Engine/Shaders/Private/DistanceField/GlobalDistanceFieldObjectGrid.ush
Engine/Shaders/Private/DistanceFieldLightingShared.ush
Engine/Shaders/Private/DistanceFieldAOShared.ush
Engine/Shaders/Private/MeshDistanceFieldCommon.ush
Engine/Shaders/Private/DistanceFieldStreaming.usf
Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp
```

> **路径纠偏**（5.6 实测，避免后续走空路）：`Runtime/MeshUtilities` 已不存在，烘焙器在 `Source/Developer/MeshUtilities`；`GlobalDistanceFieldShared.ush` 在 `Shaders/Private/DistanceField/` 下；`GlobalDistanceFieldUpdate.usf` 已改为 `.ush` 且只有 41 行，主体在 `GlobalDistanceField.usf`；mesh DF 的 atlas/砖分配/流式整体搬到 `Renderer/Private/DistanceFieldStreaming.cpp`，`DistanceFieldAtlas.cpp` 只剩 async queue / DDC key / Landscape atlas。

**实现画像（只列源码可证事实）**

1. **两层稀疏 brick 体**：`KVoxelBrickUsable=6`（`IVoxelSDF.h:46`）、`KVoxelBrickBorder=1`（`:49`）、`KVoxelBrickPhysical=8`（`:52`），`static_assert` 锁死 8³=512（`:154-157`）。L1 为每 brick 一个 `R32_UInt`：`BrickX(10)|Y(10)|Z(10)|State(2)`（`:79-110`）；L2 为 8³ `R8_UNorm` 物理 brick，Empty/Solid 零 L2 存储。距离编码 `Encode/Decode/Quantize`（`:118-152`）语义为 `0=-Max`、`127/128≈表面`、`255=+Max`，且解码值恒 ≤ 真实距离（保守）。
2. **CPU 精确烘焙**：`ClosestPointOnTriangle` 为 Ericson §5.1.5 Voronoi 区域投影，含零面积三角形退化为最近顶点（`MeshSdfBaker.h:44-121`）；符号为广义绕数 `TriangleSolidAngle` + `Winding=ΣΩ/4π`，`abs(w)>0.5` 判内（`:124-141, 267-271`）；逐体素遍历全部三角形（`:254-264`），遍历顺序固定 z→y→x（`:241-248`），无并行、无随机 ⇒ 逐字节可复现。复杂度 `O(res³×tri)`，512³×10⁴ tri ≈ 1.3×10¹² 次"最近点 + 立体角"。
3. **上传只有整卷 dense 展开一条路**：`BuildDenseUploadImages` 无条件 `assign` 整个 dense pool（`VoxelSDFModule.cpp:752-753`：`PoolX=BricksX*8`，Bricks=64 时 512³=134,217,728 B），逐 brick 逐 texel 拷贝（`:786-804`）；`UploadSparseVolumeToGpu` 每次重跑该展开（`:828`），对 Indirection/BrickPool 各发一次全 mip `CopyBufferToTexture`（`:862, 868`）；`GetStagingBytes` 把同样大小乘进每个 slot（`:527-534`），`KVoxelSdfStagingSlots=4`（`:51`）⇒ 最坏 512 MiB 常驻 CPU→GPU 缓冲。
4. **4 级环绕 clipmap 只做 CPU 记账**：`EnsureGpuResources` 用 `R8_UNorm + Sampled|Storage|TransferDst` 创建 4 张 `ClipmapTextures`（`:582-603`），但全文件唯一的 `CopyBufferToTexture` 目标是 Indirection 与 BrickPool（`:860-870`）；`UpdateClipmapCenter`（`:904-983`）只累加 `DirtySlices` 与 `OriginVoxels`；`SetupPasses`（`:218-226`）显式写明 "contributes no commands"；`GetClipmapTexture`（`:985-989`）把未初始化纹理句柄直接暴露给消费者。
5. **GLSL 片段**：位域解包（`IVoxelSDF.h:975-984`）、brick 定位（`:991-1000`）、稀疏采样短路（`:1009-1022`）、nearest/trilinear 环绕采样（`:1026-1056`）、球体追踪（`:1069-1128`，`MinStep=VoxelSize*0.25`、`HitEps=VoxelSize*0.5`、空 brick 用 AABB 出口一次跨过）。
6. **instance 只进 CPU vector**：`RegisterSdfInstance` 仅 `Instances.push_back(Desc)` + 计数（`VoxelSDFModule.cpp:886-902`），硬上限 256（`IVoxelSDF.h:65`）；`FSdfInstanceDesc` 含 `FMat4 + 2×FVec3 + float + const char* DebugName`（`:831-838`），从不 build 成 packed buffer，`DebugName` 有跨帧悬挂风险。

**关键量化事实**

| 指标 | 数值 | 证据 |
|---|---|---|
| 代码规模 | 2009 行 / 5 文件 | 文件清单 |
| 最大 brick 配置 | 64³ = 262,144 bricks，L2 = 512³ = 128 MiB | `VoxelSDFModule.cpp:503-505, 752-753` |
| 最大 staging | 4 × 128 MiB = 512 MiB | `:51, 527-534` |
| brick 分配最坏比较 | ≈ ΣSlot ≈ 3.4×10¹⁰ | `IVoxelSDF.h:288-347` + `VoxelSDFModule.cpp:442-452` |
| 512³ 烘焙最坏求值 | ≈ 1.3×10¹² 次最近点+立体角 | `MeshSdfBaker.h:241-278` |
| 默认 clipmap 显存 | 4 × 32³ R8 = 128 KiB；最大 4 × 128³ = 8 MiB | `:582-603` + 默认半径 `IVoxelSDF.h:800` |

### 3.1.2 与 UE 5.6 的差距清单（14 项）

| ID | 级别 | 差距 | Maho 证据 | UE 5.6 源码证据 | 影响 | 加固方案 |
|---|---|---|---|---|---|---|
| VX-01 | **P0-Critical** | clipmap 纹理创建后从未被写入：4 级 cascade 的数据通路完全缺失（无 upload、无 compute、无 clear） | `VoxelSDFModule.cpp:582-603` 创建 4 张 `R8_UNorm`；唯一 Copy 目标为 Indirection/BrickPool（`:860-870`）；`UpdateClipmapCenter`（`:904-983`）只记账；`SetupPasses`（`:218-226`）无命令；`GetClipmapTexture`（`:985-989`）直接暴露未初始化句柄 | `GlobalDistanceField.usf:398-557` AllocatePagesCS；`:249-338` tile 压实；`GlobalDistanceFieldCompositeObjects.usf:78-256` 逐 voxel 合成；`GlobalDistanceFieldMip.usf` 降采样；`GlobalDistanceField.cpp:1123-1130` 中心吸附、`:1181-1201` slab、`:1205-1212` 退化全量 | 采样读到驱动未清零的脏显存，表现为随机闪烁/漏光/整屏错误遮蔽；4 个 cascade 显存纯浪费 | 第一步：Initialize 后逐 cascade 填 255（=+MaxDistance 空场）+ `bClipmapValid` 门控；第二步：新增 GLSL 450 compute pass，输入 SDF instance buffer + 相机位置，直接写 Storage 3D（已声明 Storage，无需改 RHI），首版整 cascade 重算；第三步：按 page/slab 增量。验收：同场景两次 cascade `memcmp` 一致、空场景全 255、移动一 voxel 仅边界 slab 改写 |
| VX-02 | **P0-Critical** | 环绕寻址锚点与 CPU origin 语义不一致：滚动后相对 UV 的 wrap 读到上一位置陈旧 texel，且无失效/重算兜底 | `IVoxelSDF.h:1029-1031` 用 `(WorldPos-ClipOrigin)/VoxelSize` 再取模；三线性逐轴独立 wrap（`:1049`）；CPU origin 是逐 voxel 累加的任意 delta（`VoxelSDFModule.cpp:925-931, 963-970`），未锚定"最后一次全量写入"；delta 被 clamp 到 ±R（`:958`），超环跳跃只标 R 个 slice | `GlobalDistanceField.cpp:1266-1269` `ScrollOffset=(LastPartialUpdateOrigin-FullUpdateOrigin)%ClipmapSizeInPages`（注释：不搬数据只更新 slab）；`GlobalDistanceFieldShared.ush:193-200` `frac` 两次（`frac(-1e-9)=1.0` 采到环另一端） | 相机一旦移动，采样点与世界位置解耦：遮挡跟随相机滑动、远处阴影/AO 抖动、传送后整片错误亮度 | 改"绝对取模"寻址：GLSL `UV=frac((WorldPos-ClipOrigin)/VoxelSize/R)`；CPU 记 `FullBakeOriginVoxels` 且只在整 R 倍数推进，另存 `ScrollOffsetVoxels` 仅用于统计/脏区；`FVoxelClipmapCascade` 增 `bFullRecapture + RecaptureReason`，`abs(delta)>R/2` 或视锥/体素尺寸变化时整环重算。验收：连移 3R 后与 CPU `SampleTrilinear` 误差 < 1 量化步；R+3 传送后哨兵值残留 0 条 |
| VX-03 | **P1-High** | 上传只有整卷 dense 展开：无脏区、无按 brick scatter、无每帧预算；最大配置单次 128 MiB、staging 合计 512 MiB | `VoxelSDFModule.cpp:752-753` 无条件 `assign` 全池（512³=134,217,728 B @ Bricks=64）；`:786-804` 逐 brick 逐 texel；`:828` 每次重跑；`:862, 868` 各一次全 mip Copy；`GetStagingBytes`（`:527-534`）× 4 槽（`:51`）；`:873-877` 额外 O(pool) `ComputeStats` | `DistanceFieldStreaming.cpp:326-393` brick 坐标/数据双缓冲，按 `RoundUpToPowerOfTwo(NumBrickUploads)` 扩容；`:138-180` `ScatterUploadDistanceFieldAtlasCS`；`DistanceFieldStreaming.usf:26-54` 逐 brick 写 `RWTexture3D`；`:906-987` 每帧 `CVarTextureUploadLimitKBytes` 默认 8192 KB 超限 break；`:552` indirection 走 `FRDGScatterUploader` | 每次重烘/编辑付"全池 CPU 展开 + 全纹理拷贝"；128 MiB 拷贝数十 MB/ms 级带宽；无法帧内流式；显存/内存账数倍于数据 | `FSparseVoxelVolume` 增脏 brick 列表（`AllocateBrick/FreeBrick/SetBrickTexel` 里 push 线性索引，O(1)）；上传只打包脏 brick 的 8³ block + L1 entry；发"坐标+数据"scatter compute（已有 Storage 用法）或 per-brick 区域 Copy；加 `PerFrameUploadBytes` 与跨帧续传。验收：单 brick 修改帧 staging 写入 < 1 KiB、GPU 拷贝恰 1 个 8³ block、`UploadCount == 脏 brick 数` |
| VX-04 | **P1-High** | 没有流式/反馈闭环：无 mip 链、无 per-asset 分页、无 GPU 生成请求回读、无逐出策略 | `FMeshSdfAsset` 单级体（`IVoxelSDF.h:667-676`）；`FSparseVoxelVolume` 单级 brick 池（`:188-210`）；`:819-826` 预算检查后整卷上传，不满足即整体失败；全篇无 readback buffer、无异步 IO、无 per-asset 状态机 | `MeshDistanceFieldUtilities.cpp:432-437` 逐 mip 折半；`:539-564` 最低 mip 进 `AlwaysLoadedMip`、其余 `StreamableMips`；`DistanceFieldStreaming.usf:132-176` GPU 用 mip 世界 AABB 与 object AABB 判 wanted 1/2/3，`InterlockedMax` 汇总；`.cpp:780-904` 回读环只取 `IsReady`、两遍保证 mip1 先于 mip2；`:806-808, 868` 内存超限拒绝高 mip；`:491-512` 异步 IO；`:840-863` 逐出 + 归还 + 重传 mip0 | 大场景无法渐进加载；首帧/瞬移长时间卡顿或整体失败；显存不可控；远距离只能采最高精度 | 三层：(a) 烘焙期加 mip 链（对已有 asset 用 2×2×2 box **min** 保守降采样），`FSparseVoxelVolume` 加 `MipIndex`；(b) 运行时 per-asset 状态机（`WantedNumMips/ResidentNumMips`）+ readback 环；(c) `PerFrameUploadBytes` + `MemoryBudgetBytes`，超预算 Pop 最高 mip 并重推 `NumMips`。验收：200 asset 场景逐帧上传 ≤ 预算、峰值 ≤ 105%、逐出后查询退化为"更保守（更大）" |
| VX-05 | **P1-High** | brick 分配/释放是 O(N) 线性扫描嵌在 O(N) 循环里 ⇒ 建体 O(N²)，最大配置约 3.4×10¹⁰ 次比较 | `IVoxelSDF.h:288-305` `AllocateBrick` 全表扫描；`:338-347` `FreeBrick` 求最高已用 slot 扫全表；`VoxelSDFModule.cpp:442-452` 每 brick 至少调用其一；`:306-311` 每次分配 resize 池 | `DistanceFieldStreaming.cpp:460-489` `FDistanceFieldBlockAllocator::Allocate` 先弹 `FreeBlocks` 尾部、不足才推进 `MaxNumBlocks`；`Free` 只 `Append`；`:96-101` 粒度 `CVarDistanceFieldBlockAllocatorSizeInBricks` 默认 16；`:845-852` indirection 自由段分配器 | 烘焙/重建时间随体规模平方增长，实际 grid 天花板远低于格式上限；这也是默认只敢用 8³ brick 的真实原因 | `BrickPoolIndex` 隐式空闲表换显式 `FreeSlots`（`std::vector<uint32>`，Allocate `pop_back`、Free `push_back`）+ `NextUnusedSlot` 高水位；Free 不扫峰值 slot，改维护 `UsedCount`，或保留高水位但用 bitset 求最高位。验收：64³ brick 建体从分钟级到秒级，且 Indirection/BrickPool 字节与旧实现完全一致（直接用现有确定性回归） |
| VX-06 | **P1-High** | 烘焙器是 `O(res³×tri)` 单线程暴力：无 BVH、无窄带、无并行，512³ 上限工程不可用 | `MeshSdfBaker.h:241-278` 每 voxel 遍历全部三角形，同时算 `ClosestPointOnTriangle`（`:44-121`）与 `TriangleSolidAngle`（`:124-141`）；无空间加速、无 `ParallelFor`、无 band；Resolution 允许 512（`:161`） | `MeshDistanceFieldUtilities.cpp:192-209` `rtcPointQuery` + 回调里 `args->query->radius = sqrt(ClosestDistanceSq)` 单调收缩剪枝；`:369-383` 98 条分层半球射线；`:279-283` `Hit>0 && HitBack>0.25*NumDirections` 判内；`:474-488` 逐 brick `ParallelForTemplate`；`:446-449` `MaxDistanceForEncoding=voxelDiag×BandSize(4)`；`:512-516` 全空/全实整块丢弃 | 生产 mesh 烘焙时间不可接受，无法"编即所见"；暴力法无窄带，必须存 ±(AABB/2) 全范围，精度/显存都更差 | 用 Maho 自己的 SpatialAccel BVH（`IVoxelSDF.h:948` 已提到 `KSpatialBvhGlsl`）替代 Embree：BVH 最近三角形 + 查询半径收缩；外层 res 循环换 `ParallelFor`（每 brick 一 task，brick 内仍 z→y→x 保证确定性）；band 化 `MaxDistance=voxelDiag×4`，band 外写 255 并当作 Empty；保留绕数符号作离线 oracle 逐字节比对。验收：10k tri / 128³ < 2 s（8 核），与旧实现差异只允许出现在 band 外 255 区 |
| VX-07 | **P1-High** | 没有任何 GPU compose：SDF instance 只进 CPU vector，从不进 GPU buffer，也不参与体素化 | `VoxelSDFModule.cpp:886-902` 仅 `Instances.push_back(Desc)` + 计数；硬上限 256（`IVoxelSDF.h:65`）；`FSdfInstanceDesc`（`:831-838`）含 `FMat4 + 2×FVec3 + float + const char*`，无 shader 参数消费、无 packed buffer；全文件无 object buffer / cull grid / compose pass；`DebugName` 裸指针跨帧悬挂 | `DistanceFieldLightingShared.ush:150-200, 232-301` packed object bounds（stride 3 float4）与 data（stride 10 float4，flags 位域塞 `.w`）；`GlobalDistanceField.usf:104-149` `CullObjectsToClipmapCS` 顺带写 `RWHasPendingStreaming`；`:621-695` cull grid（`CULL_GRID_FACTOR=4`）；`GlobalDistanceFieldCompositeObjects.usf:46-73` `CompositeMeshSDF` 用 min 求并，`:120-180` 逐 tile 取对象并组内早退（`MAX_CULLED_DF_OBJECTS=511` 多趟） | "实例化 SDF 进入全局场"的 API 承诺完全不成立：注册后场内容不变；clipmap 无数据源的根因 | 定义 Maho GPU object buffer：bounds 2×float4（center+radius, extent+flags）、data 4×float4（worldToVolume 3×4、volumeExtent+bias、volumeToWorldScale+assetIndex）；`RegisterSdfInstance` 写 CPU staging 并标脏；compose compute 逐 page/tile 先 AABB 距离裁剪再逐 voxel min；asset 走 `StructuredBuffer<float4>`（借鉴 10/10/10/2 打包 NumMips）；`DebugName` 改索引或调用方持有。验收：两重叠 instance 并集与 CPU 手工 min 逐 voxel 一致；256 instance 全可见时 compose 时间可测且线性 |
| VX-08 | **P1-High** | 上传路径无线程/帧序安全：staging 环形缓冲无 fence，scratch 是 mutable 共享成员，Stats 非原子 | `VoxelSDFModule.cpp:833-834` `StagingCursor % size` 后 `++`，无 fence/timeline/帧号；`IndirectionScratch/PoolScratch` 是 mutable 成员（`:187-188`），上传直接写（`:828`）；Stats 被 `:872-877`、`:944/971/981`、`:900` 无锁写，`GetStats` 直接返回拷贝（`:136`） | `DistanceFieldStreaming.cpp:552` indirection 走 `FRDGScatterUploader`；`:368-393, 525-545` 上传缓冲按帧 Lock/Unlock；`:789-804` 回读环只消费 `IsReady`；`DistanceFieldAtlas.h:431-443` 任务队列 `FCriticalSection + TSet`；同文件 `:355-377` 显式取消/阻塞语义 | 同帧两次上传或 CPU 领先 GPU 4 帧以上时 staging 被覆写（花屏/错 brick）；多线程注册 + 更新数据竞争、Stats 撕裂；难复现，常被误判驱动问题 | 每 slot 记 `(FrameIndex, FenceHandle)`，取槽前查完成，未完成则等待/跳过本帧（宁可丢一帧不覆写）；scratch 改局部/per-slot；Stats 改 `std::atomic<uint64_t>` 或明确"仅渲染线程可写"并断言；`RegisterSdfInstance` 改渲染线程提交队列。验收：连续 8 帧各 2 次上传压力下 GPU 读到字节与预期一致；TSan/并发压力零报告 |
| VX-09 | **P2-Medium** | 缺少窄带（band）+ mip 的编码策略：全 AABB 范围 ±(extent/2) 单级 R8，远距离查询无粗级可用 | `MeshSdfBaker.h:222-223` `MaxDistance=0.5×maxExtent`；`FMeshSdfAsset` 无 mip（`IVoxelSDF.h:667-676`）；GLSL 只认单级 `sampler3D`（`:1009-1022`） | `MeshDistanceFieldUtilities.cpp:446-449` `MaxDistanceForEncoding=VolumeSpaceDistanceFieldVoxelSize.Size()*BandSizeInVoxels`；`DistanceFieldAtlas.h:43` `BandSizeInVoxels=4`；编码 `(Scale,Bias)=(2*MaxEnc,-MaxEnc)`（`:449`）；查询端先采最低 mip、`abs(d)>0.25*MaxEncoded` 就停（`DistanceFieldLightingShared.ush:452-472`） | 同样 8 bit，表面附近有效精度取决于 block 尺寸而非体素尺寸；"远离表面"与"无数据"不可区分（UE 用 1.0=无数据 + page invalid），远场 trace 步数不稳定 | `MaxDistance` 语义改为 `voxelDiag×BandSizeInVoxels`，band 外统一 255 并在 brick 分类时当 Empty（与现有机制天然契合）；asset 增 `MipCount` 与按 mip 的 `(Scale,Bias)`，采样按 `abs(d)>0.25*MaxEnc` 断链升降。验收：同显存下表面量化误差 ≤ 1/4 体素；远场返回单调且不小于真实距离（fuzz 断言） |
| VX-10 | **P2-Medium** | instance/纹理/分辨率全是硬编码上限，且无分页/整理/按占用率定尺寸能力 | `IVoxelSDF.h:65` `KVoxelSdfMaxInstances=256`、`:62` `KVoxelSdfClipmapCascades=4`；`VoxelSDFModule.cpp:503-505` Bricks/轴 clamp 64；`:512` ClipmapResolution clamp [8,128] 且强制 2 的幂；`VoxelSDFCodec.h:56` `KMeshSdfMaxResolution=512`；L1 维度一旦决定固定（`:543-580` 只在句柄无效时创建） | `DistanceFieldStreaming.cpp:989-1006` brick atlas XY 固定 128、Z 按需 pow2 增长，超 `MaxAtlasDepthInBricks` 后按 4 对齐；`:32-42` CVar；`:57-74` indirection atlas min 64 / max 512；`:1157-1181` `DefragmentIndirectionAtlas`；`GlobalDistanceField.cpp:477-494` page atlas 尺寸由所需 page 数 × 占用率（clamp 0.1..1）× 是否双 cache 推导；`:446-457` cluster 数与分辨率由 view distance 推导 | 内容超 64³ brick（=384³ 体素）必须改码重编；无法同进程跑不同精度多个场；256 instance 对植被/道具明显不足 | 三个上限提升为 `FVoxelSdfConfig` 字段（保留硬上限做防御）；L1/L2 支持"配置变更重建 + 内容迁移"（逐 brick 重定位，复用 `BrickPoolIndex`）；instance 改 GPU buffer 按需 pow2 扩容 + 复制。验收：同进程先后 Initialize 两种尺寸不泄漏句柄（现有 0 leaked handles 断言可扩展多轮）；instance 超旧 256 仍正确 |
| VX-11 | **P2-Medium** | 精度与数值防御：绝对 float32 世界坐标、无 frac 双重保护、CPU 侧边界 brick 采样回读同一 brick | `IVoxelSDF.h:993-999, 1029-1030, 1078-1087` 全程 `WorldPos - V.WorldOrigin`；三线性逐 tap 独立 wrap（`:1049`）但无双 frac；CPU `SampleTrilinear` 在最后不满 6 voxel 的 brick 上把越界 texel clamp 回同一 block（`:575-579` `ClampedIndex`），读到本 brick 边界而非邻居 | `GlobalDistanceFieldShared.ush:193-200` `ComputeGlobalUV` 用 `TranslatedWorldPosition`；`:214-247` 采样；`:416-448` `FLWCVector3/FDFVector3` 双精度路径；`:198` 注释 `frac` 两次防 UV==1.0；`MeshDistanceFieldCommon.ush:15-28` 盒距离 + SDF 并 `max(DistanceToOccluder, DistanceToBox)`（`:28`） | 坐标绝对值 > ~1e5 后 float32 减法精度不足一个体素（1e5 处 eps≈0.0078，接近 0.25 m 体素的 3%），远处阶梯/闪烁；CPU/GPU 采样不一致使"CPU 断言、GPU 渲染"的验证链失效 | GLSL API 改收相对相机的 `TranslatedWorldPos`，`WorldOrigin` 一并平移（CPU 用 double 算平移量避免大数相减）；wrap 统一 `frac(frac(x))`；CPU `SampleTrilinear` 边界 brick 真正跨 brick 取数（复用 `SetVoxel` 的 `BuildPlacements` 逻辑）而非 clamp。验收：200 km 处场与原点同构场逐体素一致；1e6 随机点 CPU/GPU 最大误差 ≤ 1 量化步 |
| VX-12 | **P2-Medium** | trace 质量与防御策略缺失：固定 MinStep/HitEps、无表面膨胀、无 coverage、无抖动 ⇒ 薄面漏光与条带 | `IVoxelSDF.h:1097-1098` `MinStep=max(VoxelSize*0.25,1e-4)`、`HitEps=VoxelSize*0.5`；`:1108` 命中条件 `D<HitEps`；无表面膨胀、无 covered/not-covered、无逐步噪声、无跨 cascade 步长衔接；空 brick 跳跃用 AABB 出口 T（`:1076-1087`），射线离开场后仍采样（`BrickOf` clamp） | `GlobalDistanceFieldUtils.ush:115-123, 189-192` 逐 clipmap 段推进并携带 `MinRayTime`；`:129` `MaxSteps=256`；`:139-144` 粗 mip 预采样 + 阈值切换；`:167-171` `Expand=VoxelExtent*saturate((t-bias)/(2*VoxelExtent))*lerp(NotCovered,Covered,Coverage)`；`:178` 命中回退 `max(t+d-Expand,0)`；`:184-186` 步长 `max(d*StepFactor, MinStepFactor*VoxelExtent)`，未覆盖区 `NotCoveredMinStepScale` 保底；`:98, 173` `InterleavedGradientNoise` 逐像素/逐步抖动；`:216` `ClipRayToStartOutside` 的 `(32/31)t-1/31` 拉入技巧 | one-sided/薄面（植被、布料、面片）稳定漏光；步长固定使低曲率步数偏高、高曲率欠采样，表现为 AO 条带与阴影爬行 | 三段式升级：(1) 命中判据 `d<Expand` 并回退 `t_hit=max(t+d-Expand,0)`；(2) 步长加 `StepFactor/MinStepFactor` 并提供 `NotCoveredMinStepScale`；(3) 交错梯度噪声对首步与每步 ±0.5 步抖动；补 `ClipRayToStartOutside` 等价函数。验收：单面 quad 45° 掠射漏光率与 UE 同参数统计可比；AO 条带方差下降 |
| VX-13 | **P3-Low** | codec 解码路径未复用 Validate 的有限性检查：Inf 边界能通过解码并产出 NaN 采样；头注释字节数与实际不符 | `VoxelSDFCodec.h:100-108` Validate 拒绝非有限值（`!(Value==Value) \|\| !(Value>-3e38) \|\| !(Value<3e38)`）；`:164-239` Decode 只靠 `IsValid()`；`IVoxelSDF.h:691` `IsValid` 只做 `BoundsMax>BoundsMin`，`+Inf > 有限值` 成立 ⇒ 带 Inf 边界载荷解码成功，`SampleLocalDistance` 的 `(BoundsMax-BoundsMin)/Resolution` 得 Inf → NaN；`KPayloadHeaderBytes` 注释写 "4 u32 + 7 f32 + 1 u64"（`:59-60`），实际是 2 u32 + 7 f32 + 3 u32 + 1 u64（`:17-27`），`static_assert(244)` 校验正确、注释错误 | `DistanceFieldAtlas.cpp:143-157` `AppendDistanceFieldConstantsToClassSchema` + `DISTANCEFIELD_DERIVEDDATA_VER` 整体版本化，版本不匹配整体失效；`DistanceFieldLightingShared.ush:412-416` 未存 brick 显式给最大可编码距离，保证"无数据"不产生 NaN | 损坏/恶意 `.masset` 让整个场返回 NaN，球体 trace 里 `d<eps` 恒真（立刻命中）或 NaN 传播到着色；表现"模型全黑"而非"加载失败"，难定位 | Decode 读完 7 个 float 立刻插入与 Validate 完全相同的有限性/范围检查，最好抽 `IsFiniteInRange(float)` 让两处共用，杜绝再次分叉；修正 `KPayloadHeaderBytes` 注释。验收：Inf/NaN/极小 extent 三类畸形载荷单测全部 false 且 `Out` 为空 |
| VX-14 | **P3-Low** | 缺少代价可观测性：只有计数字段，没有 per-frame 预算/耗时/命中率统计，无法做性能回归 | `IVoxelSDF.h:813-828` `FVoxelSdfStats` 只有 `AllocatedBricks/EmptyCells/SolidCells/TotalDirtySlices/UploadCount` 等计数；无 CPU/GPU 耗时、上传字节、trace 步数分布、CSV/日志通道；`MAHO_LOG_INFO` 只在成功路径一行（`VoxelSDFModule.cpp:481-484, 676-679`） | `DistanceFieldStreaming.cpp:28` `CSV_DEFINE_CATEGORY`；`:88-94` `LogAtlasStats`；`:1689+` `ListMeshDistanceFields` 按资产排序输出 `FMeshDistanceFieldStats`；`MeshDistanceFieldUtilities.cpp:16-24` cook stats、`:627-643` 打印烘焙耗时/占用率/三角形数；`:808-814` atlas 占用打印 | 任何优化无法数字验收，只能靠体感；回归时无法定位是上传、compose 还是 trace 变慢 | `FVoxelSdfStats` 增 `UploadedBytes/LastUploadMicros/BakeMicros/TraceStepsTotal/BrickOccupancyRatio`；成功日志改 debug 通道按需聚合。验收：一帧可打印"上传字节/耗时/占用率/脏 brick 数"四元组，CVar 关闭时零额外开销 |

### 3.1.3 可复用 UE 5.6 数学/算法移植清单（15 项）

| 编号 | 算法 | UE 路径:行号 | 符号 | 复用级别 | 关键公式 / trick | 剥离 UE 耦合的落地方式 |
|---|---|---|---|---|---|---|
| VX-R01 | 窄带 SDF 编码 | `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp:446-449`；`Engine/Source/Runtime/Engine/Public/DistanceFieldAtlas.h:43`；`Engine/Shaders/Private/DistanceFieldLightingShared.ush:412-432` | `MaxDistanceForEncoding`、`DistanceFieldToVolumeScaleBias`、`BandSizeInVoxels=4`、`PF_G8` | **direct-port** | `MaxEnc=length(voxelSizeAxis)*4`；`Scale=2*MaxEnc`，`Bias=-MaxEnc`；`q=clamp(floor(((d-Bias)/Scale)*255+0.5),0,255)`；解码 `d=q/255*Scale+Bias` | 与 Maho 现有 `EncodeVoxelSdfDistance` 同构，只把 `MaxDistance` 换成 band；纯 float/int，无 UE 类型 |
| VX-R02 | 每级 mip 按需下降 | `Engine/Shaders/Private/DistanceFieldLightingShared.ush:452-472`；`Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp:432-437` | `DistanceToMeshSurfaceStandalone`、`NumMips`、`ReversedMipIndex`、`LocalToVolumeScale` | **direct-port** | `for ReversedMip in 0..NumMips-1: d=Sample(mip); if abs(d) > 0.25*MaxEncoded(mip) break;` | 先给 Maho asset 加 mip 链即可用；阈值 0.25*MaxEnc 防低 mip clamp 误判近表面 |
| VX-R03 | 10/10/10/2 位域打包 + 2 的幂 atlas 解码 | `Engine/Shaders/Private/DistanceFieldLightingShared.ush:101-121`；`Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:111-144` | `INDIRECTION_DIMENSION_MASK=0x3FF`、`LoadDFAssetData`、`FGlobalDistanceFieldPage`、`PackGlobalDistanceFieldPage`、`GLOBAL_DISTANCE_FIELD_PAGE_COVERAGE_BIT` | **direct-port** | `x=packed&0x3FF; y=(packed>>10)&0x3FF; z=(packed>>20)&0x3FF; numMips=packed>>30`；page `ox=idx&0x7F, oy=(idx>>7)&0x7F, oz=idx>>14`；`valid=packed<0xFFFFFFFF` | Maho 已有同款 `BrickX\|Y\|Z\|State`；可借 page 打包把 Empty/Solid 扩展为 `Allocated\|Empty\|Solid\|Reserved`，并用 1 bit 携带 coverage |
| VX-R04 | 稀疏 brick 有效性与 min/max 双阈值 | `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp:510-534`；`Engine/Source/Runtime/Engine/Public/DistanceFieldAtlas.h:39-45` | `BrickMinDistance`、`BrickMaxDistance`、`MIN_uint8`、`MAX_uint8`、`ValidBricks`、`InvalidBrickIndex` | **direct-port** | brick 有效 ⇔ `BrickMinDistance<255 && BrickMaxDistance>0`；全 255/全 0 不分配物理块 | Maho 的 `all(Byte==255)`/`all(Byte==0)` 是同思想更严格版；可借 min/max 跨度把 Solid 细分为"近似常量砖"省 L2 |
| VX-R05 | 环绕 clipmap 锚定取模 | `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:193-200`；`Engine/Source/Runtime/Renderer/Private/GlobalDistanceField.cpp:1266-1269, 1123-1130` | `ComputeGlobalUV`、`GlobalVolumeTranslatedWorldToUVAddAndMul`、`ScrollOffset`、`FullUpdateOriginInPages`、`LastPartialUpdateOriginInPages`、`ClipmapPageSize` | **direct-port** | `UV=frac(frac(P_world*Mul+Add))`，`Mul=1/(2*Extent)`；`ScrollOffset=(LastPartialOrigin-FullUpdateOrigin)%ClipmapSizeInPages`；`SnappedCenter=round(ViewOrigin/PageSize)*PageSize` | 这是 Maho clipmap 唯一缺的"正确性胶水"：shader 改绝对取模、CPU 记 `FullBakeOrigin` 即从错变对；二次 frac 必须有 |
| VX-R06 | 逐 clipmap 段推进 trace + MinRayTime | `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldUtils.ush:104-197`；`Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:358-395` | `RayTraceGlobalDistanceField`、`MinRayTime`、`IntersectionTimes`、`LineBoxIntersect`、`MaxSteps=256`、`StepFactor`、`MinStepFactor` | **direct-port** | 每级 k：`[t0,t1]=LineBoxIntersect(...)*L`；`t0=max(t0,MinRayTime,VoxelBias)`；若 `t0<t1` 在段内 sphere-trace，结束 `MinRayTime=t1`；步长 `t+=max(d*StepFactor, MinStepFactor*voxelExtent)` | Maho 的 `VoxelSdfTraceSparse` 只服务单场；这套结构可直接变成多 cascade 骨架，避免重复采样与跨级接缝 |
| VX-R07 | 表面膨胀抑制薄面漏光 | `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldUtils.ush:41-44, 164-182`；`:5` `ONE_SIDED_BAND_SIZE` | `ExpandSurfaceDistance`、`ExpandSurfaceScale`、`CoveredExpandSurfaceScale`、`NotCoveredExpandSurfaceScale`、`NotCoveredMinStepScale`、`ClipmapRayBias`、`Coverage` | **direct-port** | `Expand=VoxelExtent*saturate((t-VoxelBias)/(2*VoxelExtent))*lerp(NotCoveredScale,CoveredScale,Coverage)`；`d<Expand` 命中；`t_hit=max(t+d-Expand,0)` | 纯 float，无 UE 类型；膨胀随距离饱和到 1 体素，兼顾精度与 grazing 角不过度遮挡 |
| VX-R08 | Cone-trace AO 的立体角等分与二次步长 | `Engine/Source/Runtime/Renderer/Private/DistanceFieldAmbientOcclusion.cpp:267-281, 509-510`；`Engine/Shaders/Private/DistanceFieldAOShared.ush:10-39`；`Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:358-395` | `GAOConeHalfAngle`、`GAONumConeSteps=10`、`NUM_CONE_DIRECTIONS=9`、`AOLargestSampleOffset`、`AOStepScale`、`AOStepExponentScale`、`GetStepOffset`、`CalculateDistanceFieldApproxAO` | **direct-port** | `cosθ=1-1/N`；`L=Dmax/(1+tanθ)`；`t_i=S*((e*i)^2+1)`（5.6 用二次替代 exp2）；`S=L/2^(e*(Steps-1))`；`Occ+=W*max(d,0)/t_i`，`W*=0.5`；`AO=saturate(Occ/ΣW)` | 9 锥 × 10 步预算实时友好；Maho 完全没有 AO 消费端，可直接搬进 GLSL 作为首个 AO 实现 |
| VX-R09 | 中心差分梯度 + 零梯度回退 | `Engine/Shaders/Private/DistanceFieldLightingShared.ush:476-492`；`Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush:291-312` | `CalculateMeshSDFGradient`、`GlobalDistanceFieldPageCentralDiff`、`ComputeGlobalDistanceFieldNormal`、`VoxelOffset=0.5*VolumeSpaceVoxelSize`、`FallbackNormal` | **direct-port** | `g=float3(S(+x)-S(-x), S(+y)-S(-y), S(+z)-S(-z))`；`length(g)>0.001 ? g/length(g) : FallbackNormal`；偏移取 0.5 体素使其跨 brick 边界仍在有效插值域 | Maho 的 1-texel 全边界正是为这种差分准备的；零梯度回退是廉价必要防御 |
| VX-R10 | 按 page 的 GPU 分配器（自由链 + 原子 + 组内 min 早退 + 延迟归还） | `Engine/Shaders/Private/DistanceField/GlobalDistanceField.usf:344-365, 398-560, 565-608` | `InitPageFreeListCS`、`AllocatePagesCS`、`PageFreeListReturnCS`、`RWPageFreeListAllocatorBuffer`、`GroupMinPageDistance`、`InterlockedAdd`、`GLOBAL_DISTANCE_FIELD_INVALID_PAGE_ID` | **adapt-interface** | 初始化 `FreeListBuffer[i]=MaxPageNum-1-i`、`Allocator=MaxPageNum`；分配 `InterlockedAdd(Allocator,-1,Size)`，`Size>0` 取 `FreeListBuffer[Size-1]`；归还先写 `ReturnBuffer` 再由另一 pass 入链；组内 64 线程树形 min 归约，若 `MinDist±PageRadius` 与 `[-Influence,+Influence]` 无交集则释放 | 不依赖 RDG，只是 buffer + atomic；Maho 的 L2 池应从"一次性 dense 展开"改为页生命周期 |
| VX-R11 | GPU tile 压实 + 间接调度 | `Engine/Shaders/Private/DistanceField/GlobalDistanceField.usf:203-338, 621-695`；`Engine/Shaders/Private/DistanceField/GlobalDistanceFieldCompositeObjects.usf:15-16, 120-180` | `MAX_CULLED_TILES=511`、`SharedCulledBoundsList`、`SharedCullGridMask`、`PackPageUpdateTile`、`RWPageUpdateIndirectArgBuffer`、`MAX_CULLED_DF_OBJECTS=511`、`NumPasses` | **reference-only** | 位掩码 `BitIndex=x+(y+z*4)*4`（4³=64 位，`uint[2]`）；tile 打包 `x\|(y<<8)\|(z<<16)`（各 8 bit，≤256³）；超 511 外层多趟 | Maho 无 RDG 间接封装；但"先压实 tile 列表、再 indirect dispatch"可用自己的 command list + `dispatchIndirect` 复现，是走向 GPU-driven 的必经一步 |
| VX-R12 | 每 voxel 合成的早退上界 | `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldCompositeObjects.usf:46-73` | `CompositeMeshSDF`、`MaxEarlyOutDistance`、`MinDistance`、`ONE_SIDED_BAND_SIZE`、`bVoxelHasOneSidedMeshes`、`bVoxelHasTwoSidedMeshes` | **direct-port** | `MaxQueryDistance=min(InfluenceRadius, max(MinDistance_so_far, ClipmapVoxelExtent*ONE_SIDED_BAND_SIZE))`；查询距离超过它的对象直接跳过 | 把逐 voxel 遍历 256 instance 的复杂度从 O(objects) 降到常数级；`ONE_SIDED_BAND_SIZE=4*CoverageDownsampleFactor` |
| VX-R13 | 对象/资产 GPU 打包布局 | `Engine/Shaders/Private/DistanceFieldLightingShared.ush:96-101, 150-200, 232-301` | `DF_OBJECT_BOUNDS_STRIDE=3`、`DF_OBJECT_DATA_STRIDE=10`、`DF_ASSET_DATA_STRIDE=9`、`DF_ASSET_DATA_MIP_STRIDE=3`、`FDFObjectBounds`、`FDFObjectData`、`LoadDFObjectDataFromBuffer` | **adapt-interface** | bounds：`[centerHigh.xyz, _]`、`[centerLow.xyz, radius]`、`[extent.xyz, flags]`；flags 位域 bit0..5；data：3 行 worldToVolume + `[volumeExtent.xyz, signedBias]` + `[minMaxDrawDist.xy, selfShadowBias, sceneInstance]` + 3 行 volumeToWorld + `[volumeToWorldScale.xyz, assetIndex]`；`signed w` 双用（`abs()`=表面 bias、符号=是否双面） | Maho `FSdfInstanceDesc` 含指针、约 100 B，无法直接上传；这是可直接抄的 ABI：float4 对齐、布尔挤 `.w`、矩阵 3×float4 省略最后一行 |
| VX-R14 | 确定性分层半球方向集 + 背面投票定号 | `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp:369-383, 217-284` | `GenerateStratifiedUniformHemisphereSamples`、`FRandomStream(0)`、`SampleDirections`、`HitBack`、`PullbackEpsilon=1e-4` | **direct-port** | 49 个分层半球方向 + 49 个取反 z = 98；起点 `P'=P-1e-4*TraceDistance*dir`；判内 `Hit>0 && HitBack>0.25*98`；固定种子保证跨机一致 | Maho 绕数更严格但需遍历全部三角形；BVH 后可保留绕数作 oracle、半球投票作快速路径，两者用同一组固定方向做 A/B |
| VX-R15 | 流式闭环量化参数 | `Engine/Source/Runtime/Renderer/Private/DistanceFieldStreaming.cpp:44-48, 103, 780-904, 806-814, 868-870, 906-987` | `MaxStreamingRequests=4095`、`CVarTextureUploadLimitKBytes=8192`、`MaxStreamingReadbackBuffers`、`NumBricksBeforeDroppingMips`、`WantedNumMips`、`PassIndex` | **adapt-interface** | 回读环只取 `IsReady` 最旧项、不 spin-wait；两遍 `PassIndex=0` 只处理 `reversedMip<NumMips-1`、`PassIndex=1` 处理最后一级；`NumBricksBeforeDroppingMips=(MaxAtlasDepth-1)*XY*XY` 超限拒绝高 mip；每帧累计 `TextureUploadBytes≥8192 KB` 即 break | 这组数字是 UE 真实项目调出的工业默认值，可直接作为 Maho 流式系统初始参数集（预算 8 MB/帧、请求上限 4095、两遍 mip 分配） |

### 3.1.4 Maho 值得保留的架构亮点

1. **模块边界干净到可以当教科书**：`CMakeLists.txt:7-16` 明确"零跨插件 `.lib`（dumpbin 验证）"，只依赖 Math + RHI.Interfaces（header-only），Render/Asset/Log 只在 Private 侧以 Interfaces 出现并通过 `GetRHI()/GetAssetService()` 运行时探针获取（`VoxelSDFModule.cpp:282-302`）。对比 UE 的 `FDistanceFieldAsyncQueue` 深度绑定 UStaticMesh + DDC + `IAssetCompilingManager`（`DistanceFieldAtlas.h:326-446`），Maho 的"匿名 DLL + 运行时探针 + 安装即用、未安装即消失"更适合插件化引擎；新增 compose/streaming 也必须走这条路，不许引入 UObject 式耦合。
2. **CPU 半边无设备可用**：`BakeMeshSdf / BuildSparseVolume / SampleSparseVolume` 不需要 IRHI（`VoxelSDFModule.cpp:339-492`），配 `.masset` codec 后可在 CLI/服务器/cook 进程完整跑通——UE 的 editor-only 烘焙器（`Source/Developer` + Embree + DDC）做不到。
3. **精确、确定性、可做 oracle**：Voronoi 最近点（`MeshSdfBaker.h:44-121`，含零面积三角形顶点回退）与广义绕数定号（`:124-141`；`abs(w)>0.5` 使反向绕序也烘焙同一场，`:269-270`）在数学上比 UE 的 98 方向半球投票更严格；遍历顺序固定 + 无并行 + 无随机 ⇒ 逐字节可复现。将来换 BVH 时用它做逐字节回归，是 Maho 独有的测试资产。
4. **1-texel 全边界 brick 换取"真跨砖中心差分"**：6 usable + 2×1 texel（`IVoxelSDF.h:46-56`），使 in-brick 坐标落在 `[0.5,6.5]` 从而同时触及两侧边界（`:489-492` 注释与 `:991-1000` GLSL 严格对应）。UE 的 7 usable + 2×0.5 texel 存储效率更高（87.5% vs 75%），但代价是"离边界超过 0.5 voxel 就不能双线性采样"（`DistanceFieldLightingShared.ush:481-482` 明确写了这个限制），因此它的梯度必须在 0.5 体素内差分。Maho 的取舍对自己的用法（gradient + trace）其实更省心，应保留并写进设计文档作为"为什么我们不跟 UE 用 7"的理由。
5. **单一解码器三处共用**：`Encode/Decode/Quantize`（`IVoxelSDF.h:118-152`）被 CPU 体素、CPU 采样、GPU GLSL（`:975-985`）、codec 共用，语义在四处完全一致；GLSL 常量块（`:961-972`）与 C++ 常量逐一对齐并有 `static_assert`（`:154-157`）。这种"格式即契约"的做法要延续到 page/mip 扩展上。
6. **Empty/Solid 双零存储 + shader 一次 fetch 短路 + 空砖 AABB 一跳**：`IVoxelSDF.h:71-76, 1009-1022, 1113-1121`。与 UE 的"无效 brick ⇒ 最大可编码距离"（`DistanceFieldLightingShared.ush:412-416`）思想一致但更激进（连值都不读），且 CPU 侧 `ComputeStats`（`:585-639`）能直接证明压缩率，是很好的可观测性抓手。
7. **上传不阻塞调用者**：显式写入"staging 是常驻映射的 memcpy，绝不走 `GetBlockingUploadCount`，绝不 `WaitIdle`"（`VoxelSDFModule.cpp:15-18, 613-616, 840-844`）。方向完全正确，比 UE 的 `LockBuffer` 逐帧锁（`DistanceFieldStreaming.cpp:368-393`）更现代；只需补 fence（见 VX-08）而不必回退设计。
8. **ABI 卫生**：采样器是裸函数指针而非 `std::function`（`IVoxelSDF.h:846` 注释：堆闭包会在调用方模块析构）；`FSparseVoxelVolumeStats` 有 `trivially_copyable` 断言（`:642-643`）；codec 把"声明字节数 vs 实际存在 vs 自身维度乘积"三重比对放在唯一一次 `resize` 之前（`VoxelSDFCodec.h:201-228`）。这些都是 UE 侧因 UObject/序列化框架接管而做不到的硬优势。

## 3.2 SurfaceCache / SurfaceCard

### 3.2.1 Maho 当前真实实现画像

**审计文件（Maho，5 文件 / 约 4600 行）**

| 文件 | 行数 | 角色 |
|---|---|---|
| `Plugins/SurfaceCache/Public/SurfaceCache/ISurfaceCache.h` | 1483 | 值类型 + 96 B std430 卡记录 + 内嵌 GLSL |
| `Plugins/SurfaceCache/Private/MeshCardBuilder.h` | 460 | CPU 六面卡投影 + 软件光栅化捕获 |
| `Plugins/SurfaceCache/Private/BuddyAtlasAllocator.h` | 308 | 槽位/驻留/LRU |
| `Plugins/SurfaceCache/Private/SurfaceCacheModule.cpp` | 1640 | 模块生命周期 + Relight compute + 天空 cube/L2 SH |
| `Plugins/SurfaceCache/CMakeLists.txt` | — | 依赖红线 |

**UE 5.6 审计文件（30 个）**

```text
Engine/Shaders/Private/Lumen/LumenCardCommon.ush
Engine/Shaders/Private/Lumen/LumenCardTile.ush
Engine/Shaders/Private/Lumen/LumenCardBasePass.ush
Engine/Shaders/Private/Lumen/LumenRadianceCacheCommon.ush
Engine/Shaders/Private/Lumen/LumenRadianceCacheInterpolation.ush
Engine/Shaders/Private/Lumen/LumenSceneDirectLighting.ush
Engine/Shaders/Private/Lumen/LumenSceneLighting.ush
Engine/Shaders/Private/OctahedralCommon.ush
Engine/Shaders/Private/SHCommon.ush
Engine/Shaders/Private/GPUFeedbackCompaction.usf
Engine/Source/Runtime/Engine/Public/MeshCardRepresentation.h
Engine/Source/Runtime/Engine/Public/MeshCardBuild.h
Engine/Source/Runtime/Engine/Private/MeshCardRepresentation.cpp
Engine/Source/Developer/MeshUtilities/Private/MeshCardRepresentationUtilities.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/Lumen.h
Engine/Source/Runtime/Renderer/Private/Lumen/Lumen.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneData.h
Engine/Source/Runtime/Renderer/Private/Lumen/LumenSurfaceCache.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenSurfaceCacheFeedback.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenSurfaceCacheFeedback.h
Engine/Source/Runtime/Renderer/Private/Lumen/LumenMeshCards.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneRendering.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneCardCapture.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneDirectLighting.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadianceCache.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadianceCache.h
Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadianceCacheInterpolation.h
Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadianceCacheInternal.h
Engine/Source/Runtime/Renderer/Private/Lumen/LumenScreenProbeGather.cpp
Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadiosity.cpp
```

**实现画像（五段管线，无回路）**

```text
[CPU] BuildMeshCards        6 方向 × 1 卡，分辨率 = sqrt(area)*64        MeshCardBuilder.h:141-301
      ↓ (每方向 FacingArea > MinFacingArea 才保留)
[CPU] CaptureCardGBuffer    软件光栅化：常量 albedo / 面法线 / 重心插值深度  MeshCardBuilder.h:308-457
      ↓ UploadCardGBuffer   staging 环(4 槽) → CopyBufferToTexture       SurfaceCacheModule.cpp:1054-1176
[GPU] 4 张图集               Albedo RGBA8 / Normal RGBA8 / Depth R8 / Radiance RGBA16F  :567-610
      ↓
[GPU] SurfaceCache.Relight   时间切片窗口(默认 8 卡/帧) + EMA             :72-124, 1200-1313
      ↓
[消费] KSurfaceCacheGlsl     normal^4 六面混合 + 深度门 + O(N) 全表循环    ISurfaceCache.h:1396-1481
```

1. **六面卡**：方向枚举固定 6 个（`ISurfaceCache.h:54-65`），每方向最多 1 张；分辨率只由 `sqrt(ProjectedArea)*64` 决定（`MeshCardBuilder.h:56-77`），注册后不变；`MaxCards=64`（`ISurfaceCache.h:83`）、`MaxCardResolution=128`（`:71`）、`MinResolution=16`（`:68`）。
2. **静态 G-Buffer 为 CPU 软件光栅化**：albedo 是物体常量 `BaseColor`（`MeshCardBuilder.h:333-334`），normal 是三角形平面法线（`:410-412`，深度却做了重心插值 `:433`），无材质求值/alpha mask/opacity/emissive；G-Buffer 只有 Albedo/Normal/Depth 三张，Normal.a 兼作 coverage（`ISurfaceCache.h:1220-1248`）。
3. **Radiance 单 compute pass**：`Direct=SunColor*NdotL`、`Ambient=SkyAmbient*(0.5+0.5*N.y)`、`Target=Albedo*(Direct+Ambient)*(1+BounceFactor)`（`SurfaceCacheModule.cpp:110-122`；`BounceFactor` 在 `ISurfaceCache.h:1161`，默认 0.15）；无任何阴影测试；`BounceFactor` 是纯增益标量，不是多次弹射。
4. **光照在物体局部空间求值**：GPU 记录只有局部量，无 `LocalToWorld` 也无镜像位（`ISurfaceCache.h:1101-1115, 1118-1150`）；中继 shader 用图集局部法线 `N` 与全局 `uSunDirection` 点积，并用 `N.y`（物体局部 +v 轴）驱动半球天空项（`SurfaceCacheModule.cpp:110-116`）；全 pass 只有一个 80 B 全局 UBO（`:1251-1260`），per-object 矩阵无处安放。
5. **驻留是单级 buddy 四叉树**：分配/释放/驱逐全 O(N) 线性扫描（`BuddyAtlasAllocator.h:72-148, 264-302`）；图集 ≤ 4096；`RegisterObject` 一次性 `Acquire` 后永不再评估（`SurfaceCacheModule.cpp:929-1024`）。
6. **staging 环仅 4 槽而单次可传 64 卡**：`KSurfaceCacheStagingSlots=4`（`SurfaceCacheModule.cpp:48-56`，注释自认"a second upload that reused the same buffer would overwrite the first one payload before it was ever copied"）；`StagingSlot=StagingCursor%size` 逐卡递增（`:1095-1097`）；`UploadObjectGBuffers` 对 `GBuffers.size()`（最大 64）全量循环（`:1178-1194`）。
7. **八面体探针 + Chebyshev 深度权重整套 DDGI 基础设施无调用点**：`ISurfaceCache.h:715-914` 的 `FProbeAtlasDesc/OctFillProbeBorder` 与 `:1446-1452` 的 `SurfaceCacheCardChebyshevWeight` 全仓库仅定义、无调用（grep 仅命中头文件本身），是死代码。

**关键量化事实**

| 指标 | 数值 | 证据 |
|---|---|---|
| 卡记录 | 96 B，全表 64 卡 = 6 KB SSBO | `ISurfaceCache.h:83, 1101-1115` |
| 采样成本 | 每着色点最多 64 次 96 B 读取 ≈ 6 KB 带宽 | `ISurfaceCache.h:1456-1480` |
| Relight 派发 | `Groups=ceil(128/8)=16`，16 纹素卡也跑 128×128 线程（浪费 64×） | `SurfaceCacheModule.cpp:1262-1264` |
| 上传环 | 4 槽 vs 单次最多 64 卡 | `:48-56, 1178-1194` |
| 图集 | 4 张共享 UV，无 guard border、无 mip | `ISurfaceCache.h:16-18, 1429-1438` |

### 3.2.2 与 UE 5.6 的差距清单（13 项）

| ID | 级别 | 差距 | Maho 证据 | UE 5.6 源码证据 | 影响 | 加固方案 |
|---|---|---|---|---|---|---|
| SC-01 | **P0-Critical** | GPU 卡记录只存局部 OBB，无世界变换；直接光/天空半球项在物体局部空间求值 | `ISurfaceCache.h:1101-1115` 六行记录全为局部量，无 `LocalToWorld`/镜像位；`:1118-1150` 只拷贝 `LocalCenter/LocalExtent/AxisX/Y/Z`；`SurfaceCacheModule.cpp:110-116` 用局部法线 `N` 与全局 `uSunDirection` 点积、`N.y` 驱动天空项；`:1251-1260` 只有一个 80 B 全局 UBO | `LumenCardCommon.ush:7-35` `FLumenCardData` 同时含 `WorldToLocalRotation/Origin/LocalExtent` 与 `MeshCardsToLocalRotation/Origin/Extent`；`:313-318` `GetCardWorldPosition=mul(WorldToLocalRotation,LocalPos)+Origin` 后才参与光照；`LumenMeshCards.cpp:1209-1214` `SetTransform` 用 `FLumenCardOBBd(LocalOBB).Transform(LocalToWorld,&bAxisXFlipped)` 推到世界并记镜像 | 机制级错误：绕 Z 旋转 90° 后，世界朝 +X 的面仍按局部 +Y 取光，直接光与天空环境都错；物体旋转即需重烘全部 radiance，缓存语义被破坏 | 记录扩到 112 B：加一行 `WorldToLocal` 3×3 或 16 位量化四元数 + origin，补 `bAxisXFlipped`；中继 shader 先算 `WorldN=normalize(mul((float3x3)WorldToLocal,N_local))`，Direct/Ambient 全用世界法线与世界 Y；加 8 组旋转 CPU oracle 断言。验收：旋转后各面 radiance 与未旋转等价，容差 ≤ 1e-3 |
| SC-02 | **P1-High** | 无页面表/无反馈/无距离 LOD：卡片分辨率注册即固定，无 mip、无按需驻留 | `ISurfaceCache.h:83,71,68` 三个上限；`MeshCardBuilder.h:56-77` 分辨率只由 `sqrt(ProjectedArea)*64` 决定；`SurfaceCacheModule.cpp:929-1024` 注册后永不再评估；`BuddyAtlasAllocator.h:72-148` 只有单级方块分配、`:264-302` 驱逐是全局最旧 | `Lumen.h:38-47` `PhysicalPageSize=128/VirtualPageSize=127/MinResLevel=3/MaxResLevel=11/CardTileSize=8`；`LumenSceneData.h:220-245` 每卡 9 级 `FLumenSurfaceMipMap`、`:427-468` 页表项含 `PhysicalAtlasRect`/采样页/子分配；`LumenSceneRendering.cpp:723-782` 按距离算 ResLevel 与重分配惩罚、`:1546-1601` 按距离桶截断预算 | 近距离物体表面仍 128 上限、远处物体仍占同一份显存，显存效率与画质同时次优；无页粒度就无法做屏幕/反射反馈驱动的按需高清 | 三步：① 每卡 3–4 级 mip（16..128）+ LRU 页池，把 `FBinaryBuddyAtlas` 换成 128×128 物理页 + 127 可用纹素的 bin 子分配；② 加距离→ResLevel 公式与每帧捕获预算；③ 加 GPU 反馈。验收：64 卡场景显存下降 ≥30% 且近处不糊；连续 300 帧 ResLevel 变更次数低于阈值 |
| SC-03 | **P1-High** | 采样端遍历全表并逐卡过滤 `ObjectId`，每样本 O(N)；无 per-object 卡片索引 | `ISurfaceCache.h:1456-1480` `SurfaceCacheBlendRadiance` 对 `Index<CardCount` 全表循环，每卡 load 96 B 后依次判 `Valid/Uploaded/ObjectId/权重/深度门`；`:1411` SSBO 以 `binding=12` 全局可见，无 per-instance 索引表 | `LumenCardCommon.ush:199-248` `FLumenMeshCardsData` 携带 `NumCards/CardOffset/CardLookup[6]`；`:344-348` `GetMeshCardsIndexFromSceneInstanceIndex` 提供实例→MeshCards 间接层；页表再做 logical page→physical rect 一次间接 | 64 卡满表时每着色点 64 次 96 B 采样（6 KB）而不是 6 次；片元/探针级采样成本放大 10 倍以上，直接吃掉机制收益 | SSBO 增 `FLumenMeshCardsData` 等价结构 `{ObjectId, NumCards, CardOffset, CardLookup[6], bAxisXFlipped}`（24–32 B/对象）；snippet 读 lookup 后只循环 6 次，`ObjectId` 判等改一次索引查找。验收：CPU golden test 新旧路径逐像素一致；shader 侧记录读取计数从 64 降到 6 |
| SC-04 | **P1-High** | staging 环只有 4 槽，而单次可上传 64 张卡，同一 command list 内自我覆盖 | `SurfaceCacheModule.cpp:48-56` `KSurfaceCacheStagingSlots=4` 且注释自认覆盖风险；`:1095-1097` `StagingSlot=StagingCursor%size` 逐卡递增；`:1178-1194` `UploadObjectGBuffers` 对 `GBuffers.size()`（最大 `MaxCards=64`）全量循环 | `LumenSurfaceCache.cpp:270-288` 用 RDG `UploadData` 一次性把所有卡片矩形打包上传（长度=`CardPagesToRender.Num()`），RDG 管生命周期与屏障；`LumenSurfaceCacheFeedback.cpp:143-147` 明确"It is NOT safe to EnqueueCopy on a buffer that already has a pending copy"，用 pending 计数 + `IsReady` 轮询而非覆盖 | 任何 >4 卡对象一次上传后，前 4 张卡的 albedo/normal/depth 会被后续 payload 覆盖再被 GPU 拷贝，产生静默画面错误（只在 GPU 时序暴露） | 4 槽改为按配额：`slots=max(FramesInFlight, 该 command list 本帧计划上传卡数上界)`；或改一次性大 staging（所有卡连续排布，一次 memcpy 后每层一次 `CopyBufferToTexture`）；加断言 `StagingCursor 增量 > slots` 时报错；加 64 卡上传逐纹素下载比对验收 |
| SC-05 | **P1-High** | `RegisterObject` 回滚不清 GPU 卡记录：槽位泄漏 + 悬垂 Valid 记录 | `SurfaceCacheModule.cpp:970-1014` 每卡写 `CardRecords[Slot]=MakeSurfaceCacheCardGpu(...)` 并置 `bCardRecordsDirty`；`:977-988` 任一卡 `Acquire` 失败即 `Allocator.ReleaseObject` + `return false`，但从未清零已写记录；`:1017` `UploadCardRecords` 虽被跳过，`bCardRecordsDirty` 仍为 true，下一次成功注册/`RelightCards`（`:1278-1281`）会把脏记录上传 | `LumenSceneRendering.cpp:831-866` `RecaptureCardPage` 失败只返回 false，不产生部分状态（空间不足整体放弃）；`LumenSceneData.h:312-322` 用显式 `DroppedResLevels` 统计降级；`LumenMeshCards.cpp:1322-1325` 记录 `DesiredLockedResLevel` 与实际差值，不留悬垂条目 | 一次失败注册永久占用一个 SSBO 槽（上限 64），并留下指向已释放图集区域的 Valid 记录，被后续 Relight 预算与 LRU 统计反复处理，表现为显存/槽位缓慢泄漏与统计失真 | 单卡写入改"先全量规划（对所有卡 `IsSpaceAvailable`/预留）再提交"；失败路径必须对本次已写槽位清零并置 dirty。加不变量：`Objects` 中每个 `ObjectId` 的卡片数 == Allocator 中该 `ObjectId` 的 live slot 数，`RegisterObject` 返回 false 时计数必须为 0 |
| SC-06 | **P1-High** | 捕获无材质求值：albedo 为常量、normal 为面法线、无 sqrt 预编码、缺 opacity/emissive 层 | `MeshCardBuilder.h:333-334` `AlbedoBytes` 由 `Desc.BaseColor` 一次量化；`:410-412` `NormalBytes` 用三角形法线（未插值，深度却做了重心插值 `:433`）；`ISurfaceCache.h:1220-1248` G-Buffer 只有 Albedo/Normal/Depth，`Normal.a` 兼作 coverage；`:1160` 每对象一个 `BaseColor` | `LumenCardBasePass.ush:148-152` Target0=`float4(sqrt(DiffuseColor),Opacity)`、Target1=`CardSpaceNormal.xy*0.5+0.5` 且 `w=bValid`、Target2=`Emissive*PreExposure`；`LumenSurfaceCache.cpp:67-81` 五层（Albedo RGBA8/BC7、Normal RG8/BC5、Opacity G8、Depth G16、Emissive R11G11B10/BC6H）；`LumenSceneCardCapture.cpp:510-555` 走真实材质着色器与 G-Buffer 渲染目标 | 贴图细节完全丢失（整张贴图退化为一个常数颜色），曲面被照成多面体，遮罩（叶子/栅栏）塌成实心；无法表达自发光，间接光能量系统性偏低 | 近期：CPU 光栅化改为插值顶点法线并归一化；albedo 改 sqrt 预编码 + 采样端平方还原；Normal 存 2 通道 + bValid；Depth 升 R16_UNorm；新增 Opacity 层。中期：若有材质/纹理，改 GPU 光栅化捕获到 capture atlas，再由 copy/compress pass 写入页图集（参考 `LumenSurfaceCache.cpp:251-330` 三条压缩路径）。验收：同一贴图资产的卡采样与直接着色差异 < 5% |
| SC-07 | **P1-High** | 直接光无阴影测试，间接光用标量 `BounceFactor` 假冒多次弹射，无 tile 级光源裁剪 | `SurfaceCacheModule.cpp:110-122` 中继 shader 只有 `NdotL` 与半球天空项，无遮蔽查询；`:116` `(1.0+uLight.uParams.x)` 即 `ISurfaceCache.h:1161` 的 `BounceFactor`，纯增益；`:1262-1264` dispatch 覆盖整卡，无逐 tile 光源列表 | `LumenSceneDirectLighting.ush:101-155` 每 tile 每 texel 的 shadow mask ray（7 bit 因子 + 1 bit complete）与 `InterlockedOr/And` 累积；`LumenSceneDirectLighting.cpp:35-37` `MaxLightsPerTile`（4/8/16/32）、`:318-346` `CardTileAllocator` + `DispatchIndirectArgs` 的 GPU 驱动裁剪；`LumenSceneLighting.ush:26-35` 卡片阴影斜率偏置；`LumenRadiosity.cpp:29-93` 间接光用表面缓存纹素空间探针（`ProbeSpacing=4`、`HemisphereProbeResolution=4`、平面权重、探针遮蔽、`MaxRayIntensity=40`、时间累积上限 4 帧） | 室内卡片朝太阳即全亮、无门框阴影；`BounceFactor` 对所有颜色同倍放大，导致暗部偏色与能量不守恒，接触处无间接光渗色 | 阶段一：接 shadow map（或 Maho 现有 RSMD/SDF）做逐 texel 软阴影，写入 radiance 前乘 shadow；`BounceFactor` 改为"用上帧 radiance 图集做一次半球采样"，先做 1 次弹射（单 pass，5–9 tap 低估）。阶段二：8×8 card tile + 每 tile 光源上限（4/8/16/32）+ indirect dispatch，空 tile 跳过。验收：门框/墙角无漏光；太阳旋转 90° 时 5 帧内收敛无鬼影 |
| SC-08 | **P2-Medium** | 深度只有 R8 且空纹素哨兵为 0，八面体探针/Chebyshev 整套 DDGI 是死代码 | `SurfaceCacheModule.cpp:586-598` Depth 用 `R8_UNorm`；`MeshCardBuilder.h:322-340` 未覆盖纹素 depth 初值 0（即最内侧）；`ISurfaceCache.h:1441-1444` 门限 `abs(LocalDepth-Stored)<Tolerance` 因而无法拒绝空纹素；`:1446-1452` `SurfaceCacheCardChebyshevWeight`、`:715-914` 八面体探针/`FProbeAtlasDesc`/`OctFillProbeBorder` 全仓库仅定义无调用 | `LumenSurfaceCache.cpp:71` Depth 为 `PF_G16` 且 `ClearValue=1.0`（以 1 表示"无表面"）；`LumenCardCommon.ush:119-125` 每页带 `LastDirect/IndirectLightingUpdateFrameIndex` 与两个 `TemporalIndex`；`LumenRadianceCacheInterpolation.ush:221-269` 探针深度图集参与采样、`:277-347` 球视差 + 深度校正 | 空纹素被深度门当作"最内侧表面"接受，给该卡记权重却贡献 0 亮度（暗边/暗角）；8 bit 深度步长 0.39%，0.02 容差只剩 5 级余量，斜面易误判；探针死代码让后续维护者误判能力边界 | ① Depth 升 `R16_UNorm`，哨兵改 1.0（远）并把门限比较方向与 UE 对齐；② 空纹素捕获时同时清 coverage，采样端先判 coverage 再判门限；③ 要么把探针基础设施接线，要么删除并登记为未实现能力；④ 深度门改两侧门或引入二阶矩做 Chebyshev。验收：空纹素不再产生权重；斜面深度门误判率下降一个量级 |
| SC-09 | **P2-Medium** | atlas 内相邻卡片无 guard border，且采样必须用 nearest + 纹素中心地址，无法使用双线性/mip | `ISurfaceCache.h:1429-1438` `SurfaceCacheCardAtlasUv` 用 `floor(Local*Edge)+rect.xy+0.5` 精确落纹素中心（注释明确"can never bleed into its atlas neighbour"）；`SurfaceCacheModule.cpp:1256-1258` 三个 sampler 全 `NearestClamp`；`:552-565` 图集是裸 2D 图，无边界留白、无 mip 链 | `Lumen.h:38-39` `VirtualPageSize=PhysicalPageSize-1` 并注明 0.5 texel border；`OctahedralCommon.ush:49-74` `OctahedralMapWrapBorder` 用镜像折返实现跨缝双线性；`LumenRadianceCacheInterpolation.ush:386-387` 由锥角推 mip=`clamp(log2(sqrt(1-cos)*Res),0,MaxMip)` | 没有双线性就无法做任何锥滤波/预滤波采样，低分辨率卡在近处呈块状、radiance cache 式粗糙度相关模糊无法实现；一旦改用 Linear 就会跨卡渗色（当前 nearest 是硬规避，代价是质量） | buddy 分配时每卡矩形加 1 纹素留白（等价 UE 的 127/128 规则，或分配 `Size+2` 并把内容写进内圈），并生成 mip 链（捕获后一次下采样 pass）；采样端改 `LinearClamp` + 由锥角/距离选 mip。留白使有效利用率降到 `(n/(n+2))^2`，需在统计中如实上报。验收：双线性采样下页缝 PSNR > 45 dB；锥滤波 mip 选择随粗糙度单调 |
| SC-10 | **P2-Medium** | 时间累积只有单 EMA，无历史校验/无二阶矩/无每页帧预算；GPU 反馈与异步回读完全缺失 | `SurfaceCacheModule.cpp:118-122` 同纹素读改写 `mix(Previous,Target,clamp(Hysteresis))`，无历史有效位、无 rejection；`ISurfaceCache.h:1162` 默认 `TemporalHysteresis=1.0` 即直接 snap；`:1200-1220/1308` 的"时间切片"只是 CPU 侧 round-robin 游标（`MaxRelightCardsPerFrame=8`） | `LumenCardCommon.ush:122-125` `IndirectLightingTemporalIndex` 必须连续（注释 needs to be consecutive）；`LumenSceneDirectLighting.cpp:231-248` 额外分配 `DiffuseLightingAndSecondMomentHistory` 与 `NumFramesAccumulatedHistory`；`LumenSurfaceCacheFeedback.cpp:314-324` 反馈元素打包（CardIndex 24b/ResLevel 8b/PageCoord 8b+8b/HitCount 16b）、`:326-380` 命中阈值与优先级、`:138-299` GPU 哈希去重 + 4 深度回读环；`GPUFeedbackCompaction.usf:72-180` | 太阳转动时无历史拒绝会拖影（或 hysteresis=1 时噪点直接进最终图）；没有 GPU 反馈就无法知道哪些页真正被看到，只能均匀刷新，预算（8 卡/帧）与屏幕重要性无关 | ① radiance 图集旁加 2 张辅助图：`NumFramesAccumulated(R8)` 与 `SecondMoment(RG16F)`，累积上限 8–16 帧；② 捕获/重分配时把累积清零并把 `IndirectTemporalIndex` 归零（对齐 UE 连续性要求）；③ 反馈：消费者 pass 按 16×16 tile 写 `(CardIndex, ResLevel, PageCoord, HitCount)`，GPU 侧 MurmurMix + 线性探测去重（移植 `GPUFeedbackCompaction.usf:72-180`），4 深回读环；④ 用 HitCount 驱动 `MaxRelightCardsPerFrame` 排序，替代 round-robin。验收：太阳旋转 90° 5 帧内收敛无鬼影；反馈命中率与预算可打印 |
| SC-11 | **P2-Medium** | 卡片集只有 6 张轴对齐单卡；无 surfel 聚类、无覆盖率/密度阈值、无可见性加权、无多卡同向 | `ISurfaceCache.h:54-65` 方向枚举固定 6 个；`MeshCardBuilder.h:201-301` 每方向最多 `push_back` 一张，`:250-253` 只按 `FacingArea>MinFacingArea` 丢弃，`:257-259` AABB 回退时 `FacingArea` 用三边和（非面积）；无两面几何处理（双面材质背面三角形被 `:237/:368` 的 `Ndot` 门全部丢掉） | `MeshCardRepresentationUtilities.cpp:578-666` 聚类参数（`VoxelSize=max(10,size/MaxVoxels)`、`MaxVoxels=64`、`TargetSurfels=10000`、`MinClusterCoverage=15`、`MinOuterClusterCoverage=min(15,0.5*AverageFaceArea)`、`MinDensityPerCluster=0.2/3`）；`:787-802/896-918` 逐 NearPlane 迭代可产出同向多卡；`:258-339` surfel 可见性与 `bInsideGeometry` 剔除；`:925-974` 由簇包围盒生成任意 OBB 并夹到网格包围盒（`MarginZ=10`） | L 形/凹形物体一张卡会跨过凹口把两个面拍平（经典 Lumen 卡片漏光）；双面几何（植被/旗帜）得不到卡片；同向多卡能力缺失导致深度跨度大的物体深度精度被摊薄 | 不引入 Embree 的降级版：三角形重心+面积做 surfel 采样（每三角形按面积比 1–N 点），按 6 方向体素桶化，桶内用 `Ndot` 阈值 0.25 与覆盖率 0.2 生成候选，再近平面扫描把同向候选切成多张卡；双面物体走 AABB 回退（UE 的 `bMostlyTwoSides` 分支）。先只对静态大件启用，用像素差回归评估漏光。验收：L 形资产卡片不跨凹口；双面植被卡覆盖率为 0 |
| SC-12 | **P2-Medium** | 数值与边界防御缺口：无非均匀缩放正交化、无 NaN 校验、常量不一致、dispatch 浪费 | `MeshCardBuilder.h:24-32` `KCardMinHalfExtent=1e-3` 与 `KCardThicknessFraction=1e-3` 混用；`ISurfaceCache.h:1128-1136` 用 `max(...,1e-5)`、`:1422` 用 `max(...,1e-6)`；全链路无 `ContainsNaN/IsFinite`（输入 span 只校验索引越界 `MeshCardBuilder.h:157-163`）；`SurfaceCacheModule.cpp:1262-1264` `Groups=ceil(128/8)=16` 固定，16 纹素卡也派 128×128 线程 | `MeshCardRepresentation.h:114-141` OBB `Transform`：归一化 Y/Z、`X=Cross(Z,Y)`、`CreateOrthonormalBasis`、记 `bAxisXFlipped`、`Extent.Z=max(..,1.0f)`；`:150-153` `ContainsNaN`；`LumenCardBasePass.ush:142-146` `all(IsFinite(WorldNormal))` 才归一化；`MeshCardRepresentationUtilities.cpp:1041-1044` 包围盒 `Extent+1` 且 `max(1.0)`；`:452-455` 用 `nextafter` 防 `tnear>tfar` 死循环 | 非均匀缩放物体卡片失去正交性（法线不垂直卡面），深度与 UV 同时畸变；坏网格 NaN 污染整张图集并在时间累积里永久残留；小卡片空派发让时间切片预算名不副实 | ① 移植 `TLumenCardOBB::Transform` 的正交化 + `bAxisXFlipped`（非均匀缩放必做）；② 建统一数值常量表（`KDepthEpsilon/KAxisEpsilon` 等）替换散落 1e-3/1e-5/1e-6；③ 卡片构建入口加 `ContainsNaN` 拒绝 + 包围盒 `Extent+1/max(1)` 规则；④ dispatch 改按 `Card.AtlasRect.z/8` 间接派发（或按窗口内最大 Edge 分组），统计上报无效 invocation。验收：非均匀缩放（1,4,1）下卡法线与卡面点积 > 0.999 |
| SC-13 | **P3-Low** | 天空 cube 无 mip 且 SH 结果无人消费 | `SurfaceCacheModule.cpp:1445-1453` `SkyCube MipLevels=1`；`:1620-1629` 只把 9 系数存进 `SkySh` 并 `++Stats.SkyBakes`；`GetSkySh()`（`ISurfaceCache.h:1368`）在插件内部无调用者，中继 shader 也不读 SH，用的是 `SkyAmbientColor` 常量 | `SHCommon.ush:291-336` `CalcDiffuseTransferSH3` 与 `EvaluateSHIrradiance(CosThetaAO)` 提供带锥角遮蔽的辐照度求值；`:203-210` `GetMaximumDirection` 从 2 阶 SH 提取主光方向；`LumenRadianceCacheInterpolation.ush:358-370` 天空可见性回填 | 天空只能作为常量环境色进入间接光，太阳/天空的角向分布与遮挡全部丢失；已实现的 SH 数学无收益 | 生成 cube mip（6–8 级）并按粗糙度采样；把 `EvaluateSkyShIrradiance` 接进中继 shader 作为环境项（替代常量 `SkyAmbientColor`），支持 `CosThetaAO` 让卡片法线与遮蔽一起作用；SH 张量同时提供 `GetMaximumDirection` 供方向性环境光使用。验收：同一场景开启 SH 后暗部能量上升且无方向性偏色 |

### 3.2.3 可复用 UE 5.6 数学/算法移植清单（19 项）

| 编号 | 算法 | UE 路径:行号 | 符号 | 复用级别 | 关键公式 / trick | 剥离 UE 耦合的落地方式 |
|---|---|---|---|---|---|---|
| SC-R01 | 任意朝向卡 OBB 的非均匀缩放正交化与镜像检测 | `Engine/Source/Runtime/Engine/Public/MeshCardRepresentation.h:114-141` | `TLumenCardOBB<T>::Transform(LocalToWorld, bool* bAxisXFlipped)`、`CreateOrthonormalBasis`、`Extent.Z=max(Extent.Z,1.0f)` | **direct-port** | `AxisY=ScaledY/norm(ScaledY)`；`AxisZ=ScaledZ/norm(ScaledZ)`；`AxisX=Cross(AxisZ,AxisY)` 后再 `CreateOrthonormalBasis` 强制右手正交；`bAxisXFlipped=dot(ScaledX,AxisX)<0`；`Extent=Extent*(abs(X),abs(Y),abs(Z))` 且 `Extent.Z>=1` | Maho 只有轴对齐 6 面卡、完全无缩放/镜像处理；这是支持 OBB 卡或带非均匀缩放实例的唯一正确入口 |
| SC-R02 | surfel 每方向体素化 + 分层射线 + `MinRayZ` 遮挡序 | `Engine/Source/Developer/MeshUtilities/Private/MeshCardRepresentationUtilities.cpp:344-576` | `GenerateSurfelsForDirection`、`FSurfel{Coord,MinRayZ,Coverage,WeightedCoverage}`、`SkipPrimId`、`NearPlaneOffset` | **reference-only** | `Jitter.X=(i+0.5)/N`；`Jitter.Y=ReverseBits(i)/2^32`（van der Corput）；`NearPlaneOffset=2*VoxelSize`；`HitCoordZ=clamp((tfar-NearPlaneOffset)/VoxelSize,0,Nz-1)`；`Coverage=span/N` | 给出"每格 32 条分层抖动射线、取连续同 `MinRayZ` 区段生成一个 surfel"的可实现配方，是 Maho 从 AABB 回退升级到真实卡片划分的最短路径 |
| SC-R03 | surfel 可见性 + 内部几何剔除 | `Engine/Source/Developer/MeshUtilities/Private/MeshCardRepresentationUtilities.cpp:258-339` | `ComputeSurfelVisibility`、`SurfaceRayBias=0.1`、`bInsideGeometry` | **adapt-interface** | `bInsideGeometry=(NumHits>0.8N)&&(NumBackFaceHits>0.2N)`；`Visibility=Weights/N`；`WeightedCoverage=Coverage*(Visibility+1)`；起点沿射线偏移 0.1 防自交 | 用 32 条半球射线判断 surfel 是否在物体内部，直接决定卡片是否值得生成，是漏光与无效卡的主要过滤器 |
| SC-R04 | 聚类参数化：体素尺寸/覆盖率/密度三重阈值 | `Engine/Source/Developer/MeshUtilities/Private/MeshCardRepresentationUtilities.cpp:578-666` | `InitClusteringParams`、`FClusteringParams`、`TargetVoxelSize=10`、`MaxVoxels=64`、`MinClusterCoverage=15`、`MinOuterClusterCoverage`、`MinDensityPerCluster` | **direct-port** | `VoxelSize=max(10,MaxBounds/MaxSizeInVoxels)`；`MaxSizeInVoxels=clamp(MaxBounds/10+0.5,1,MaxVoxels)`；`AverageFaceArea=2*(XY+XZ+YZ)/6`；`MinDensityPerCluster=MinDensity/3=0.0667`；`MinOuterClusterCoverage=min(15,0.5*AverageFaceArea)` | 把"卡片划分"从手调常数变成可推导量；Maho 的 64 纹素/米 + AABB 回退可直接换成这套 |
| SC-R05 | 物理页 128×128 + 可用 127 纹素（0.5 边界） | `Engine/Source/Runtime/Renderer/Private/Lumen/Lumen.h:38-47` | `PhysicalPageSize=128`、`VirtualPageSize=127`、`MinResLevel=3`、`MaxResLevel=11`、`SubAllocationResLevel=7`、`CardTileSize=8` | **direct-port** | `VirtualPageSize=PhysicalPageSize-1`（每边 0.5 纹素留白）；`2^SubAllocationResLevel=128`=页边长 | 一行常量解决 Maho 现在只能靠 nearest 规避的跨卡渗色，是启用双线性/mip 的前提 |
| SC-R06 | 宽高比 → X/Y 分级偏置与 mip 阶梯 | `Engine/Source/Runtime/Renderer/Private/Lumen/LumenMeshCards.cpp:1235-1287` | `FLumenCard::ResLevelToResLevelXYBias`、`GetMipMapDesc`、`CardAspect` | **direct-port** | `CardAspect=ExtentX/ExtentY`；`Bias.Y=FloorLog2(Round(CardAspect))` 或 `Bias.X=FloorLog2(Round(1/Aspect))`；`ResLevelX=clamp(ResLevel-Bias.X,Min,Max)`；超过页尺寸时 `ResLevel>=7` 且 `SizeInPages=1<<(ResLevel-7)` | Maho 强制 `ResolutionX==ResolutionY==Resolution`（`MeshCardBuilder.h:296-297`），长条物体浪费一半纹素；这段给出非正方形卡的逐轴分级与页对齐规则 |
| SC-R07 | 距离→分辨率 + 重分配惩罚（滞后） | `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSceneRendering.cpp:723-782` | `FLumenSurfaceCacheUpdateMeshCardsTask::AnyThreadTask`、`MaxProjectedSize`、`MaxSnappedRes`、`DesiredLockedResLevel` | **direct-port** | `d=max(dist,100)`；`MaxProjectedSize=min(TexelDensity*MaxExtent*ResolutionScale/d, MaxTexelDensity*MaxExtent)`；`MaxSnappedRes=RoundUpPow2(min(trunc(.),CardMaxRes))`；`ResLevel=FloorLog2(max(MaxSnappedRes,MinCardRes))`；重分配优先级 `d += (1-clamp((abs(dRes)+1)/3,0,1))*2500` | Maho 完全按物体局部面积定分辨率，与屏幕/相机无关；这段把分辨率变成距离函数并自带防抖，可直接替换 `SelectCardResolution` |
| SC-R08 | 距离桶（指数分桶）与按桶截断预算 | `Engine/Source/Runtime/Renderer/Private/Lumen/Lumen.cpp:249-254`；`LumenSceneRendering.cpp:1546-1601` | `Lumen::GetMeshCardDistanceBin`、`NumDistanceBuckets=16`、`RequestHistogram`、`LastBucketRequestCount` | **direct-port** | `Bin=min(FloorLog2(max(1,(int)(d-1000))),15)`；先累加桶直方图找到可覆盖预算的最后一个桶，再按桶号 `<=LastBucket` 过滤请求，末桶按余量部分接收 | Maho 的时间切片是无差别 round-robin（`MaxRelightCardsPerFrame=8`），远处卡会抢走近处预算；这是最省事的工业级替代 |
| SC-R09 | 反馈元素位打包 + 命中阈值 + 优先级偏置 | `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSurfaceCacheFeedback.cpp:301-380` | `UpdateSurfaceCacheFeedback`、`FSurfaceCacheRequest`、`GLumenSurfaceCacheFeedbackFeedbackMinPageHits=16`、`GetMeshCardDistanceBin` | **direct-port** | `PackedA=CardIndex(b0..23)\|DesiredResLevel(b24..31)`；`PackedB=PageX(b0..7)\|PageY(b8..15)\|HitCount(b16..31)`；仅 `HitCount>16` 才请求；`Distance += 2500+2500*(1-HitCount/FeedbackBufferSize)` 使按需页优先级低于常驻低清页 | Maho 没有任何"谁被看到"的信息；这两 uint 的记录格式 + 优先级公式可原样搬进 Maho 的 SSBO/回读结构 |
| SC-R10 | GPU 端反馈去重：MurmurMix + 线性探测 + 原子抢占 | `Engine/Shaders/Private/GPUFeedbackCompaction.usf:69-180`；调用方 `LumenSurfaceCacheFeedback.cpp:198-257` | `GetHashKey(uint2)=MurmurAdd(MurmurMix(x),y)`、`HashTableAdd`、`InterlockedCompareExchange`、`MaxLinearProbingSteps=32`、`HashTableIndexWrapMask` | **adapt-interface** | `Index=(Key+Step)&Mask`；`CAS(0->Key)` 成功即首次插入，失败且 `PrevKey!=Key` 继续探测；每键再用 `atomicAdd` 累计命中数；表大小=2×目标容量 | 把"每像素点击→每页一次请求"压缩到可回读规模的关键一步；Vulkan 侧用 `atomicCompSwap` 一一对应 |
| SC-R11 | card tile 8×8 与位域打包（卡页 24b / 坐标 4b+4b） | `Engine/Shaders/Private/Lumen/LumenCardTile.ush:11-92` | `CARD_TILE_SIZE=8`、`PackCardTileData/UnpackCardTileData`、`PackLightTileForCompactionPass`、`BitFieldExtractU32` | **direct-port** | `Packed=CardPageIndex&0xFFFFFF \| (TileX&0xF)<<24 \| (TileY&0xF)<<28`；灯光 tile 用 `BitFieldExtractU32(x,28,0)/(x,3,28)/(x,1,31)` | Maho relight 是逐纹素平铺派发、无 tile 概念；tile 化是引入光源裁剪、tile 级预算与间接派发的最小改动点 |
| SC-R12 | 阴影掩码位打包（每 texel 7 bit 因子 + 1 bit 完成）与原子累积 | `Engine/Shaders/Private/Lumen/LumenSceneDirectLighting.ush:43-155` | `SHADOW_MASK_RAY_BITS`、`SHADOW_FACTOR_BITS_MASK`、`ReadShadowMaskRay/WriteShadowMaskRay`、`InterlockedOr/InterlockedAnd`、`GetMaskFromColoredShadowFactor` | **direct-port** | `BitOffset=8*(x+y*8)`；`dword=base+BitOffset/32`；写 `InterlockedOr(dword, Mask<<(BitOffset%32))`，按需先 `InterlockedAnd` 清位；彩色光 5:5:5 打包 15 bit + 1 bit complete | Maho 完全没有阴影；这段给出在 8×8 tile 上以 8 bit/texel 累积多条软阴影射线且避免 per-texel RMW 竞争的成熟做法 |
| SC-R13 | 八面体编码/解码 + 镜像折返边界 + 球面盈余立体角 | `Engine/Shaders/Private/OctahedralCommon.ush:18-107` | `UnitVectorToOctahedron`、`OctahedronToUnitVector`、`UnitVectorToHemiOctahedron`、`OctahedralMapWrapBorder`、`ComputeSphericalExcess`、`OctahedralSolidAngle` | **direct-port** | `N.xy/=dot(1,abs(N))`；`if(N.z<=0) N.xy=(1-abs(N.yx))*sign(N.xy)`；立体角用两三角形球面盈余之和 `2*atan2(SinC, sqrt((SinAB*SinBC*(1+CosBC)*(1+CosAB))/((1-CosAB)(1-CosBC)))+CosC)` | Maho 已有等价 `OctEncodeDirection/OctFoldTexel`（`:730-843`），缺立体角与半八面体变体；`OctahedralSolidAngle` 是探针 SH/辐照度积分的正确权重 |
| SC-R14 | 球谐基（UE 符号约定）+ `max(0,cos)^Exponent` 带缩放 + 带锥角 AO 的辐照度 | `Engine/Shaders/Private/SHCommon.ush:203-336` | `SHBasisFunction3`、`CalcDiffuseTransferSH3`、`EvaluateSHIrradiance(CosThetaAO)`、`GetMaximumDirection` | **direct-port** | `L0=2π/(1+E)`、`L1=2π/(2+E)`、`L2=E*2π/(3+4E+E²)`、`L3=(E-1)*2π/(8+6E+E²)`；E=1 即 `{1,2/3,2/3,2/3,1/4}`；锥角遮蔽 `c0=0.5√π(1-t²)`、`c1=√(π/3)(1-t³)`、`c2=√(5π)/16*(3(1-t⁴)-2(1-t²))` | Maho 的 `Sh9EvaluateBasis`（`ISurfaceCache.h:1010-1025`）符号约定与 UE 相反且无文档，跨模块混用会翻转方向瓣；这段提供通用 Exponent 卷积（含 Lambert 特例）与遮蔽感知求值 |
| SC-R15 | 探针锥角→mip + 球视差校正 + 随机三线性插值 | `Engine/Shaders/Private/Lumen/LumenRadianceCacheInterpolation.ush:277-347, 383-435` | `SampleRadianceCacheProbeWithParallaxCorrection`、`RayIntersectSphere`、`CorrectionFactor`、`NumTexels`、`GetStochasticTrilinearOffset`、`LerpRadianceCacheSample` | **adapt-interface** | `NumTexels=sqrt(1-cos(ConeHalfAngle))*Res`；`Mip=clamp(log2(NumTexels),0,MaxMip)`；`R=ReprojectionRadiusScale*ProbeTMin`；`T=ray-sphere(R)` 远根；`Dir'=P+D*T-ProbePos`；`Correction=T²/(R*dot(Dir',D))`；权重 `w=∏(1-a)^(1-bi)*a^bi` 后按累计分布随机取 1 个角点 | 若要把 Maho 现成的八面体探针接线，这三段是采样端全部数学：锥滤波 mip、抑制 miss 漏光的视差重投影、1 次采样替代 8 次 |
| SC-R16 | 探针 clipmap 选择（边缘抖动淡出）与最小追踪距离 | `Engine/Shaders/Private/Lumen/LumenRadianceCacheInterpolation.ush:154-212`；`LumenRadianceCacheCommon.ush:11-51` | `GetRadianceProbeClipmap`、`EdgeFade`、`MinTraceDistanceBeforeInterpolation`、`GetRadianceCacheCoverageWithUncertainCoverage` | **adapt-interface** | `EdgeFade=min(min3(bottom),min3(top))`，`EdgeFade>DitherRandom` 才接受该级；`MinTraceDistance=ProbeTMin+CellSize*sqrt(3)` | 多级 clipmap 是世界尺度间接光的必需品；边缘抖动淡出避免级间硬切换；最小追踪距离防止在探针格子内部就开始插值而漏光 |
| SC-R17 | 天空立方体纹素的精确立体角（dΩ 雅可比） | `Engine/Source/Runtime/Renderer/Private/Lumen/LumenSurfaceCache.cpp:1586-1619`（Maho 等价实现见 `SurfaceCacheModule.cpp:1586-1619`） | `Solid = 1/(1+u²+v²)^{3/2} * (2/Edge)²` | **direct-port** | `dΩ=ds dt/(1+s²+t²)^{3/2}`；六面总和必须等于 `4π`（可做数值断言） | Maho 已正确实现；固化为可复用工具函数并配"6 面求和=4π"单测，可防后续重构退化为加权平均 |
| SC-R18 | 卡片阴影偏置（斜率相关）与距离相关高度场偏置 | `Engine/Shaders/Private/Lumen/LumenSceneLighting.ush:17-36` | `CalculateDistanceBasedHeightfieldBias`、`GetCardBiasForShadowing`、`GetCardWorldPositionForShadowing` | **direct-port** | `Bias=Base+2*Base*saturate(1-dot(L,N))`；高度场 `clamp(Base*dist,0.01,100)` | Maho 接入阴影时若用固定 bias，会在掠射角产生条纹；这是 UE 在卡片上实际使用的斜率自适应偏置 |
| SC-R19 | 捕获相位编码：sqrt 反照率 + 2 通道法线 + 预曝光自发光 | `Engine/Shaders/Private/Lumen/LumenCardBasePass.ush:138-152` | `sqrt(DiffuseColor)`、`CardSpaceNormal.xy*0.5+0.5`、`bValid=1`、`Emissive*CachedLightingPreExposure`、`IsFinite` guard | **direct-port** | 存储 `encode=sqrt(c)`，采样 `decode=c*c`；法线只存 xy（2 通道）并 `z=sqrt(1-x²-y²)`；`w` 存 `bValid` 供空纹素判定 | Maho 存线性 UNorm8 反照率（`MeshCardBuilder.h:333-334`），暗部精度损失大；sqrt 编码把有效位重新分配到暗部，是零成本画质提升 |

### 3.2.4 Maho 值得保留的架构亮点

1. **纯机制边界执行得很干净**：Public 头只依赖 Math + header-only RHI.Interfaces（`ISurfaceCache.h:25-33`，`CMakeLists.txt:7-21`），CPU 半边（`BuildMeshCards/CaptureCardGBuffer`）在无 RHI 的 cook/CLI 进程可用——这是 Maho 相对 Lumen 的结构性优势（Lumen 的任何卡构建都会牵出 Embree/UObject/DDC）。升级时不要把这条红线弄丢：新增的反馈/分页应在 GPU 半边内闭合，CPU 半边保持无设备。
2. **确定性**：卡片投影（`MeshCardBuilder.h:141-301`）与光栅化（`:308-457`）明确以"两次构建字节相同"为目标（平局按三角形顺序、buddy 分配用最低索引扫描）。这是可回归测试的基础，比 Lumen 靠 DDC + 浮点并行更可测，务必保留并扩到新增的聚类/分页代码。
3. **buddy 不变量**：释放时按四叉树四象限合并（`ISurfaceCache.h:472-496`），保证"全部释放 == 回到根"，并有 `IsLayoutSound()` 与从树重算的统计（`:546-612`）。这比 Lumen 的 bin 分配器（不合并、会碎片化）在可验证性上更强；换成页/子分配时至少要保留"每页内占用位图 + 可断言无重叠越界"这一半。
4. **驱逐语义严谨**：一次 `Acquire` 最多一次驱逐、且绝不驱逐正在注册的对象（`BuddyAtlasAllocator.h:85-148, 258-302`），并明确"被驱逐卡的 GPU 记录先清 Valid 再由调用方重写"（`SurfaceCacheModule.cpp:989-1008`）。这套顺序不变量应原样保留到页级驱逐。
5. **单一 UV 地址空间**：四张图集共用 buddy 矩形（`ISurfaceCache.h:16-18`），采样端一次地址算四张图，是很好的缓存局部性设计；引入页表后应保持"一个 logical page → 一个 physical rect → 四个图集同一 UV"。
6. **捕获时清零 radiance 矩形**（`SurfaceCacheModule.cpp:1155-1165`）使"无历史"有严格定义，避免首次 `mix` 传播未初始化/NaN；引入多帧累积与二阶矩后，这个"分配即清零 + 累积计数归零"的规则必须推广到所有历史缓冲。
7. **96 字节记录的 ABI 纪律**：`sizeof==96` 与 `offsetof(Meta)==80` 双向 `static_assert`（`ISurfaceCache.h:1111-1115`），GLSL 侧逐字段对应（`:1401-1409`）。扩展记录时保持这套双向断言，是防止 CPU/GLSL 漂移的最便宜保险。
8. **天空 SH 的数学是对的**：立方体纹素精确立体角 + 二次曲面天空在 L2 内精确（`ISurfaceCache.h:920-964`，`SurfaceCacheModule.cpp:1586-1628`），且带 `A_l/π` 卷积（`:1042-1062`）与 UE 的 `CalcDiffuseTransferSH3` 在 Exponent=1 时完全等价。这部分不要重写，只需接线（见 SC-13）。
9. **上传路径从不 WaitIdle**（`SurfaceCacheModule.cpp:20-23, 1094-1165`），全部记录进调用方 command list；这是正确的异步姿态，扩容 staging/加反馈回读时继续遵守（回读用 ring + `IsReady` 轮询，绝不 map-and-stall）。

## 3.3 SpatialAccel

### 3.3.1 Maho 当前真实实现画像

**审计文件（Maho，7 个）**

| 文件 | 角色 |
|---|---|
| `Plugins/SpatialAccel/Public/SpatialAccel/ISpatialAccel.h` | 节点布局、服务接口、GLSL 片段 |
| `Plugins/SpatialAccel/Private/BvhBuilder.h` | SAH / LBVH / refit / 三查询（约 1100 行） |
| `Plugins/SpatialAccel/Private/SpatialAccelModule.cpp` | 模块与 GPU 上传/账本 |
| `Plugins/SpatialAccel/CMakeLists.txt` | 依赖红线 |
| `Plugins/GPUDriven/Private/GPUDrivenModule.cpp` | 唯一消费者：TLAS 重建/refit/上传 |
| `Plugins/GPUDriven/Private/GPUDrivenShaders.h` | 节点并行 prune 内核 |
| `Plugins/GPUDriven/Private/GPUDrivenInternal.h` | 共享内部结构 |

**UE 5.6 审计文件（20 个）**

```text
Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h
Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/AABBTree.cpp
Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABB.h
Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBVectorized.h
Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/BoundingVolumeHierarchy.h
Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/ISpatialAcceleration.h
Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/Collision/SpatialAccelerationBroadPhase.h
Engine/Source/Runtime/GeometryCore/Public/Spatial/MeshAABBTree3.h
Engine/Source/Developer/NaniteBuilder/Private/BVHCluster.h
Engine/Source/Developer/NaniteBuilder/Private/ClusterDag.cpp
Engine/Shaders/Shared/NaniteDefinitions.h
Engine/Shaders/Shared/SceneDefinitions.h
Engine/Shaders/Private/Nanite/NaniteDataDecode.ush
Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf
Engine/Shaders/Private/Nanite/NaniteHierarchyTraversal.ush
Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp
Engine/Source/Runtime/Renderer/Private/GPUScene.cpp
Engine/Source/Runtime/Core/Public/Math/Box.h
Engine/Shaders/Private/MonteCarlo.ush
Engine/Shaders/Private/Lumen/LumenRadianceCache.usf
```

**实现画像**

1. **节点布局**：64 B 一个 cache line，两个孩子的 AABB 全内联（各 24 B），孩子索引 bit-cast 进 `w` 分量（`ISpatialAccel.h:109-127`）；`offsetof` 断言锁死偏移（`:124-127`）。每节点 32 B/孩子，纯 fp32，无压缩、无 LOD 元数据。
2. **静态构建**：16-bin binned SAH，叶 ≤4 图元，显式栈递归，深度 40 后强制 median（`BvhBuilder.h:342-476, 484, 486-516`）。
3. **动态构建**：30-bit Morton（10 bit/轴）+ Karras 分裂 + 全序 `std::sort`（`BvhBuilder.h:561-622, 668-737`）。
4. **更新**：逆 preorder 单趟原地 refit，零分配（`BvhBuilder.h:767-815`）；拓扑一旦生成永久固定（`ISpatialAccel.h:217-222`）。
5. **查询**：Ray（逐图元精确 AABB）/ Frustum（6 平面，角点法）/ Sphere（`BvhBuilder.h:841-911, 913-1007, 1009-1098`）；const、零分配、可并发（输出向量由调用方持有），并有 `FSpatialQueryStats` 的 `VisitedNodes` 可证伪。
6. **GPU**：两块 `Storage|TransferDst|GpuOnly` 缓冲（Nodes + PrimIndices）+ 句柄→字节账本（`SpatialAccelModule.cpp:175-250`）；GLSL 片段由消费者字符串拼接（`ISpatialAccel.h:284-478`）。
7. **消费者**：`GPUDriven` 在帧边界同步重建/refit TLAS，上传后跑节点并行 prune，写 per-instance bitmask（`GPUDrivenModule.cpp:3112-3207`，`GPUDrivenShaders.h:1642-1701`）。该 prune 明确"不下降"（`:1683-1687` `Count==0` 直接 `continue`），只做一次性节点测试，掩码粒度仍是实例（=簇）。

**关键量化事实**

| 指标 | 数值 | 证据 |
|---|---|---|
| 节点 | 64 B，2-wide，32 B/孩子 | `ISpatialAccel.h:109-127` |
| 叶容量 / SAH 深度 | 4 图元 / `KMaxSahDepth=40` | `ISpatialAccel.h:46`；`BvhBuilder.h:484` |
| 遍历栈 | 固定 64，溢出静默丢弃 | `BvhBuilder.h:864, 889-892`；`ISpatialAccel.h:363` |
| 10⁵ 实例 TLAS | ≈10⁵ 内部节点 → 6.4 MB 节点 + 0.4 MB 索引 | 由 64 B/节点推算 |
| 每次 refit 上行 | ≈6.8 MB，阻塞式 | `SpatialAccelModule.cpp:230-241` |
| 动态树上限 | `KGPUDrivenMaxInstances=1<<18` | `IGPUDriven.h:63` |

### 3.3.2 与 UE 5.6 的差距清单（13 项）

| ID | 级别 | 差距 | Maho 证据 | UE 5.6 源码证据 | 影响 | 加固方案 |
|---|---|---|---|---|---|---|
| SA-01 | **P0-Critical** | SAH 分箱把浮点转成 `uint32` 却未夹取负值与 inf（未定义行为），可把图元静默分进错误 bin | `BvhBuilder.h:371-383` 先算 `Slot=(uint32)((Value-Origin)*Scale)`，之后才上界夹取 `Slot=(Slot<KBinCount)?Slot:KBinCount-1`；同一模式在稳定划分中重复两次（`:445-446, 457-458`）；`(Value-Origin)*Scale` 为负（浮点误差使质心略小于 `CentroidBounds.Min`）或 +inf（Extent 逼近 `KMinSahExtent=1e-12` 时 Scale≈1.6e13 溢出）即 UB；对照 `EncodeMorton` 的 `Quantize` 有防护（`:575-592` 先 `if (!(Scaled>0.0f)) return 0u;` 再夹上界） | `Engine/Source/Developer/NaniteBuilder/Private/BVHCluster.h:115-147` SAH 全在浮点域比较（`Cost<LeastCost[Dim]` + `FMath::Min3Index`）；`Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:3500-3547` 分箱只在浮点域判定（`CenterVal<=SplitVal` 直接选边，无 bin 索引） | 构建结果依赖编译器与优化等级，直接破坏 `ISpatialAccel.h:17-19` 承诺的确定性（同输入两次构建字节一致）；MSVC 长期沉默，换 Clang/开 UBSan 后整棵树拓扑变化 + 剔除率下降，极难复现 | ① 抽出唯一 `ComputeBin(Value)`：`const float Norm=(Value-Origin)*Scale; if (!(Norm>0.0f)) return 0u; return (uint32)std::min(Norm,(float)(KBinCount-1));` 分箱与划分共用；② `FindSahSplit` 入口给 `AxisExtent` 下限（`>1e-3` 才分箱，否则 median），从根上消除 Scale 溢出；③ 加 UBSan/`/fsanitize=float-cast-overflow` 档位跑全量单测；④ 把 `Samples/Sandbox/Private/Main.cpp:10171-10181` 的 `SameTree` 断言扩成 1000 次乱序 fuzz。验收：任一不一致即失败 |
| SA-02 | **P0-Critical** | 64 深固定栈溢出静默丢子树，且 LBVH 完全没有深度上限——注释宣称的安全性不成立 | `BvhBuilder.h:860-866` 定义 `uint32 Stack[64]`，注释写"overflow 只可能丢掉 entry 距离已超过最佳命中的子树"；真实代码无条件丢弃 `if (Depth<64u) { Stack[Depth++]=Child; }`（`:889-892`）；frustum 版 `:973-976`、sphere 版 `:1070-1073` 同样；GLSL `if (Stack.Depth>=64u) return false;`（`ISpatialAccel.h:372-381`）；LBVH `BuildLbvhSubtree`（`:633-666`）只有 Begin/End，缺 SAH 路径的 `KMaxSahDepth=40` 保护（`:484, 503`） | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:3046-3047` 用 `MaxNodeStackNumOnSystemStack=255` + `TSizedInlineAllocator<255,32>`，溢出退化堆数组、永不丢节点；静态树硬深度 16、叶容量 12（`:795-796`）；BVH 变体 `MaxLevels=12`（`BoundingVolumeHierarchy.h:62`）；Nanite 用持久化工作队列（`InterlockedAdd` 全局偏移），不存在溢出（`NaniteHierarchyTraversal.ush:63-107, 245-360`） | 10⁶ 图元或退化分布（共线/共面、超长条形 Morton 码聚集）时：C++ 递归可能爆栈崩溃；GPU 端静默少画/漏命中，且与 CPU 结果不一致（CPU 的 64 栈更早丢） | ① CPU 换 `TInlineStack<uint32,64>`（超 64 自动 heap 扩容），或改 parent-pointer 无栈步进 + `MissLink` 回溯；② LBVH 加 `KMaxLbvhDepth=48`，超限强制 median split，`Build` 结束断言 `maxDepth<=64`；③ 构建期把真实 maxDepth 存进 `FSpatialBvh`，上传时 >60 直接拒绝（而非让 GPU 静默错）；④ GLSL 溢出改置 `bOverflow` 标志，消费方可保守通过；⑤ 修正误导注释。验收：栈溢出计数恒 0，极端场景可见集完整 |
| SA-03 | **P0-Critical** | GPU 端无法做精确 ray 查询：per-primitive AABB 从不上传，多图元叶带一律返回 band 入口距离 | `SpatialAccelModule.cpp:211-243` 只上传 Nodes 与 PrimIndices；`ISpatialAccel.h:252-253` 签名同样只有两个 handle；`PrimBounds` 留在 CPU；GLSL `SpatialBvhRayQuery` 对叶带只能拿 band 的 Entry 当每个图元命中距离（`:444-468`，注释 `:403-406` 承认），而 CPU `QueryRay` 逐图元测真实 AABB（`BvhBuilder.h:820-839` `TestPrimitiveRay`）；静态树叶带最多 4 图元（`ISpatialAccel.h:46`） | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:2922-2949` `IntersectAndVisit` 用 `Elem.Bounds`，`:326-451` `TAABBTreeLeafArray::OverlapFast` 有 `bComputeBounds` 模板；Nanite 把逐 cluster 的 `SphereBounds/BoxBounds` 编码进层次节点（`NaniteDataDecode.ush:656-659`），culling 与 ray 都用真实包围体 | 任何 GPU 精确求交消费者（拾取、GPU 阴影射线、软件光追回退）在静态树上得到保守但错误的结果，且与同一棵树的 CPU 查询不一致——直接破坏"同一份数据、同一答案"的机制价值 | ① `UploadBvhToGpu` 增第三个可选 `PrimAabbBuffer`（每图元 6×fp32=24 B，或 6×f16=12 B + 32 B 统一 scale/origin 头，10⁵ 图元仅 1.2 MB），GLSL 补 `SpatialBvhRayQueryExact`；② 或零成本替代：静态树也强制 1 prim/leaf（与 LBVH 同构），band 距离即图元距离，SAH 只用于排序与 BV 选择（节点数 +~30%，换 CPU/GPU 严格一致）；③ 无论哪条路都加 CPU-vs-GPU 一致性用例（静态+动态各 10⁴ 随机射线）；④ `ISpatialAccel.h:246-257` ABI 变更点补能力查询位 `bSupportsExactGpuRay` |
| SA-04 | **P1-High** | refit 改了每个节点 AABB 就整棵树重传：无脏标记、无增量 scatter、帧内同步拷贝 | `BvhBuilder.h:788-803` `RefitBvh` 原地改写 Nodes 的 4 个 AABB；`GPUDrivenModule.cpp:3176-3182` 随即 `bTlasUploadPending=true` 并立刻 `UploadSceneTlasIfPending`；`UploadBvhToGpu` 是两个整块 `UploadBuffer`（`SpatialAccelModule.cpp:230-241`）；10⁵ 实例 ≈ 6.4 MB 节点 + 0.4 MB 索引 | `Engine/Source/Runtime/Renderer/Private/GPUScene.cpp:1259-1273` `PrimitiveUploader/InstanceSceneUploader` 用 `FRDGScatterUploader` 按脏项 `Begin`；`:1311-1330` `ParallelForTemplate` 并行填 shader data；`:1221-1256` 只处理 `NumPrimitivesToUpload`；物理侧脏元素见 `AABBTree.h:2920-3026`（`DirtyElements` + 脏网格 `CellHashToFlatArray`） | 每帧 6.8 MB PCIe 上行 + 一次同步拷贝；实例小幅抖动也要付全量代价；这是 UE 用 fat AABB + 脏元素避免的典型浪费 | ① 上传切 64 KB 段，refit 顺手记录被改写节点段位图（refit 本就遍历全部节点），只传脏段；② 更彻底：refit 移到 GPU（compute 从 PrimAabb 重建节点 AABB），CPU 只上传变更 PrimAabb（节点布局 DFS preorder、父在子前，天然可单 kernel 反向扫描）；③ 短期：refit 触发的上传改双缓冲 + 下一帧生效，避免与当帧命令冲突。验收：refit 后上行字节 ≤ 全量 5% |
| SA-05 | **P1-High** | 所谓 near-first 遍历其实不做 TOI 排序，剪枝效率显著低于 Chaos | CPU 与 GLSL 遍历都是"先 push 左、再 push 右，然后 LIFO 弹出"（`BvhBuilder.h:876-908`；`ISpatialAccel.h:433-474`），子节点入栈顺序由构建期左右约定决定，与射线方向无关；`Entry>OutHit.Distance` 只做已访问剪枝；注释却称 near-first（`ISpatialAccel.h:395-401, 407`） | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:3158-3170` 明确按 TOI 排序：`if (TOI1>TOI0) push(1) then push(0)`，保证近者后入先出；`:3097-3104` 节点入口再查 `NodeEntry.TOI>CurData.CurrentLength` 直接丢弃 | 命中早停率下降：随机射线在大树上节点访问数通常高 1.3–2×；GPU 上表现为带宽与 LDS 命中率恶化，对 64 B/node 全 fp32 布局尤其敏感 | 遍历循环同时算两个孩子 `Entry`，按 `Entry` 大小决定入栈顺序（两个 if，无排序开销）；弹栈后先比 `NodeEntry.TOI` 与当前最佳距离再取节点，避免无用 64 B 取回；GLSL 同改（`SpatialBvhRayAabb` 已返回 Entry，改动局限 `ISpatialAccel.h:433-474` 约 20 行）。验收：`VisitedNodes`（10⁵ 随机射线）下降 ≥25% |
| SA-06 | **P1-High** | `MissLink` 是纯死字段：写进去、暴露成 GLSL helper，但没有任何遍历读它（每节点白烧 4 B） | `BvhBuilder.h:245` 构建期写 `Node.MissLink=Nodes.size()`；`:276-282` `Finish` 把越界值改成 `0xFFFFFFFF`；`ISpatialAccel.h:306` 提供 `SpatialBvhMissLink()`；但全仓只有这三处 + 结构体声明/`static_assert`（`:118, 126`）；CPU 三查询都用显式栈（`BvhBuilder.h:864, 946, 1044`），GLSL 遍历也用显式栈（`ISpatialAccel.h:419-421`），GPUDriven 裁核只解 `Child/Count`（`GPUDrivenShaders.h:1676-1700`）；header 的 stackless 设计说明（`:21-24, 95`）与实现不符 | Chaos 不做 stackless，但每字节都有语义：节点只有 2×AABB + 2×child + parent + 2 bit（`AABBTree.h:647-661`）；Nanite 52 dwords/4-wide 切片里每个 dword 都有归属（`NaniteDataDecode.ush:649-673`） | 6% 的 GPU 带宽与 6% 节点数组纯粹浪费；更严重的是文档宣称的能力不存在，后续会被误当作既有能力来设计 | 二选一，不保留现状：(A) 实现无栈近优先步进（`NodeIndex=MissLink` 回溯 + 单节点双孩子比较），GPU 省 64×4 B 私有栈、同时消灭 SA-02 溢出；(B) 删掉 `MissLink`，4 B 换成 8-bit 叶带宽/24-bit 父索引或 SIMD 标志位，并更新 `static_assert`。推荐 (A) |
| SA-07 | **P1-High** | 没有 fat AABB、没有增量插入、没有节点旋转：任何移动都退化成全树 refit | `FSpatialBvh` 接口只有 `BuildStatic/BuildDynamicLBVH/Refit` 三档（`ISpatialAccel.h:207-227`），无 `Insert/Remove/Update`；`Refit` 遍历全部节点（`BvhBuilder.h:788-803`）；拓扑永久固定（`ISpatialAccel.h:217-222` 明确"refit 永不改拓扑"） | Chaos 动态树：叶包围盒按 cvar 膨胀（默认 5.0 单位，`AABBTree.cpp:28-29`、`AABBTree.h:1390-1393`），叶按体积百分比加肥（`:232-236`）；插入用优先队列 SAH 式 best-sibling（`:1454-1539`）；插入后旋转重平衡（`:1541-1600`）；删除走 sibling 提升 + 祖先回溯（`:1741-1798, 1705-1739`）；节点 free-list 复用（`:1335-1425`） | 99% 静止、1% 移动时仍付 O(N) 全树 refit；拓扑固定意味着长期漂移后叶带 box 巨大，剔除率随时间下降且无自愈机制 | 两步：① 低成本——引入 fat AABB（构建/refit 时叶 box 按 `extents*2%` 对称加肥），refit 时新 box 仍在 fat box 内则跳过该节点（需一份 un-fattened `PrimBounds`，Maho 已有）；② 中期——加 `InsertInstance/RemoveInstance`，走 best-sibling + free-list，节点数组从"preorder 连续"改为"稳定槽位 + 空闲链"，放弃 reverse-preorder refit 假设（改显式 parent 回溯，`ParentNode` 数组已存在）；③ 每 K 帧拓扑重建或旋转重平衡抵消漂移。验收：平均节点访问数不随帧数上升 |
| SA-08 | **P1-High** | 构建完全同步且单线程，没有毫秒预算时间切片：大 BLAS 构建直接卡帧 | `BvhBuilder.h:486-516, 518-556` 一路递归到叶子，无分帧、无预算、无并行；LBVH 还有一次全量 `std::sort`（`:711-719`）；`ISpatialAccelService` 接口阻塞式返回 bool（`ISpatialAccel.h:207-215`），无进度/续做入口 | Chaos 有完整时间切片状态机：相位枚举与 `WorkSnapshot` 池（`AABBTree.h:3395-3431`）；毫秒预算 + 至少 250 节点才查一次时钟（`AABBTree.cpp:40-44`、`AABBTree.h:3452-3498`）；可续做 `SplitNode` 循环（`:3549-3716`）；对外 `ProgressAsyncTimeSlicing/IsAsyncTimeSlicingComplete`（`ISpatialAcceleration.h:283-292`）；Nanite 构建普遍 `ParallelFor`（`ClusterDag.cpp:180, 320, 361, 512`） | 10⁶ 图元单线程 binned SAH 是亚秒级，放在加载或流式线程之外就会明显 hitch；这是 UE 用 1 ms 预算避免的经典问题 | ① 增加 `FSpatialBuildTask`：递归改显式 `WorkStack`，每处理 K=250 个元素查一次 clock，超预算返回 Incomplete；接口加 `BuildStaticBvhAsync` 与 `ProgressBuild(budgetMs)`；② 分箱与划分用 ParallelFor 按区间切分（左右子区间互不重叠，仅 Scratch 需按线程分段）；③ GPUDriven 侧把 TLAS 构建挂到与渲染重叠的任务，而非帧首同步。验收：10⁶ 图元构建不产生 >1 ms 的帧尖峰 |
| SA-09 | **P2-Medium** | 没有 `GlobalPayloads` 旁路：一个超大物体（地形/天空盒）把根 AABB 撑满，整棵树剔除率崩塌 | `BvhBuilder.h:518-556` 所有图元一律进树；根 box 是所有图元并集（`:283`）；无"太大以至于必须每帧全测"的旁路通道 | Chaos 用 `GlobalPayloads` 单独存放并每帧无条件参与查询：`AABBTree.h:2885-2911` 先遍历 `GlobalPayloads` 再做树遍历；`:1816-1822` 全局项用 swap-remove 维护；payload 分类索引 `FAABBTreePayloadInfo`（`:719-747`，五种索引分别指向 global/dirty/dirty-grid/leaf/node） | 开放世界一个覆盖全图的地形/天空 mesh 就让根节点两个子 AABB 与根同尺寸，第一层剪枝彻底失效；叶带 box 拉伸后 GPU mask 全 1，层级剔除退化为纯开销 | ① Build 前按面积阈值分流：`area > KGlobalAreaRatio*sceneArea`（如 5%）写入 `FSpatialBvh::GlobalPrims`，不参与构建、不进 PrimIndices；② 查询入口先测 GlobalPrims 再走树（与 Chaos 同序，先建立最佳命中、后续剪枝更强）；③ GPU mask 侧对 GlobalPrims 直接置 1（一个 const 列表）；④ 指标：根节点两子 box 面积和/场景面积 < 阈值 |
| SA-10 | **P2-Medium** | 只有单点查询：没有 sweep/胶囊、没有树-树或自相交查询、没有 pair 缓存，做不了物理 broadphase 主路径 | 接口只有 `QueryRay/QueryFrustum/QuerySphere`（`ISpatialAccel.h:229-244`），无 sweep（扩张盒）、无 self-overlap / tree-vs-tree 成对输出；返回 id 列表而非 pair | Chaos 覆盖 Overlap/Sweep/Raycast（`ISpatialAcceleration.h:295-298`）；sweep 用扩张盒（`AABBTree.h:194-204` `SweepBounds(Bounds.Min()-HalfExtents, Bounds.Max()+HalfExtents)`）；成对来自重叠叶缓存（`:2538-2700` `ComputeOverlappingCacheFromRoot/FromLeaf`、`:2872-3044` 的 `bOverlapResult` 快路径）与 broadphase overlap visitor（`SpatialAccelerationBroadPhase.h:239-296, 814`） | 目前只能服务渲染剔除与射线探测；做物理/音频/gameplay broadphase 要么调用侧手写 sweep 扩张盒，要么成对查询无解——限制"一个机制服务多个消费者"的定位 | ① 加 `QuerySweep(Bvh,Start,Dir,Length,HalfExtents,...)`：内部对每个待测 AABB 做 `min-half/max+half` 的 slab 测试，改动局限 `RayAabbEntry` 3 行；② 加 `QueryPairs(BvhA,BvhB,out pairs)`：按 box 体积/节点数选主树，对每个节点做另一棵树的区间查询，`~O(k log n)`；③ 自相交用"沿 preorder 只与后继比较"的经典解法避免重复 pair；④ 全部 const + 零分配（输出用调用方 vector） |
| SA-11 | **P2-Medium** | 空盒用 ±inf 而 UE 用 ±FLT_MAX：`Centroid(EmptyAabb)` 会产出 NaN 并污染整条构建/查询链 | `BvhBuilder.h:70-74` `EmptyAabb` 返回 `(+inf,-inf)`；`Centroid` 直接 `(Min+Max)*0.5`（`:99-103`）→ `inf+(-inf)=NaN`；`UnionAabb` 与 `EmptyAabb` 组合是一等公民（`:81-84, 226, 300-306, 637-641`）；`SurfaceArea` 对空盒有防护（`:87-97`），`Centroid` 没有 | Chaos 空盒用数值极限：`AABB.h:664` `TVector(Max),TVector(-Max)`，`Center()` 得 0 而非 NaN；面积公式与 Maho 相同（`AABB.h:652`）；更外层 `FBox` 把 NaN 当可检测状态并自愈（`Box.h:90-112` `DiagnosticCheck → ContainsNaN → Init` 清零并标 invalid；`:868-873` `TransformBy` 对 `!IsValid` 早退） | NaN 一旦进入 bounds 不会被任何断言拦住（构建只查输入 `IsFiniteAabb`，`BvhBuilder.h:525-532`，中间量不查），最终表现为整棵树全 0 或全剔除，只在极少数退化输入出现 | ① `EmptyAabb` 改 `±std::numeric_limits<float>::max()`（一处改动，`UnionAabb/IsEmptyAabb/SurfaceArea` 语义不变）；② `Centroid` 加 `if (IsEmptyAabb(Box)) return FVec3{};`；③ 构建结束对 Nodes 做一次全量有限性断言（debug only）；④ 提供 `FSpatialBvh::Validate()` 返回首个非法节点索引，供 CI 使用 |
| SA-12 | **P2-Medium** | 无序列化/无版本、无延迟销毁与 fence：机制不可快照、GPU 资源可能在使用中被释放 | `FSpatialBvh` 是纯值类型且无 `Serialize`（`ISpatialAccel.h:136-181`）；`DestroyGpuBvh` 立即 `Device.DestroyBuffer`（`SpatialAccelModule.cpp:199-209, 245-250`），无帧延迟/fence；`EnsureBuffer` 扩容时先 `Release` 旧 handle 再 `Create`，`Create` 失败即把调用方 handle 清空（`:175-197`），失败路径破坏性 | Chaos 的树可序列化且带自定义版本（`ISpatialAcceleration.h:377-421` `Serialize` + `FExternalPhysicsCustomObjectVersion` 分支；`AABBTree.h:687-709` 节点序列化，动态树不序）；资源生命周期交给 RDG（`NaniteCullRaster.cpp:3915-3930` 一次性创建全部 RDG 缓冲、由 `FRDGBuilder` 统一回收） | 没有快照就无法做确定性回放/网络同步校验（UE resim 依赖它）；立即销毁在有 in-flight 命令时是 Vulkan validation error 与 GPU 崩溃的常见来源 | ① 加 `Serialize(FSpatialBvh&, IArchive&)` 与 `uint32 Version`，先落 v1 = 原样 dump `Nodes/PrimIndices/PrimBounds`；② GPU 侧删除队列：`DestroyGpuBvh` 只把 handle 推进 `PendingDelete[FrameIndex%3]`，`BeginFrame` 清上一轮，有 fence 则 WaitFence；③ `EnsureBuffer` 改"先 Create 新、成功后再 Release 旧"，失败保留旧 handle 并上抛错误。验收：切换 TLAS 无 validation error；序列化后重建逐字节一致 |
| SA-13 | **P3-Low** | 节点布局是 2-wide 全 fp32，无压缩与无 LOD 元数据：带宽/信息密度落后 Nanite 一代 | `ISpatialAccel.h:109-127` 每节点 64 B、两孩子各 24 B fp32 min/max，即 32 B/孩子；除 AABB 与索引不携带任何剔除元数据（无 LOD 误差、无屏幕尺度、无页/簇区间） | Nanite 用 4-wide 节点，一个层次切片 52 dwords=208 B（含 assembly 数据 56 dwords），即 52 B/孩子，但每孩子还带 `LODBounds(4×f32)`、`center/extent(6×f32)`、`MinLODError/MaxParentLODError`（两个 f16 塞一个 dword）、`ChildStartReference`、`NumChildren/NumPages/StartPageIndex` 位域与 `AssemblyTransformIndex`（`NaniteDefinitions.h:100-123`；`NaniteDataDecode.ush:649-673, 686-693`）；ID 预算钉死：primitive 20 bit、instance 24 bit、primitive scene data stride 仅 44 B（`SceneDefinitions.h:14-28, 84`） | 当前规模（10⁵ 实例、6.4 MB）尚可，但走向 10⁶–10⁷（Nanite 级）先撞带宽：节点取回量与缓存行占用是 Nanite 的 1.6×/孩子，且无 LOD 元数据意味着消费方必须另建一套簇/LOD 结构，两套空间结构无法共享遍历 | 分阶段：① 保留现有 64 B 布局（消费者已依赖 `offsetof` 断言），新增可选 `FCompactNode` 4-wide 布局（4×24 B AABB + 4×u32 child/leaf 打包 + 一个共享父 box 用于快速拒绝），构建器可产出两种；② 引入 f16 量化 bounds（节点自带 scale/origin，每轴 16 bit 误差约 1/65536 场景尺寸，剔除足够），把 4-wide 节点压到约 72 B；③ 若未来要 LOD/簇，把 LOD 误差与页索引按 Nanite 位域塞进 AABB 之外的 dword，避免再建第二套树 |

### 3.3.3 可复用 UE 5.6 数学/算法移植清单（17 项）

| 编号 | 算法 | UE 路径:行号 | 符号 | 复用级别 | 关键公式 / trick | 剥离 UE 耦合的落地方式 |
|---|---|---|---|---|---|---|
| SA-R01 | 无分支、无 NaN、精确处理平行轴的 SIMD slab 测试 | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBVectorized.h:44-78` | `FAABBVectorized::RaycastFast(StartPoint, InvDir, Parallel, Length)`、`VectorBitwiseNotAnd`、`VectorSelect`、`VectorSwizzle` | **direct-port** | `Parallel=(abs(Dir)<=EPS)` 掩码；`Time1=NotAnd(Parallel,t_min)`（平行轴置 0），`Time2=Select(Parallel,Length,t_max)`（平行轴置 Length）；`S1=min(T1,T2),S2=max(T1,T2)`；`max3` 用两次 swizzle 归约 `M=max(S1,S1.yzx); M=max(M,M.zxy);`；`return !any(M>m)`，`M=max(M,0)` 隐式处理原点在盒内 | 直接替换 Maho 的"把 `abs(dir)<1e-8` 吸附成 ±1e-8"hack（`ISpatialAccel.h:313-324`、`BvhBuilder.h:146-162`）。吸附法在方向本身很短时会把整条射线改向，平行轴掩码法数学精确；GLSL 只需 3 分量 + `bvec3` 掩码 |
| SA-R02 | 标量 slab 测试 + 入口时间裁剪（含 `bParallel` 数组） | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABB.h:216-271` | `TAABB::RaycastFast(StartPoint, Dir, InvDir, bParallel, Length, InvLength, OutEntryTime, OutExitTime)` | **direct-port** | `LatestStartTime` 初值 0、`EarliestEndTime` 初值 `FLT_MAX`，范围 `[0,Length]` 天然裁剪；每轴先算 `t1,t2` 再 swap 保证 `t1<=t2`；提前退出 `LatestStartTime>EarliestEndTime`；最终 `if (LatestStartTime>Length \|\| EarliestEndTime<0) return false;` | 给出 CPU 与 GPU 语义完全一致的模板；"平行且在外"写成显式早退，比 eps 吸附更易 code review；Maho 可用同一份数学实现 CPU/GLSL 两后端 |
| SA-R03 | 按 TOI 排序的近优先压栈 | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:3135-3178`；入口复检 `:3097-3104` | `FNodeQueueEntry{NodeIdx,TOI}`、`NodeStack.Emplace` 两次以构造 LIFO 次序 | **direct-port** | 若两孩子都命中：`if (TOI1>TOI0) { push(child1,TOI1); push(child0,TOI0); } else { push(child0,TOI0); push(child1,TOI1); }`；远的先入、近的后入，弹出顺序天然由近及远；弹出后 `if (Entry>CurrentLength) continue;` | 修补 SA-05 的剪枝浪费；改动约 20 行，两个孩子的 TOI 已在手、无排序开销；收益直接用 `VisitedNodes` 度量 |
| SA-R04 | Welford 增量均值/方差选分裂轴 | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:3524-3547`；消费点 `:3647-3659`；默认开启 `AABBTree.cpp:25-26` | `FWorkSnapshot::AverageCenter / ScaledCenterVariance`、`FindBestBounds()` | **direct-port** | 每元素中心 `c`：`n+=1; d=c-avg; avg+=d/n; var_scaled+=(c-avg)*d;`（`var_scaled` 即方差×n，比较轴时无需除以 n）；选 `argmax(var_scaled)`。UE 默认 `SplitOnVarianceAxis=1`、`SplitAtAverageCenter=1` | Maho 只在三轴质心 extent 上做"最大轴"启发（`BvhBuilder.h:357-370`），对"长条形但元素集中在两端"会选错轴；Welford 与现有循环同阶（一次 pass），可作 SAH 成本接近时的 tie-break，或 LBVH 的补充排序轴 |
| SA-R05 | 动态树 best-sibling 插入（优先队列 + 面积增量下界剪枝） | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:1454-1539` | `FindBestSibling(InNewBounds, bOutAddToLeaf)`、`PriorityQ`、`CostForChoosingNode`、`ChildCostLowerBound` | **adapt-interface** | `TestSiblingArea=area(union(N.children))`；`NewPotentialNodeArea=area(union(N.children,NewBounds))`；`Cost=NewPotentialNodeArea+SumDeltaCost`；`NewDeltaCost=NewPotentialNodeArea-TestSiblingArea`；`ChildCostLowerBound=NewBoundsArea+NewDeltaCost+SumDeltaCost`，仅当其 `<BestCost` 才压队列（面积用 `2*(xy+yz+zx)` 半面积，常数因子可省）；`bAddToLeaf` 由叶容量 `DynamicTreeLeafCapacity` 默认 8 决定（`AABBTree.cpp:31-32`） | 这是"增量 TLAS"的核心：新实例挂到哪、是否并进已有叶带，由面积增量决定，下界剪枝保证不到处走；Maho 要支持流式加载/实例增删而不重建时必须移植 |
| SA-R06 | 节点旋转重平衡（grandchild 与 aunt 交换） | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/AABBTree.h:1541-1600`；调用点 `1700-1738` | `RotateNode(NodeIdx, debugAssert)`、`BestDeltaCost`、`NewMotherAABB` | **adapt-interface** | 只考虑母亲节点面积变化：`NewMotherAABB=union(aunt.Bounds, siblingOfGrandChild.Bounds)`；`DeltaCost=area(NewMotherAABB)-area(mother.Bounds)`；取最小负 DeltaCost 执行交换（负值才换、零值不动，因此单调下降） | 最便宜的拓扑修复：只改 4 个指针 + 若干 AABB，不重建、不分配；可在 refit 的祖先回溯里顺带做，正好抵消 SA-07 的漂移 |
| SA-R07 | fat AABB / 对称加肥与叶容量，摊销更新代价 | `Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/AABBTree.cpp:28-29`；`AABBTree.h:1390-1393, 232-236` | `DynamicTreeBoundingBoxPadding`（默认 5.0）、`DynamicTreeLeafEnlargePercent`、`TAABB::Thicken / ThickenSymmetrically` | **direct-port** | 插入时 `LeafBox=Thicken(Bounds,Padding)`；每帧若 `Contains(LeafBox,NewBounds)` 则跳过；超出则 `LeafBox=Thicken(NewBounds,Padding)` 并向上回溯；另有按体积百分比二次加肥 `ThickenSymmetrically(Bounds.Extents()*EnlargePercent*0.5)` | 把"每帧全树 refit"变成"每帧只 refit 移动项"的关键，不需要重建拓扑；Maho 已有 `PrimBounds`，加一份 un-fattened 副本即可 |
| SA-R08 | 毫秒预算的时间切片构建状态机 | `Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/AABBTree.cpp:40-44`；`AABBTree.h:3395-3431, 3433-3498, 3549-3716` | `FAABBTimeSliceCVars::MaxProcessingTimePerSliceSeconds / MinNodesChunkToProcessBetweenTimeChecks`、`eTimeSlicePhase`、`FWorkSnapshot`、`SplitNode()` | **direct-port** | 每处理 K=250 个元素才 `FPlatformTime::Seconds()` 一次（避免时钟开销）；超预算保存 `BestBoundsCurIdx` 与相位并 return；下次从该索引续做；默认预算 1 ms；三相位 `PreFindBestBounds / DuringFindBestBounds / ProcessingChildren` | 把递归改成可暂停迭代的完整范式，可直接照搬骨架；Maho 只需 `FSpatialBuildCursor{Phase,Begin,End,BestSplit,BestAxis}` + `ProgressBuild(budgetMs)` |
| SA-R09 | 全排序 SAH + 分区数约束 + 浮点转有序整数的基数排序键 | `Engine/Source/Developer/NaniteBuilder/Private/BVHCluster.h:73-148`（扫描）、`:150-164`（键提取） | `FBVHCluster::Split/Sort`、`CostLeft/CostRight`、`RadixSort32`、`NumPartitions0+NumPartitions1==NumPartitions` | **direct-port** | 代价用 `Count*Size.SizeSquared()` 作半面积廉价代理（真半面积 `xy+yz+zx` 在源码里被注释掉）；约束 `ceil(Num0/MaxPartitionSize)+ceil(Num1/MaxPartitionSize)==ceil(Num/MaxPartitionSize)`，即分裂不得增加叶块数；排序键 `Mask=-int32(bits>>31)\|0x80000000; key=bits^Mask;`（负数按位取反、正数翻符号位，uint 序==float 序） | Maho 的 16-bin binned 是近似解；Nanite 用排序后全扫描得到精确 SAH，代价 3 次基数排序但 O(N) 且高度并行；分区约束可直接限制叶带大小 |
| SA-R10 | 压缩 4-wide 层次节点切片（每 dword 都有语义） | `Engine/Shaders/Shared/NaniteDefinitions.h:100-123`；`Engine/Shaders/Private/Nanite/NaniteDataDecode.ush:649-673, 686-693` | `NANITE_MAX_BVH_NODE_FANOUT=4`、`NANITE_HIERARCHY_NODE_SLICE_SIZE_DWORDS=52/56`、`UnpackHierarchyNodeSlice`、`BitFieldExtractU32` | **reference-only** | 按字段分组而非按孩子分组：`BaseAddress+16*ChildIndex` 取 AABB 组、`+fanout*16+16*ChildIndex` 取 misc0、`+fanout*32+16*ChildIndex` 取 misc1、`+fanout*48+4*ChildIndex` 取 misc2；同字段 4 孩子相邻，一次向量读取覆盖 4 路；LOD 误差两个 f16 打包进一个 dword | 给 Maho 未来做 4-wide/压缩节点提供已验证字段清单与位宽分配：哪些信息值得塞（LOD 误差、页索引、子数、变换索引），以及 SoA 切片如何让 4 孩子同字段连续 |
| SA-R11 | 持久化工作队列式 GPU 层次遍历 | `Engine/Shaders/Private/Nanite/NaniteHierarchyTraversal.ush:63-107, 190-243, 245-360, 366-420` | `FQueueState`、`PassState[].NodeWriteOffset/NodeCount/ClusterWriteOffset`、`InterlockedAdd`、`ProcessNodeBatch`、`PersistentNodeAndClusterCull` | **adapt-interface** | 每 pass 维护写指针，`InterlockedAdd(NodeWriteOffset,GroupNumCandidateNodes,GroupCandidateNodesOffset)` 原子领输出区间；`NodeCount` 先加后减（preadd 保证保守上界）；组内用 `NodeReadyMask + firstbitlow(~mask)` 拿本组实际可处理批大小，从而不做全局前缀和也能分发；pass 结束读回 `NodeCount` 决定下一 pass dispatch 参数 | 这是"无栈、可跨 pass 续做、能表达队列放大"的工业形态，补上 Maho 线程私有 64 深栈的三个短板；移植时把 cluster/hierarchy 语义换成"BVH 节点 + 叶带" |
| SA-R12 | 投影边长（屏幕尺度）LOD 度量 + 近平面钳制解析式 | `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:240-286`；消费 `288-338` | `GetProjectedEdgeScales(NaniteView,InstanceData,DynamicData,BoundsSphere) -> float2(min,max)`、`ShouldVisitChildInternal`、`SmallEnoughToDraw` | **adapt-interface** | 相机在原点、`Z=dot(ViewForward,C)`、`X=sqrt(abs(C)^2-Z^2)`、R 为球半径：`DistToT=sqrt(max(0,abs(C)^2-R^2))`；`By=(R*X+DistToT*Z)/abs(C)^2`；`Ty=(-R*X+DistToT*Z)/abs(C)^2`；球包住相机或切近平面时 `Bx=max(X-sqrt(R^2-H^2),0)`、`By=ZNear/sqrt(Bx^2+ZNear^2)` 及对称 `Tx` 修正；最终 `[max(Z-R,ZNear)*MinCosAngle, max(Z+R,ZNear)*MaxCosAngle]`；正交相机返回 `(1,1)` | 把"球的投影边长"写成闭式解（含球包相机、跨近平面两种奇异），是 direct-port 级数学；可给 GPUDriven 加 LOD 或按屏幕占比早停 |
| SA-R13 | LOD 误差 min/max 双向传播 + 最大堆切（DAG cut） | `Engine/Source/Developer/NaniteBuilder/Private/ClusterDag.cpp:929-946`（传播）、`:953-1057`（选择）、`:202-203, 259-272`（分块参数） | `MinLODError` / `MaxParentLODError` / `SimplifyError`、`Heap.Add(-LODError,Child)`、`SelectedGroupsMask` | **adapt-interface** | `Group.MinLODError=min over children (leaf ? -1 : child.LODError)`；`Group.MaxParentLODError=max(childMaxLODError,SimplifyError)`；遍历用 `check(ChildCluster.LODError<=MinError)` 维护单调；选择循环 `Heap.Add(-LODError,cluster)` 取最大者先展开（负值把最小堆变最大堆）；分组尺寸 8..32、单簇 ≤128 | 工业做法是每个内部节点存 `(子树最小误差, 本节点最大父误差)`，遍历时用"投影尺度阈值 vs 误差"决定下钻或停；Maho 的 BVH 没有误差概念，补上后可表达"这个子树最粗/最细细节到哪" |
| SA-R14 | 显式 ID 位预算与紧凑 primitive 数据 stride | `Engine/Shaders/Shared/SceneDefinitions.h:14-28, 33-63, 84, 90-102` | `PRIMITIVE_ID_NUM_BITS=20` / `INSTANCE_ID_NUM_BITS=24` / `*_MASK` / `INVALID_PRIMITIVE_ID` / `PRIMITIVE_SCENE_DATA_STRIDE=44` / `PRIMITIVE_SCENE_DATA_FLAG_*` | **direct-port** | 先定义 `*_NUM_BITS` → 派生 `*_MASK` → 派生 `MAX_*` 与 `INVALID_*`；打包 `(a<<Shift)\|(b&Mask)`，解包 `BitFieldExtractU32`；44 B 的 primitive stride 说明"一个 dword 级别紧凑记录"现实可行 | Maho 的 id 是全 32 bit（`KSpatialInvalidIndex=0xFFFFFFFF`），没为未来位域留余地；把 id 位宽写死成宏与掩码，所有打包/解包引用同一组常量，并预留 12 bit 实例标志位 |
| SA-R15 | NaN 诊断自愈 + 变换早退的防御范式 | `Engine/Source/Runtime/Core/Public/Math/Box.h:46, 61-63, 90-112, 868-912` | `TBox::IsValid`、`DiagnosticCheck()`、`ContainsNaN()`、`TransformBy(M)` 的 `!IsValid` 早退 | **direct-port** | 默认构造即 NaN 填充 + `IsValid=0`，于是"忘记初始化"等价于"无效"而非"垃圾值"；`DiagnosticCheck()` 在每次成员访问前跑一次（release 空函数），检测 NaN 就 `Init()` 清零并标 invalid；`TransformBy` 首行 `if (!IsValid) return TBox(ForceInit);` 阻断传播 | Maho 的 AABB 是无状态聚合体，没有"非法"显式状态，NaN 会一路到构建（SA-11）；这套约定让 NaN 无法静默扩散，且 release 零开销 |
| SA-R16 | 等面积球面映射与其 6 次极小极大 atan 近似 | `Engine/Shaders/Private/MonteCarlo.ush:159-173`（正向）、`:178-199+`（逆向） | `EquiAreaSphericalMapping(UV)`、`InverseEquiAreaSphericalMapping(Direction)` | **reference-only** | 正向：`UV=2UV-1; D=1-(abs(u)+abs(v)); R=1-abs(D); Phi=(PI/4)*((abs(v)-abs(u))/R+1)`（R==0 取 0 避免 0/0）；`F=R*sqrt(2-R^2)`；返回 `(F*sign(u)*abs(cos Phi), F*sign(v)*abs(sin Phi), sign(D)*(1-R^2))`；逆向 `x=min(abs(x),abs(y))/(max(abs(x),abs(y))+2^-64)` 后接 7 项 6 次极小极大多项式近似 `atan(x)*2/pi` | 只要未来做探针/球面方向分箱（光照缓存、方向性剔除、方向性阴影），就需要无极点奇异、面积均匀的 2D↔3D 映射；除法奇点都有显式 epsilon 防护 |
| SA-R17 | 探针空间间接纹理 + 自由链表分配器 + BRDF 自适应四叉树追踪瓦片 | `Engine/Shaders/Private/Lumen/LumenRadianceCache.usf:84-127, 233-296, 296-305, 340-380, 890-940` | `RadianceProbeIndirectionTexture`、`RWProbeFreeListAllocator/RWProbeFreeList/RWProbeLastUsedFrame`、`FRadianceProbeClipmap`、`WriteDispatchIndirectArgs`、`PackTraceTileInfo` | **reference-only** | 世界坐标→clipmap 层→底部角探针坐标→`IndirectionTextureCoord=BottomCornerProbeCoord+int3(ClipmapIndex*Resolution,0,0)`→取 8 角探针索引；细化判据 `PDF=max(dot(SH3(BRDF),DirectionSH),0)>阈值` 才对瓦片四分；dispatch 参数由 GPU 在上一 pass 用 `WriteDispatchIndirectArgs` 写好，CPU 不读回 | 这是"不用 BVH 的空间加速"的另一种工业答案：3D clipmap 只存间接索引、探针槽位用自由链表 + last-used-frame 做 LRU、工作项用间接参数链式驱动；对任何 GI/光照缓存比树更合适 |

### 3.3.4 Maho 值得保留的架构亮点

1. **真正的纯机制 ABI**：全部跨 DLL 类型平凡可拷贝并有 `static_assert` 兜底（`ISpatialAccel.h:121-127, 183-185`），服务通过 header-only 的 `GetService<>` 匿名解析（`:261-264`），插件对设备零假设、可在无 RHI 的 CLI 进程装载（`SpatialAccelModule.cpp:1-15, 254-256`）。UE 的 Chaos 为此付出虚接口 + `FChaosArchive` + UObject 周边生态的代价，Maho 这条路更干净，不要退回 UE 式重型抽象。
2. **单一布局 + 单一 GLSL 真相源**：64 B 节点与 `offsetof` 断言把"CPU 写、GPU 读"的错位风险压到零；消费者是字符串拼接而非复制片段（`GPUDrivenShaders.h:1704-1719`），从机制上排除三份实现漂移——比 UE 许多手写 struct/ush 对齐的做法更严格。
3. **构建确定性被显式设计**：稳定两趟划分而非 `std::partition`、tie-break 固定为轴序与 bin 序、LBVH 用 `(code,id)` 全序（`BvhBuilder.h:434-471, 709-719`），这是 UE 明确不保证的（ParallelFor + 哈希容器）。
4. **空树/单叶树是一等公民**（`BvhBuilder.h:293-307`），查询与 refit 都有专门分支，避免"叶带编码与内部索引不可区分"这个常见坑。
5. **refit 的"先占 preorder 槽位 → 子索引必大于父"不变量**（`BvhBuilder.h:497-499, 785-803`）让原地 O(N) 无栈 refit 成立，是非常优雅的设计；新增增量路径不应破坏它，可作为紧凑路径保留。
6. **查询 const、零分配、可并发**（仅输出向量由调用方持有），并有 `FSpatialQueryStats` 把"真的剪枝了"变成可断言事实（`ISpatialAccel.h:81-91`；`BvhBuilder.h:917-1006`）——这种可观测性在 UE 侧要靠 CSV 埋点才有。
7. **GPU 侧账本用 `(Index,Generation)` 合成 key**（`SpatialAccelModule.cpp:40-45, 165-173`），RHI 回收句柄后陈旧条目自动失效，是很务实的防御。
8. **消费者侧 late-bound 回退**（`GetSpatialAccel()` 为 nullptr 时零成本退回平铺路径，`GPUDrivenModule.cpp:3060-3068, 3118-3128`）保证机制可插拔，这条红线务必保持。

## 3.4 VirtualTexture

### 3.4.1 Maho 当前真实实现画像

**审计文件（Maho，3 个主文件 + 3 个契约核对文件）**

| 文件 | 行数 | 角色 |
|---|---|---|
| `Plugins/VirtualTexture/Public/VirtualTexture/IVirtualTexture.h` | 425 | 句柄/配置/反馈字/采样片段/provider 契约 |
| `Plugins/VirtualTexture/Public/VirtualTexture/VirtualTextureCodec.h` | 601 | `.mvtex` 容器编解码与结构证明 |
| `Plugins/VirtualTexture/Private/VirtualTextureModule.cpp` | 1761 | 模块生命周期 + 流送泵 + 3 pass |
| `Plugins/VirtualTexture/CMakeLists.txt` | 45 | 依赖红线 |
| `Plugins/RHI/Public/RHI/IRHI.h` | — | 上传/回读语义核对 |
| `Plugins/Render/Public/Render/IRender.h` | — | RDG/pass 契约核对 |
| `Plugins/Common/VFS/Public/VFS/IVFS.h` | — | `ReadFileRange` 同步语义核对 |

**UE 5.6 审计文件（33 个）**

```text
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureShared.h
Engine/Source/Runtime/Renderer/Private/VT/UniqueRequestList.h
Engine/Source/Runtime/Renderer/Private/VT/UniquePageList.h
Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.h
Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp
Engine/Source/Runtime/Renderer/Private/VT/TexturePageMap.h
Engine/Source/Runtime/Renderer/Private/VT/TexturePageMap.cpp
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureAllocator.h
Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.h
Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.cpp
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSpace.h
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSpace.cpp
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.h
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedback.cpp
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedbackResource.cpp
Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureProducer.h
Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp
Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureRender.cpp
Engine/Source/Runtime/Renderer/Private/VT/AllocatedVirtualTexture.h
Engine/Source/Runtime/Renderer/Private/VT/AllocatedVirtualTexture.cpp
Engine/Source/Runtime/Renderer/Public/VT/RuntimeVirtualTextureRender.h
Engine/Source/Runtime/RenderCore/Public/VirtualTexturing.h
Engine/Source/Runtime/Engine/Private/VT/VirtualTextureUploadCache.h
Engine/Source/Runtime/Engine/Private/VT/VirtualTextureUploadCache.cpp
Engine/Source/Runtime/Engine/Private/VT/VirtualTextureTranscodeCache.h
Engine/Source/Runtime/Engine/Private/VT/VirtualTextureScalability.cpp
Engine/Source/Runtime/Engine/Classes/VT/VirtualTexturePoolConfig.h
Engine/Source/Runtime/Engine/Public/VT/RuntimeVirtualTextureEnum.h
Engine/Shaders/Private/VirtualTextureCommon.ush
Engine/Shaders/Private/PageTableUpdate.usf
Engine/Shaders/Private/VirtualTextureMaterial.ush
Engine/Shaders/Private/VirtualTextureCompress.usf
```

**实现画像（单物理池 + 每纹理多 mip 页表 + 持久映射反馈环）**

1. **VRAM**：Initialize 一次性分配 `PhysicalTilesX*PhysicalTilesY` 个 136×136 RGBA8 图块组成的 atlas（每层一张，`MakeAtlasDesc` 硬编码 RGBA8/`MipLevels=1`，`VirtualTextureModule.cpp:525-537`）；每张注册纹理一张 `R32_UInt` 多 mip 页表；条目 bit0-11=图块 X、12-23=图块 Y、24-30=常驻 mip、bit31 恒 1（`:82-87`）。
2. **CPU 阴影是唯一真相**：任何驻留变化都触发 `RebuildPageTable` 全量重建整条链，未驻留页写入"最近驻留祖先"的 tile 坐标，于是 shader 的 `texelFetch` 永远有效、无需 fallback 分支（`:1302-1343`）。
3. **流送泵**：`DrainFeedback` 每帧对 `Adv.Slot` 的反馈环做一次 `ReadbackBuffer`（invalidate+memcpy，无 staging 无 `WaitIdle`）→ 解码 `VtId|Mip|PageY|PageX` → 合并 CPU 请求 → `ResolvePendingPages` 在预算内分配物理槽（LRU 只驱逐非 root）→ 重建脏页表 → 录 3 个 pass（Update/Bake/Publish），图块经 `CopyBufferToTexture` 进 atlas（`:1077-1231, 1389-1716`）。
4. **反馈**：shader 在"想要 mip 但拿到更粗 mip"时对 `uFeedback[0]` 做一次 `atomicAdd` 写 32 bit 请求，环容量 256（`IVirtualTexture.h:411-420, 82`）。
5. **格式**：`.mvtex = 64 B 头 + 32 B/条目 tile directory + 每页 73984 B（136×136 RGBA8，固定偏移）payload`；解析器做 magic/version/几何/链长/tile 数/payload 长度/无重复/无空洞/顺序无重叠的全量结构证明（`VirtualTextureCodec.h:399-585`）。
6. **"永不黑洞"由构造保证**：root mip 永久驻留 + 页表预写最近驻留祖先（`VirtualTextureModule.cpp:869-881, 1302-1343`）+ shader 侧 `Valid` 恒 1（`IVirtualTexture.h:355-363`）。

**关键量化事实**

| 指标 | 数值 | 证据 |
|---|---|---|
| 图块 | 136×136 RGBA8 = 73984 B | `IVirtualTexture.h:60-61`；`VirtualTextureCodec.h:261-262` |
| 池上限 | 32×32=1024 页 → 4352² RGBA8 = 75 MB/层 | `IVirtualTexture.h:79`；`VirtualTextureModule.cpp:469-470` |
| 页表条目 | `X:12 Y:12 Mip:7 Valid:1`（X/Y 实际只用 5 bit） | `VirtualTextureModule.cpp:82-87` |
| 反馈容量 | 256 条，溢出静默丢弃 | `IVirtualTexture.h:82, 412-420` |
| staging | `16*73984 + 8*87380 ≈ 1.88 MB/slot` × 16 slot ≈ 30 MB 常驻 | `VirtualTextureModule.cpp:72-73` |
| 页表最坏重建 | 16384²×8 mip ≈ 167k 次随机访存/纹理 | `:1302-1343` |

### 3.4.2 与 UE 5.6 的差距清单（17 项）

| ID | 级别 | 差距 | Maho 证据 | UE 5.6 源码证据 | 影响 | 加固方案 |
|---|---|---|---|---|---|---|
| VT-01 | **P0-Critical** | 反馈洪水：逐像素 `atomicAdd` 同一计数器，无抖动/无去重/无计数权重，环仅 256 条且溢出静默丢弃 | `IVirtualTexture.h:412-420`：`const uint Slot=atomicAdd(uFeedback[0],1u); if (Slot<RequestCapacity) { uFeedback[1u+Slot]=VTPackPageRequest(...); }`——只要该像素页未驻留，每个着色像素都对同一个 uint 做全局原子加；`KVTMaxFeedbackRequests=256`（`:82`），越界直接丢弃且不计数；写侧无抖动、无屏幕空间降采样、无按页累计计数 | `Engine/Shaders/Private/VirtualTextureCommon.ush:61-78`：先 tile 化 `PixelTilePos=SvPosition.xy&FeedbackViewParams.x`、`PixelTileIndex=(PixelTilePos.y<<Shift)+PixelTilePos.x`，`[branch] if (PixelTileIndex==FeedbackViewParams.z)` 才写（16×16 块每帧只出一个请求=1/256 像素）；`VirtualTextureFeedbackResource.cpp:1112-1126` 低差异抖动序列；`:1085-1092` 用 `ceil(Viewport/TileSize)^2*OverdrawFactor` 定容量（Overdraw=2，`:26-32`）；`:786-796/:861-971` GPU 哈希表与压缩（CompactionFactor=16，`:77-83`），把逐像素请求变成"唯一页 + 计数" | 1920×1080 全屏缺页约 200 万次同地址原子，把所有 VT 采样线程串行化在一条 cacheline（RDNA 上可吃 3–8 ms）；且 256 条环几帧内打满，之后所有请求被丢弃——恰是相机快速移动、最需要预取的时刻 | ① 抖动直接移植：CPU 每帧算 `JitterOffset`（ReverseBits + ReverseMortonCode2，纯整数）塞 push constant，GLSL 只加 3 行 `ivec2 TilePos=ivec2(gl_FragCoord.xy)&Mask; uint TileIndex=(TilePos.y<<Shift)+TilePos.x; if(TileIndex==JitterOffset){...}`；② 环容量 256→4096，新增 `uFeedbackOverflow` 计数器并断言恒 0；③ 再上 GPU 压缩：hash 表 2×compacted（负载因子 0.5，`&(Size-1)`），空槽键 0，输出交错 `[page,count]`。验收：`Overflow==0 && LostPages==0`；1080p 全屏缺页 GPU 时间增量 < 0.15 ms；同一相机路径页收敛帧数 ≤ UE 基线 1.2× |
| VT-02 | **P0-Critical** | SVT 图块在 RDG 执行体内同步阻塞读盘：每页 73984 B，无异步 IO、无转码、无批量上传 | `VirtualTextureModule.cpp:1572-1595`：在 `VirtualTexture.Update` 的 execute lambda 里逐页 `Vfs->ReadFileRange(Upload.VirtualPath,Upload.FileOffset,KVTTileBytes,TileBytes)`，紧接 `Rhi->UploadBuffer(...)`；`IVFS::ReadFileRange`（`Plugins/Common/VFS/Public/VFS/IVFS.h:105-109`）是同步、整块、无优先级、无队列接口——命令列表录制线程会被磁盘 IO 阻塞 | `Engine/Source/Runtime/Engine/Private/VT/VirtualTextureTranscodeCache.h:67-92`：`SubmitTask(RHICmdList,UploadCache,Key,ProducerHandle,Params,Prerequisites)` 返回 `FVTTranscodeTileHandle`，配 `IsTaskFinished/WaitTaskFinished/AcquireTaskResult/GetTaskEvent/GatherProducePageDataTasks`，解码转码挂在 `FGraphEvent` 上异步执行；`VirtualTextureUploadCache.h:159-186` 租约式暂存；`.cpp:550-630` 一批图块合并成单个 RDG Copy pass 逐块 `UpdateFromBufferTexture2D`；`:50-62` `r.VT.MaxUploadMemory=64MB`、`r.VT.MaxUploadRequests=2000` | 单页 73984 B 未压缩，8 页/帧=592 KB/帧约 35 MB/s 裸盘读；机械盘/网络盘一次 seek 5–15 ms 即顶穿一帧；UE 侧 SVT 走异步 IO + 异步转码 + 单 pass 批量上传，BC 压缩把单页压到 8–16 KB（1/5–1/9 IO） | ① IO 移出 execute：新增 `FVTUploadQueue`，Setup 之前（或专用 IO 线程）提交 `ReadFileRange`，用任务句柄表登记 `{VtIndex,PageIndex,Slot,Buffer}`；execute 只做已完成的 memcpy；② staging 改按 (格式,图块尺寸) 分池的租约分配器（对齐 UE 的 6/12/14 bit 句柄位域，`VirtualTextureUploadCache.h:88-101`），延迟归还（`ReleaseDelayFrames=2`）；③ 上异步转码：`.mvtex v2` 存 BC1/BC5/BC7 块，GPU compute 解到图块（对齐 `VirtualTextureCompress.usf`）；④ 单 pass 批量提交，消除 pass 间屏障。验收：`GetBlockingUploadCount/ReadbackCount` 连续稳态帧不变；最坏帧 CPU 录制增量 < 0.3 ms；IO 队列深度 > 1 |
| VT-03 | **P0-Critical** | 页表全量重建 + 全链重传：缺 painter/masked 矩形增量与 GPU 光栅化写入 | `VirtualTextureModule.cpp:1302-1343` `RebuildPageTable`：三重循环 `Mip×Y×X`，对每页再向父级遍历祖先（最坏约 167 481 次内层迭代/纹理），只要任一页驻留状态变化就重建整链；`:1494-1528` 把整链（最多 87 380 B）memcpy 进 staging；`:1617-1640` 逐 mip 发 `CopyBufferToTexture`（最多 8 次）；触发点 `bTableDirty` 在流送稳态几乎每帧为真（`:1214, 1294`） | `Engine/Source/Runtime/Renderer/Private/VT/TexturePageMap.cpp:471-534` `ExpandPageTableUpdatePainters`：用"按 `(vAddress\|vLevel<<24)` 排序的键数组 + `EqualRange` 二分"把一个更新展开为该页及其所有未映射后代的矩形列表（画家算法），只写受影响矩形；`:545+` 带洞的 masked 版本（四叉树顺序拆分）；`VirtualTextureSpace.cpp:494-575` 用一次 VS 光栅化写页表：`QuadsPerInstance=8`、`DrawIndexedPrimitive(...,32,0,2*8,ceil(NumUpdates/8))`，按层选 `CW_RED/GREEN/BLUE/ALPHA` 写掩码；`PageTableUpdate.usf:21-84` `vSize=1u<<vLogSize`、`vCorner=vPage+vSize*CornerOffset`——一条更新即一个 `2^vLogSize` 见方矩形，天然覆盖后代 | 16384² 虚拟纹理=21845 页/8 mip，最坏重建约 167k 次随机访存（Page 数组 262 KB 溢出 L2），单纹理 0.3–0.8 ms；8 张同时变化约 2.5–6 ms/帧，全落在 Setup 阶段。UE 增量成本与"变化页数"成正比而非"虚拟纹理总页数" | ① 短期不改 GPU 路径：驻留/驱逐时只把 `{mip,x,y}` 压进 `DirtyPages`，重建只处理这些页及其祖先链（`O(k*mips)`），上传只 memcpy 脏页偏移范围；② 中期对齐 UE：页表条目改为可位域解析的 `vLevel \| pPageX<<4 \| pPageY<<(4+C)`，传输体改为 `{vAddress:24,vLevel:8,pTile:16}` 紧密数组，一次 instanced quad 光栅化写入（Vulkan/GLSL450 等价：`gl_InstanceIndex` 取更新索引、`gl_VertexIndex>>2` 取 quad、`vCorner=vPage+(1<<vLogSize)*corner`，配合 `VkPipelineColorBlendAttachmentState::colorWriteMask` 逐层选择）；③ 验收：稳态每页表纹理一个 pass，单帧矩形数≈新驻留页数×1.3；全量脏 vs 8 页脏耗时比 < 50× |
| VT-04 | **P1-High** | 反馈 `VtId` 只有 8 bit 而 `NextVtId` 单调 32 位递增：第 256 次注册后所有 GPU 反馈永久失效 | `IVirtualTexture.h:366-370` `VTPackPageRequest` 把 `VtId` 压到 bit24..31（`(VtId&0xFFu)<<24`）；`VirtualTextureModule.cpp:90-93` 解码取 8 bit；`:903` `Record.VtId=NextVtId++`，`NextVtId` 只在 Initialize 重置为 1（`:484`），注册/注销不回收；`:1102-1105` `if (VtId==0u) continue;`，`:1109-1116` 用解码出的 8 bit 与 32 位 `Record.VtId` 全等比较——第 256 次注册 `VtId=256` 打包为 0 被当空槽；257 打包为 1 与任何存活纹理都不匹配，两者都静默丢弃 | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.cpp:1690-1698` 反馈字解码为 `ID=PageEncoded>>28`（4 bit SpaceID）后先查 `GetSpace(ID)`，再用 `AllocatedVT->GetFrameAllocated()>FrameRequested` 过滤（`:1778-1782`）——UE 用"ID + 分配帧号"双重校验防 id 复用/回绕；`VirtualTextureCommon.ush:365-373` 的 `ShiftedPageTableID` 也是复用每帧稳定的小空间 ID，而非单调句柄 | 长会话必然跨过 256 次注册（关卡流送、反复开关面板、多次 PIE）；一旦跨过，GPU 反馈彻底失效且无任何报错——表现为虚拟纹理永远停在最粗 root mip、再也不细化，`Stats.FeedbackRequests` 归零。这是最难现场定位的一类缺陷 | ① 反馈字改放 `VtIndex`（0..7，与 `Textures[]` 同域）+ 4 bit `Generation`（每次注册 +1，回绕跳过 0）；CPU 校验快照世代不匹配即丢弃并计 `StaleFeedback`；② 最省事止损：`VtId=NextVtId++&0xFF`，在 255 时拒绝新注册并明确日志，保证 8 bit 域内不回绕；③ 回归：连续注册/注销 1024 次后 `Stats.FeedbackRequests>0` 且页表出现非 root 的 `ResidentMip`；④ 顺手把 PageX/PageY 的 10 bit 与 Mip 的 4 bit 提为常量，`static_assert` 与 `KMaxVirtualEdge/KVTPageSize` 对齐（当前 `0x3FF` 隐含 ≤1024 页/轴却无断言保护） |
| VT-05 | **P1-High** | CPU 请求在预算截断处被静默丢弃，与注释承诺的"下一帧再到达"相反 | `VirtualTextureModule.cpp:1169-1180` `ResolvePendingPages`：`if (ResolvedPages.size()>=Budget) { break; }`，注释写"the rest stays requested and arrives next frame"；但 `:1077-1080` `DrainFeedback` 开头即 `PendingPages.clear(); ResolvedPages.clear();`——未处理项下一帧被直接清空；`:1144-1149` 的 `CpuRequests` 被 swap 走也不保留 | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSystem.h:295-298`：`ContinuousUpdateTilesToProduce / MappedTilesToProduce / TransientCollectedTilesToProduce` 都是跨帧存活的 `TSet` 成员；`VirtualTextureSystem.cpp:2311-2322` 在 Begin 阶段消费 `MappedTilesToProduce` 并把未消费的塞回 `TransientCollectedTilesToProduce` 再合并；预算是在 `UniqueRequestList.h:379-501` `SortRequests` 里对持久列表截断，被截断请求下一帧重新参与排序，而非消失 | RVT 一次画笔编辑（`MarkRegionDirty` 覆盖 N 页）只有前 `MaxPagesUploadedPerFrame`（默认 8）页重烤，其余永久保持旧内容——除非该页恰被 GPU 反馈再次命中；地形/贴花 RVT 会出现"刷了一片，只有左上角 8 块更新"，重启后消失，极难复现。预取（`RequestPage` 扇形预热）同样只能生效 8 页 | ① 引入跨帧持久队列 `std::vector<FPendingPage> Overflow`（按 `(VtIndex,PageIndex)` 排序后二分去重，替掉 `:1064-1073` 的线性 O(n²)），`ResolvePendingPages` 只从队首取 Budget 个，剩余 erase 到下一帧；② `MarkRegionDirty` 的超大矩形（>budget*4）直接推持久队列并置 `bHighPriority`（脏页优先于 GPU 反馈）；③ Stats 增 `DeferredPages` 并进 `GetStats()`；回归：一次覆盖 500 页后 `RvtBakedPages` 在 `ceil(500/budget)+2` 帧内达到 500；④ 顺带把 `PendingPages` 线性去重换成 sort+unique，避免一次入队 21845 条时的 O(N²) |
| VT-06 | **P1-High** | Shader 侧完全没有 LOD 选择：mip 是入参，无各向异性、无三线性、无随机抖动、无地址模式 | `IVirtualTexture.h:372-422`：`VTSampleVirtualTexture(vec2 VirtualUV, uint RequestedMip, uint VtId, uint RequestCapacity)`——函数体内没有一次 `log2/dFdx`；采样只做单次 `texture()`（atlas 无 mip 链，隐式 LOD 无效）；缺页过渡无三线性；越界只用 clamp 到页表范围，无 wrap/mirror | `VirtualTextureCommon.ush:131-156` `MipLevelAniso2D`（`px=dot(dUVdx,dUVdx)`、`py=dot(dUVdy,dUVdy)`、`MinLevel=0.5*log2(max(min(px,py),1e-20))`、`MaxLevel=0.5*log2(max(max(px,py),1e-20))`、`Level=MaxLevel-min(MaxLevel-MinLevel,MaxAnisoLog2)`）；`:262-291` `TextureComputeVirtualMipLevel` 叠加 `GlobalVirtualTextureMipBias` 与 `InterleavedGradientNoise` 抖动并保留 `MipLevelFrac`；`:345-363` 手工三线性（额外 fetch `vLevel+1` 页表，按 `View.FrameNumber&1` 交替请求两个 mip）；`:844-859` `lerp(Sample1,Sample2,MipLevelFrac)`；`:103-129` 三种地址模式，clamp 上界用 `1-1/65536` 防 `uint(UV*SizeInPages)` 溢出页表一页 | 没有导数驱动 LOD，消费方必须自算 mip；一旦算错（按世界尺度近似导数、忘记乘虚拟分辨率）就永远请求 mip0 导致每帧缺页、收敛不了；或永远请求最粗 mip 导致全屏糊。单 mip 采样在缺页过渡时明显跳变（popping），无地址模式意味着自平铺地形/细节纹理在页缝处直接错位（Wrap 只在 cook 的 border 里支持，`VirtualTextureCodec.h:331-341`，运行期不支持） | ① 增重载 `VTSampleVirtualTextureAutoLOD(vec2 UV,float MipBias,uint VtId,uint Cap)`：内部 `dFdx/dFdy` 后原样套 `MipLevelAniso2D` 公式（含 `1e-20` epsilon，即 UE 的 NaN 修复）；GLSL450 用 `textureQueryLevels` 夹 `MaxMip`；② 加 `MipBias` 与 `InterleavedGradientNoise(gl_FragCoord.xy,FrameMod8)` 抖动（幅度 1.0），配合 `MipLevelFrac` 做两 mip 手工三线性（第二次页表 fetch 用 `min(Mip+1,MaxMip)`）；③ 地址模式：算完导数后对 UV 施加 wrap=`frac`/mirror=`1-abs(frac(v/2)*2-1)`/clamp 上界 `1-1/65536`；④ 验收：绕轴旋转的 16K 地形 `RequestedMip` 随距离单调；缺页过渡帧间 L1 差 < 2%；wrap 平铺图页缝 PSNR > 45 dB |
| VT-07 | **P1-High** | LRU 只有"最老帧号"一条判据：无驻留调节器、无页锁定、无 `PageFreeThreshold` 迟滞 | `VirtualTextureModule.cpp:1233-1268` `AcquireSlot`：线性扫空槽，满了线性扫全槽找 `LastUsedFrame` 最小的非 root 槽；`:1270-1300` `EvictSlot` 只清驻留标志。没有"页被多少像素需要"的权重、没有 locking、没有剔除阈值（同帧刚用过的页与 100 帧没用过的页只差一个整数比较），Stats 无可见页数/驻留率 | `TexturePagePool.cpp:204-216` `AnyFreeAvailable(Frame,FreeThreshold)` 用 `PageFrame+FreeThreshold<Frame` 做迟滞（`r.VT.PageFreeThreshold=15`，`VirtualTextureScalability.cpp:74-80`）；`:276-312` `Alloc` 的 LRU 键是 `(Frame<<4)+(Local_vLevel&0xf)` 装进 `FBinaryHeap<uint32,uint16>`（O(log n) 取最旧，同帧内优先淘汰更细 mip、保住祖先）；`:334-347` `Lock/Unlock`；`VirtualTexturePhysicalSpace.cpp:259-303` 是完整驻留率比例调节器：`bias+=0.2*(VisibleResidency-0.95)`、clamp `[0,4]`，locked 驻留 >0.65 时强制归零，产出 `GetResidencyMipMapBias()` 经 `View.GlobalVirtualTextureMipBias[group]` 回到 shader；`:21-55` 是全部 cvar 与默认值 | 没有调节器，池子过订阅后只有随机驱逐→该页下帧又缺→再驱逐别的页，形成驱逐震荡（thrash）：纹理大面积闪烁、`EvictedPages` 暴涨而 `ResidentPages` 不涨。没有迟滞阈值，一个只被单帧采样的页会顶掉正在用的页。没有锁定，无法表达"这几页是 UI/常驻地表" | ① `PhysicalSlots` 空闲管理改二分堆，键 `(LastUsedFrame<<4)\|(ResidentMip&0xF)`；`AcquireSlot` 加 `if (VictimFrame+PageFreeThreshold>=FrameCounter) return KInvalid`（阈值 15）；② 加 `bLocked` 到 `FVirtualPage/FPhysicalSlot`，`AcquireSlot` 跳过 locked 与 root，暴露 `LockPage/UnlockPage`；③ 上驻留调节器：每帧算 `VisibleResidency=近15帧被引用页数/池容量`，按比例式积分产出 GlobalVT `MipBias`，经 push constant 加到 shader `MipBias`；`GetStats` 增 `VisiblePages/MipBias/OversubscribedFrames`；④ 验收：池容量只够 50% 工作集、相机推进 300 帧，`MipBias` 稳定后 `EvictedPages` 增速 < 5/帧，帧间差 < 3%，`MipBias` 收敛且不震荡 |
| VT-08 | **P1-High** | 反馈只有裸请求数组：无哈希压缩、无自适应容量、无丢失统计、无延迟可观测性 | `VirtualTextureModule.cpp:1077-1141`：`ReadbackBuffer` 拿回 1028 B，读 word0 计数、按 `min(Count,256)` 逐条解码，完全不去重（同一页被 200 个像素请求就解码 200 次、`EnqueuePage` 再线性去重 200 次）；越界部分丢弃且不计数；Stats 只有累计条数 `FeedbackRequests`，无丢失/唯一页数/反馈延迟 | `VirtualTextureFeedbackResource.cpp:786-796` 定尺寸（`CompactedStride=2` 交错 page/count、`HashTableSize=2*CompactedBufferSize`、`WrapMask=Size-1`）；`:861-971` 三段 GPU pass（间接 args → `BuildFeedbackHashTableCS` → `FCompactFeedbackHashTableCS` → 回读）；`:1085-1102` 容量公式与 `RoundUpToPowerOfTwo(Clamp(size/16,16,16k))`；`:193-204` 自适应扩容（`MaxAdaptiveExpansionFactor=8`、`ShrinkHysteresisFrames=90`）；`VirtualTextureFeedback.cpp:9-14` `FeedbackLatency=3`；`:119-128` 队列满丢最旧并 `INC_DWORD_STAT(STAT_VirtualTexture_LostFeedback)`；`:240-245` LostPage 统计；`:307` `NumPending<Latency?1:MaxTransfers` 防振荡映射 | 没有 count 权重，"被 2000 像素需要"与"被 1 像素需要"优先级完全等价，预算分配等于随机；没有压缩，回读量与缺页像素数成正比而非唯一页数，1080p 全屏缺页时环瞬间打满；没有丢失统计，溢出永远不可观测 | ① 压缩第一阶段（CPU）：回读原始数组后用开放寻址哈希 group-by（`MurmurFinalize32(page)&(Size-1)`，线性探测；`UniquePageList.h:26-36,54-84` 的 16k/8k 配置可照搬），产出 `{page,count}`，count 直接进优先级；② 第二阶段（GPU）：两次 compute（建表+压缩）+ `vkCmdDispatchIndirect`，indirect args 由一个 1-thread compute 从 `buffer[0]` 生成；③ 自适应容量：读回 `BufferWriteCount`，溢出则翻倍（上限 8× base），连续 90 帧低于 base 才缩回；④ 新增统计并纳入回归：`FeedbackLostPages/UniquePages/FeedbackLatencyFrames/CompactionRatio`；⑤ 验收：1080p 全屏缺页回读量 ≤ 2 KB，`LostPages==0`，收敛速度不低于 UE 基线 |
| VT-09 | **P1-High** | 多层（albedo/normal/ORM）是桩：codec 只允许 `LayerCount==1`，SVT 把同一份字节复制进所有层，RVT 只烤 layer 0 | `VirtualTextureModule.cpp:1599-1614`：`for (Layer<LayerCount) { Atlas=GetRHITexture(AtlasGraphs[Layer]); List.CopyBufferToTexture(Staging,Atlas,Region,Upload.StagingOffset); }`——同一 staging 偏移、同一份字节写进每一层；`VirtualTextureCodec.h:436` `if (LayerCount!=1u ...) return false;`；`:1645-1675` RVT bake pass 只 `WriteTexture(AtlasGraphs[0])` 且只把 layer 0 交给 provider；配置却允许 `LayerCount` 到 3（`IVirtualTexture.h:73, 143-144`） | `Engine/Source/Runtime/RenderCore/Public/VirtualTexturing.h:59` `VIRTUALTEXTURE_SPACE_MAXLAYERS=8`、`:381` `LayersPerPageTableTexture=4`（一个 uint4 页表纹素承载 4 层）；`VirtualTextureSpace.h:50-62` `GetNumPageTableTextures()=ceil(Layers/4)`；`VirtualTexturePhysicalSpace.cpp:151-208` 每层独立格式 + sRGB/线性双 SRV；`AllocatedVirtualTexture.h:100-110` 每层独立 `PhysicalTextureIndex` 与 `FallbackColorPerTextureLayer`；`VirtualTextureCommon.ush:786-790` `IsValid(result,LayerIndex)` 逐层判有效、`:793-812` 逐层算物理 UV | 最能误导使用者的缺陷：`LayerCount=3` 配置成功、`GetPhysicalAtlasTexture(1/2)` 返回有效句柄、provider 被调用——但法线/ORM 层里装的是 albedo 的拷贝。任何依赖多层 RVT 的材质（地形、贴花、植被）都会静默产出错误结果，且无断言无日志 | ① 立刻止血：Initialize 里 `LayerCount>1` 且 `source=StreamingFile` 直接拒绝并明确日志；② 页表按层打包：改 `R32G32B32A32_UINT`（或按需 `R32G32_UINT`），每分量一层，shader 用 `texelFetch(...)[Layer]`；③ `.mvtex v2`：目录项带 `LayerMask`，payload 按层分块；`BuildVirtualTextureBytes` 的 `LayerCount` 放宽到 4；④ provider 接口加 `LayerIndex`，bake pass 按层写不同 atlas；⑤ 验收：三层 RVT 读回 atlas 三层像素互不相同；shader 采样 Layer=1 与 provider 写入一致（±1 LSB） |
| VT-10 | **P1-High** | RVT 烘焙放在 Setup 阶段：无"场景就绪/生产者饱和"状态机，读到的必然是上一帧场景数据 | `VirtualTextureModule.cpp:249-252` `GetStage() -> ERenderFeatureStage::Setup`；`:1645-1675` bake pass 在同一 Setup 阶段把 `OnBakeVirtualPage` 交给 provider，此时本帧场景绘制尚未录制完成；`IVirtualTexture.h:196-226` 的 provider 契约只有 `CommandList/Atlas/DstOffset/Page*`，没有任何"场景就绪/本帧可用"信号或返回值 | `RuntimeVirtualTextureProducer.cpp:273-289`：`RequestPageData` 在 `Finalizer.IsReady()` 为假时返回 `EVTRequestPageStatus::Saturated`，注释明确"需要 GPU Scene 是最新的"；`:134-218` `RenderFinalize` 把页面渲染推迟到 scene render 之后；`VirtualTextureSystem.h:225-232` `EUpdatePhase{Begin,End}` + `:3114+` `EndUpdate` 让 RVT 生产落在场景渲染之后并由 `FinalizeRequests` 收尾；`:3074-3091` 还有"只有确认本帧有 GPU 反馈可重填时才 flush 脏 RVT"的门控 | 任何需要读本帧场景数据（高度图、GBuffer、SDF、GPU Scene 实例）的 RVT 都差一帧，快速移动相机时撕裂/滞后；更糟的是没有 `Saturated` 概念，当依赖资源本帧不可用（首帧、PIE 切换、场景重建）时无法优雅推迟，只能烤出错数据。这决定当前 RVT 只能做无场景依赖的过程化烘焙，做不了真正的地形 splatting RVT | ① 接口加状态：`OnBakeVirtualPage` 返回 `{Produced,Deferred,Saturated}`；`Saturated` 的页退回持久队列（配合 VT-05），Stats 记 `RvtSaturatedPages`；② 把 bake pass 从 Setup 移到场景绘制之后的独立 feature（PostScene 或等价），`VirtualTexture.Publish` 相应后移；页表更新仍在 Setup（保证本帧采样有效），只有 RVT 内容生产后移——与 UE 的 Begin/End 双阶段同构；③ 加 `bSceneReady` 门控（由 Render 服务提供，等价 `IsSceneReadyToRender`）；④ 验收：provider 读本帧 SSAO/高度缓冲的调试视图与直接读缓冲一致（帧内一致性）；首帧只产生 Saturated 之外的烘焙 |
| VT-11 | **P1-High** | 只有 RGBA8：无块压缩、无格式变体、无 sRGB/线性双视图，显存与带宽是 UE 的 4–8× | `VirtualTextureModule.cpp:525-537` `MakeAtlasDesc` 硬编码 `ERHIFormat::R8G8B8A8_UNorm`、`MipLevels=1`；`IVirtualTexture.h:60-61` `KVTTileBytes=136*136*4=73984`；`.mvtex` payload 固定 73984 B（`VirtualTextureCodec.h:261-262, 452-453`）；没有格式枚举、没有 BC/ASTC 路径、没有块压缩数据直接进 atlas 的 Storage 别名 | `VirtualTexturePhysicalSpace.cpp:121-136` `GetUnorderedAccessViewFormat`：块压缩格式在 `GRHISupportsUAVFormatAliasing` 时返回 `GetBlockCompressedFormatUAVAliasFormat`，注释"allows us to compress runtime data directly to the physical texture"；`:151-208` 每层独立 `EPixelFormat` + sRGB/线性两套 SRV；`VirtualTextureCompress.usf:14-63` 一整套 ASTC/ETC/ASTC_LOW_QUALITY/PACK_RG32_RGBA16 排列；`VirtualTextureCommon.ush:932-940` YCoCg-in-BC3 解包、`:963-973` BC5 法线、`:975-979` 16bit 高度、`:982-986` BGR565 | 136² RGBA8=73984 B/页；同页 128² BC1=8192 B、BC5/BC7=16384 B。显存 4–9×、IO 4–9×、采样带宽 4–8×。32×32 图块的 RGBA8 atlas 单层 75 MB、三层 226 MB，目标平台直接不可接受；BC1 三层只需 56 MB | ① 格式抽象：`FVirtualTextureConfig` 增 `LayerFormats`（BC1/BC3/BC5/BC7/RGBA8），atlas 按 (格式,图块尺寸) 分池（UE 的 pool-per-format）；② `.mvtex v2` payload 存块压缩（块行跨度 `ceil(136/4)*blockBytes`，136 非 4 倍数需按 34 个块行处理——UE 物理 pitch 也是 136，同样按块处理）；③ 采样端用 UE 的四个解包函数作为采样片段可选尾部；④ 若 Vulkan 缺 `VK_EXT_image_view_format`（UAV 别名），走 UE legacy path：先解压到临时 RGBA8 再 `vkCmdCopyImage`；⑤ 验收：三层 16K 显存 ≤ 60 MB；同等视觉质量下 VT 采样带宽降 ≥ 3×；`.mvtex` 体积缩 ≥ 4× |
| VT-12 | **P1-High** | 单一预算混用 SVT 与 RVT，且默认值比 UE 激进 4×（8 vs RVT 2 / SVT 32） | `IVirtualTexture.h:137-141` `MaxPagesUploadedPerFrame=8`（注释：SVT tiles + RVT bakes together）；`VirtualTextureModule.cpp:471-472` clamp 到 `KMaxPageUploadsPerFrame=16`（`:58`）；`ResolvePendingPages` 用一个 Budget 同时卡两条路径（`:1171-1176`） | `VirtualTextureScalability.cpp:20-41`：`r.VT.MaxUploadsPerFrame=2`（游戏内非流式/RVT 默认仅 2 页/帧）、`r.VT.MaxUploadsPerFrame.Streaming=32`、`r.VT.MaxTilesProducedPerFrame=32`；Editor 另给 32（`:12-17`）；`VirtualTextureSystem.cpp:2324-2342` 明确"流式页与运行时生成页用独立预算，因为性能特征完全不同；SVT 预算应该高，好让 IO 尽早发起"，`bUseCombinedLimit=MaxSVTPageUploads==0` 是兼容旧行为特例；`:2344-2356` 剩余 RVT 预算才给 continuous update | RVT 一页=一次完整场景绘制（视锥/材质/阴影），8 页/帧几乎必然打穿帧预算（UE 只敢给 2）；反过来 SVT 一页=memcpy+copy，8 页太少导致大纹理收敛要几十帧（UE 给 32）。同一个数字无法同时服务两种成本模型 | ① 拆成 `MaxStreamingPagesPerFrame`（默认 32）与 `MaxRvtPagesPerFrame`（默认 2），加 `MaxRvtPagesPerFrameInEditor`（默认 8）；② `ResolvePendingPages` 分两条预算通道：先花 RVT（贵、影响画面主体）、再花 SVT（便宜、可提前发 IO）；③ 加 `MaxPagesProducedPerFrame`（默认 32）作为"已驻留页重烤"第三通道（对应 UE continuous update，默认 1）；④ 验收：地形 RVT 4K 下帧时间 P99/P50 < 1.3；SVT 加载 16K 纹理到 90% 覆盖 ≤ 40 帧 |
| VT-13 | **P1-High** | 跨线程数据竞争：`RequestPage/MarkRegionDirty` 在任意线程读 `Textures[]`，与帧线程注册/注销无同步 | `IVirtualTexture.h:232-238` 明确"RequestPage 与 MarkRegionDirty may be called from any thread"；`VirtualTextureModule.cpp:988-1002` 与 `:1013-1042` 在不加锁情况下遍历 `Textures[Index]`、读 `bLive/VtId/MipWidth/MipHeight/MipCount` 并调用 `PageIndexOf`；`RegisterVirtualTexture` 在 `:914` `Textures[Index]=std::move(Record)`（整体赋值，含多个 vector 成员）、`UnregisterVirtualTexture` 在 `:970` `Record=FVirtualTextureRecord{}`。`RequestLock` 只保护 `CpuRequests` 的 push，不保护读侧 | `VirtualTextureSystem.h:253` 用 mutable `UE::FRecursiveMutex Mutex` 保护整个系统，`:2996-2998` `CallPendingCallbacks` 直接 `TScopeLock`；`TexturePagePool.h:31` 单独暴露 `FCriticalSection& GetLock()`；`VirtualTextureSystem.cpp:1631-1667` `AddPageUpdate` 采用"能 TryLock 就批量刷、满了才阻塞"的无停顿加锁策略 | `Textures[Index]=std::move(Record)` 会让 vector 的 data/size/capacity 在无同步下被读到撕裂值——`MipWidth[MipLevel]` 用旧 size 配新 data 指针即越界读；最坏崩溃，最常见是偶发 `PageIndex==KInvalidIndex` 而静默丢弃请求。只在多线程流送 + 频繁注册时偶发，几乎无法在产品期定位 | ① 注册表与每纹理数据分离：`Textures[]` 改 `std::shared_ptr<const FVirtualTextureRecord>` + `std::atomic<std::shared_ptr>`（C++20）或 `atomic<Generation>` + RCU 延迟回收，读侧只读不可变快照；② 最小改动：`RequestPage/MarkRegionDirty` 只把 `{VtId,PageX,PageY,Mip}` 原始参数压进锁内 `CpuRequests`，解析全部推迟到 `DrainFeedback` 的帧线程，跨线程只碰 POD；③ 用 `-fsanitize=thread` 跑"8 线程随机 RequestPage + 主线程反复注册/注销"压力用例；④ 验收：TSAN 零报告；压力用例 10 分钟无崩溃、无请求丢失 |
| VT-14 | **P2-Medium** | 脏区域不向上失效祖先页：coarse fallback 在编辑后长期陈旧 | `VirtualTextureModule.cpp:1006-1047` `MarkRegionDirty` 只把 `(Min..Max)` 矩形内该 mip 的页压进 `CpuRequests`；`ResolvePendingPages` 对驻留页原地重烤（`:1197-1204`）不触碰页表。若该页随后被驱逐，`RebuildPageTable`（`:1322-1338`）会回退到祖先，而祖先从未重烤 | `VirtualTextureSystem.cpp:477-535` `FlushCache(ProducerHandle,SpaceID,TextureRegion,MaxLevelToEvict,MaxAgeToKeepMapped,InvalidatePriority)` 带 `MaxLevelToEvict` 与 `MaxAgeToKeepMapped`；`TexturePagePool.cpp:126-184` `EvictPages(...,OutDirtyMapped)`：被驱逐页进 `OutDirtyMapped` 重新排队重烤，且 `:156-173` 里"locked 页不驱逐但加入 dirty 输出""可见页不驱逐但加入 dirty 输出"——把失效与重烤做成闭环；`r.VT.RVT.DirtyPagesKeptMappedFrames=8`（`VirtualTextureScalability.cpp:82-86`）控制多久后从"原地更新"转为"解映射" | RVT 编辑后近处（驻留页）立刻正确，一旦相机拉远/走开再回来，看到的粗 mip 是编辑前的旧地貌。玩家感知为"地形改了但远处还是老样子" | ① `MarkRegionDirty` 对矩形内每页额外把 `mip+1` 的祖先（`AncestorX=X>>1`）标脏并逐级上推到 root（每页 ≤8 次操作）；② 驱逐时（`EvictSlot`）把该页加入 `DirtyRvtPages` 队列，下帧按预算重烤（UE `OutDirtyMapped` 语义）；③ 加 `KeepDirtyPageMappedFrames=8`：8 帧内的脏页不驱逐，直接原地更新；④ 验收：连续 10 次画笔编辑后相机绕一圈回来，任意 mip 采样与最后一次全量重烤结果逐像素一致 |
| VT-15 | **P2-Medium** | 无地址模式（wrap/mirror）：自平铺纹理页缝错位，cook 期 Wrap 只在 border 内生效 | `IVirtualTexture.h:384-385` 只用 `clamp(ivec2(floor(...)),0,TableSize-1)`；采样 UV 不做任何 wrap/mirror；`VirtualTextureCodec.h:331-341` 的 `Wrap` 只用于生成 4 px 保护带的像素复制，运行期采样越界仍按 clamp 处理 | `VirtualTextureCommon.ush:103-129` 定义 `VTADDRESSMODE_CLAMP/WRAP/MIRROR` 与 `ApplyAddressMode`，并给出 clamp 上界必须是 `1-1/65536` 的原因（否则 `uint(UV*SizeInPages)` 会溢出页表边界一页）；`:451` `UV=ApplyAddressMode(UV,AddressU,AddressV)` 在算完导数之后施加；`:113-118` 注释解释"夹到 1.0 会让 uint 转换多一页"这个经典坑 | 地形/水面/细节图这类自平铺虚拟纹理在 128 像素页边界出现 1–2 像素错位或拉丝；且因为 border 里已是 wrap 数据，错误方向是"重复了错误邻居"而非黑色，更难察觉 | 把 `ApplyAddressMode` 三行函数原样搬进 `KVirtualTextureSampleGlsl`，`FVirtualTextureDesc` 增 `AddressU/AddressV` 两个枚举走 push constant；clamp 上界用 `1-1/65536`，且必须在 mip 计算之后调用。验收：512² 平铺纹理 wrap 采样，4 条页缝两侧 8 像素 PSNR > 45 dB |
| VT-16 | **P2-Medium** | 反馈回读无显式 fence/纪元校验，正确性依赖宿主"帧末等待提交任务"的隐式契约 | `VirtualTextureModule.cpp:1086-1093` 直接 `RHI->ReadbackBuffer(FeedbackBuffers[Slot],Words)`，注释断言"this slot's fence has been waited"，但插件自己不持 fence、不 poll、不校验；`Plugins/RHI/Public/RHI/IRHI.h:1001-1002` 明确警告"The caller owns the completion guarantee: the GPU work that filled Buffer must have finished (WaitIdle, or a slot fence boundary)" | `VirtualTextureFeedback.cpp:23-73` 独立的 `FFeedbackGPUFencePool`（每 slot 一个 fence，Allocate/Write/Poll）；`:167-178` `CanMap` 只在 fence poll 成功时允许 map；`:196-218` `Map` 逐个 poll 并从队首连续取；`:119-128` 队列满时丢弃最旧并计数 | 当前实现在 Maho 现有宿主里成立（宿主帧末 `Wait(GetLastSubmitTaskHandle())`），但这是未被接口表达的隐式契约：任何人调大 `GetFramesInFlight` 或改动 RDG slot 回收时机，就会读到未完成反馈（计数为 0 或半写），且没有任何断言会响 | ① IRHI 引入显式 `FRHIFence`（或复用 slot timeline semaphore），VT 在提交反馈环写入那帧记 `Fence[Slot]`，`DrainFeedback` 前 Poll 失败则跳过本帧并计 `DeferredDrains`（绝不阻塞）；② 反馈环头部加 `uint32 Epoch`（每次清环 +1），CPU 读到 `Epoch!=期望` 即判定撕裂并丢弃本帧；③ 用 `IRHI::GetBlockingReadbackCount()`（`IRHI.h:1124-1126`）做稳态 120 帧不增长回归断言；④ 把 slot 契约写进 `IVirtualTextureService` 公开注释（当前只在 .cpp 实现注释里） |
| VT-17 | **P3-Low** | 位宽与硬上限的浪费/不一致：12-bit 图块坐标配 32 tiles/轴、staging 预留 1.8 MB/slot、图块复制到所有层 | `IVirtualTexture.h:79` `KVTMaxPhysicalTilesPerAxis=32` 但注释声称"12 bits per axis 是位布局硬上限"——实际只用 5 bit（`VirtualTextureModule.cpp:469-470` clamp）；`:72-73` `KStagingBytes=16*73984+8*87380` 约 1.88 MB/slot，×16 slot 约 30 MB 常驻 host-visible（页表区几乎总空闲，按最大值预留）；`:1599-1614` 同一份图块字节被复制到 `LayerCount` 个 atlas | `Engine/Source/Runtime/RenderCore/Public/VirtualTexturing.h:62-64` `LOG2_MAX_PAGETABLE_SIZE=12` / `MAX=4096` / `MIN=32`；`VirtualTexturePhysicalSpace.h:116-117` 用"图块数 ≤64 才允许 16-bit 页表"把位宽与容量显式绑定；`PageTableUpdate.usf:67-72` `PageCoordinateBitCount=USE_16BIT?6:8`；`VirtualTextureShared.h:10-27` 图块坐标压 16 bit（8+8）；`:58-86` 通用"优先级+索引"64 bit 打包并配 `checkfSlow`；`VirtualTextureUploadCache.h:88-101` 句柄位域 6/12/14 且配 static 上限 | 不是正确性缺陷，但限制池规模（32²=1024 页=4352² RGBA8=75 MB/层，无法再涨）、浪费 6+6 bit 页表空间（本可在 32 bit 内塞 4 层或更多位）、以及 30 MB 常驻映射内存 | ① 页表位宽由容量推导而非硬编码：`constexpr Bits=CeilLog2(KVTMaxPhysicalTilesPerAxis)`，`static_assert(Bits*2+MipBits+1<=32)`；放开到 256 tiles/轴时按 UE 的 16/32 bit 双格式切换（≤64 tiles 用 16 bit 省一半页表带宽）；② staging 按需增长（初始 1/8，超水位再 double），页表区按 `TotalPages*4` 实际需求而非 87380 预留；③ `KVTMaxFeedbackRequests/KVTMaxVirtualTextures` 提为能力查询派生值；④ 验收：池容量提到 64²/轴后页表仍单纹素/层；host 可见内存峰值降 ≥60% |

### 3.4.3 可复用 UE 5.6 数学/算法移植清单（18 项）

| 编号 | 算法 | UE 路径:行号 | 符号 | 复用级别 | 关键公式 / trick | 剥离 UE 耦合的落地方式 |
|---|---|---|---|---|---|---|
| VT-R01 | 各向异性虚拟纹理 Mip 选择（含 NaN 防护 epsilon） | `Engine/Shaders/Private/VirtualTextureCommon.ush:131-156` | `MipLevel2D`、`MipLevelAniso2D`、`MaxAnisoLog2`、`px=dot(dUVdx,dUVdx)`、`py=dot(dUVdy,dUVdy)`、`Epsilon=1e-20` | **direct-port** | `px=dot(dUVdx,dUVdx); py=dot(dUVdy,dUVdy); MinLevel=0.5*log2(max(min(px,py),1e-20)); MaxLevel=0.5*log2(max(max(px,py),1e-20)); Level=MaxLevel-min(MaxLevel-MinLevel,MaxAnisoLog2)`；各向同性时退化为经典 `0.5*log2(max(px,py))` | Maho 采样片段根本没有 LOD 计算，这是最大的画质与收敛缺陷；纯数学、无 UE 类型，可逐行移植到 GLSL 450。两个 log2 都夹 epsilon（UE 源码标注为 VT 采样 NaN 补丁） |
| VT-R02 | 低差异反馈抖动序列（ReverseBits + Morton，每帧只采 1/N² 像素） | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedbackResource.cpp:1112-1126`；`VirtualTextureCommon.ush:61-78` | `SampleVirtualTextureFeedbackSequence`、`ReverseBits`、`ReverseMortonCode2`、`TileSizeLog2`、`SequenceSize`、`VirtualTextureFeedbackMask/Shift/JitterOffset` | **direct-port** | `SequenceSize=TileSize^2; PixelIndex=Frame mod SequenceSize; PixelAddress=ReverseBits(PixelIndex)>>(32-2*TileSizeLog2); X=ReverseMortonCode2(PixelAddress); Y=ReverseMortonCode2(PixelAddress>>1); Index=X+Y*TileSize`；shader `TilePos=ivec2(gl_FragCoord)&Mask; TileIndex=(TilePos.y<<Shift)+TilePos.x; if(TileIndex==JitterOffset) write` | 把"每像素一次全局 atomicAdd"降到"每 16×16 块每帧一次"——最小改动最大收益；纯整数，CPU 算好塞 push constant，shader 只加 4 行。bit-reversal 把帧序号变成 (X,Y) 上二分式低差异序列，N² 帧恰好遍历整块一次 |
| VT-R03 | 反馈缓冲区容量公式 + 幂二对齐 + 自适应扩缩 | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedbackResource.cpp:1085-1102, 193-204` | `GetVirtualTextureFeedbackBufferSize`、`GetVirtualTextureCompactedFeedbackBufferSize`、`OverdrawFactor`、`CompactionFactor`、`MaxAdaptiveExpansionFactor`、`ShrinkHysteresisFrames` | **direct-port** | `ScaledExtent=ceil(Viewport/TileSize); Size=X*Y*max(Overdraw,1); Compacted=RoundUpToPowerOfTwo(Clamp(Size/16,16,16*1024)); HashTableSize=2*Compacted; WrapMask=HashTableSize-1`；溢出翻倍（≤8× base），连续 90 帧低于 base 才缩 | Maho 把环容量写死 256（`KVTMaxFeedbackRequests`），既不随分辨率扩展也不会缩；这段给出可直接抄的容量公式与哈希表尺寸关系（负载因子 0.5 + 2 的幂即可用 `&` 代替 `%`） |
| VT-R04 | GPU 反馈哈希压缩（间接 dispatch → 建表 → 压缩成 page/count 对） | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedbackResource.cpp:786-796, 821-971` | `BuildFeedbackHashTableIndirectArgsCS`、`FBuildFeedbackHashTableCS`、`FCompactFeedbackHashTableCS`、`RWHashTableKeys`、`HashTableElementIndices`、`HashTableElementCounts`、`bPageAndCount` | **adapt-interface** | `buffer[0]` 是计数；indirect args=`ceil(Count/GroupSize)`，由 1-thread compute 生成；键=page id，空槽=0（必须先 Clear 为 0）；冲突用 `& WrapMask` 线性探测；压缩输出交错 `[page,count]`，count 封顶 `0xFFFF` | Maho 完全不去重，同一页被 N 个像素请求就解码 N 次；压缩后回读量与"唯一页数"而非"缺页像素数"成正比，并顺带产出每页 count 作为优先级权重。先建表再压缩，两段 pass 之间不需要回读 |
| VT-R05 | 页表条目位域打包（vLevel 低 4 位 + 6/8 bit 图块坐标 + 4 层/纹素） | `Engine/Shaders/Private/PageTableUpdate.usf:67-84`；`VirtualTextureCommon.ush:159-208, 786-812`；`AllocatedVirtualTexture.cpp:486-549` | `PageCoordinateBitCount`、`bPageTableExtraBits`、`VTUniform_Unpack`、`VTPageTableUniform_Unpack`、`VTComputePhysicalUVs`、`GetPackedPageTableUniform`、`GetPackedUniform` | **direct-port** | `Page=vLevel \| (pPageX<<4) \| (pPageY<<(4+6 或 4+8))`；有效判据 `(Packed>>4)!=0`（0 表示未映射，故 pAddress=0 保留不用）；`UVScale=(4096>>vLevel)/4096=2^-vLevel`；`vPageFrac=frac(UV*UVScale)`；`pUV=pPage*pPageSize+vPageFrac*vPageSize+vPageBorderSize` | Maho 条目 `X:12\|Y:12\|Mip:7\|Valid:1`（32 tiles 只用 5 bit，浪费 14 bit），且一层一纹理；UE 布局让一个 uint 承载一层、一个 uint4 承载 4 层，并把 vLevel 放最低位以便 `>>4` 同时判有效与取值 |
| VT-R06 | 页表增量更新：排序键 + 二分 EqualRange 的 painter/masked 矩形展开 | `Engine/Source/Runtime/Renderer/Private/VT/TexturePageMap.cpp:8-20, 373-435, 462-534` | `EncodeSortKey`、`DecodeSortKey`、`LowerBound`、`UpperBound`、`EqualRange`、`ExpandPageTableUpdatePainters`、`ExpandPageTableUpdateMasked`、`FPageTableUpdate` | **adapt-interface** | `Key=vAddress\|(vLevel<<24)`（24 bit 摩尔地址 + 8 bit 级别）；`Mask=~0u<<(vDimensions*vLogSize)`；对 `vLogSize` 更新，从 `Mip=vLogSize` 递减到 0，每次 `EqualRange(0,SearchRange,EncodeSortKey(Mip,vAddress),~0u<<(dim*vLogSize))` 找"同一祖先前缀下所有已映射后代"，叠加（画家）或挖洞（masked 四叉树）；`SearchRange` 单调收缩，整体 `O(N_dirty log N)` | 把"全量 `O(TotalPages*mips)` 重建"改成"`O(脏页数 log N)` + 只写受影响矩形"的核心算法，正是 Maho 最痛的性能点 |
| VT-R07 | 解映射时的祖先回填（O(1) 摩尔地址上取父） | `Engine/Source/Runtime/Renderer/Private/VT/TexturePageMap.cpp:80-95, 113-141`；`TexturePagePool.cpp:244-258` | `FindNearestPageIndex`、`UnmapPage`、`bMapAncestorPage`、`FindNearestPageAddress`、`vAddress &= ~0u<<(vDimensions*vLogSize)` | **direct-port** | 上升一级：`vLogSize++` 后 `vAddress &= ~0u<<(vDimensions*vLogSize)`；摩尔地址上升一级等价 `vAddress>>=2`（2D 每轴 1 bit，共 2 bit） | Maho 的"最近驻留祖先"靠遍历 21845 页 + 逐级 shift（`RebuildPageTable` 内层循环）；UE 在解映射时立即回填祖先条目，运行期永远 O(1)。祖先查找最多 MaxLevel 步、每步两条位运算，无除法/取模 |
| VT-R08 | LRU 键打包：`(Frame<<4)\|vLevel` 装进二分堆 + `PageFreeThreshold` 迟滞 | `Engine/Source/Runtime/Renderer/Private/VT/TexturePagePool.cpp:204-216, 276-347`；`VirtualTextureScalability.cpp:74-80` | `FBinaryHeap<uint32,uint16> FreeHeap`、`AnyFreeAvailable`、`Alloc`、`UpdateUsage`、`Unlock`、`GetNumVisiblePages`、`PageFreeThreshold=15` | **direct-port** | `Key=(Frame<<4)\|(Local_vLevel&0xf)`（源码注释：Keys include vLevel to help prevent parent before child ordering）；`FreeHeap.Top()` 即最旧页；迟滞 `return PageFrame+FreeThreshold<Frame`（`PageFrame=Key>>4`），阈值 15 帧 | Maho 每分配一个物理槽都线性扫 1024 个槽找最老，且没有迟滞；这个 32 bit 键把"帧号 + mip 级别"压进一个整数，O(log n) 取最旧，同帧内优先淘汰更细 mip（保住祖先） |
| VT-R09 | 驻留率比例调节器（用 mip bias 反向压制过订阅） | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTexturePhysicalSpace.cpp:21-55, 259-303`；`VirtualTextureCommon.ush:253-291` | `ResidencyMipMapBias`、`VisiblePageResidency`、`LockedPageResidency`、`UpperBound=0.95`、`LowerBound=0.95`、`AdjustmentRate=0.2`、`MaxMipMapBias=4`、`LockedUpperBound=0.65`、`GetGlobalVirtualTextureMipBias` | **direct-port** | `if (bias>0 && vis<0.95) bias-=0.2*(0.95-vis); else if (vis>0.95) bias+=0.2*(vis-0.95); bias=clamp(bias,0,4); if (lockedResidency>0.65) bias=0`；产出作为 `View.GlobalVirtualTextureMipBias[group]` 加到 shader `MipBias` | UE VT 里唯一一个"闭环"控制器：池子过订阅时不硬驱逐，而是让 shader 主动请求更粗 mip，从源头降低工作集；Maho 完全没有，只能靠驱逐震荡。locked 页不受 bias 影响，所以 locked 占比过高时强制归零 |
| VT-R10 | 请求优先级打包（一个 uint64 同时排序 locked/streaming/生产者/失效/页权重） | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureShared.h:55-123`；`UniqueRequestList.h:379-501` | `TVTTilePriorityAndIndex`、`FVTRequestPriority`、`FVTRequestPriorityAndIndex`、`SortRequests`、`PagePriority=Count*(1+Local_vLevel)` | **direct-port** | `SortablePackedValue=Index\|(Priority.PackedValue<<16)`，`operator<` 反向比较（大者在前）；Priority 位域自低到高：`PagePriority:32` → `Invalidate:1` → `Producer:3` → `Streaming:1` → `Locked:1`；`PagePriority=Count*(1+Local_vLevel)`（被更多像素需要且 mip 更粗的页优先） | Maho 的待处理页是无序 vector，预算截断等于随机丢弃；UE 用一个 uint64 就把 6 个维度排好序，一次 `Algo::Sort` 即得优先级，`Index` 在低位不干扰排序 |
| VT-R11 | 页表更新的 GPU 光栅化写入（8 quad/instance + 逐层 color write mask） | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureSpace.cpp:494-575`；`PageTableUpdate.usf:21-110` | `TPageTableUpdateVS`、`FirstUpdate`、`NumUpdates`、`QuadsPerInstance=8`、`GQuadIndexBuffer`、`CW_RED/GREEN/BLUE/ALPHA`、`PageTableUpdatePS_1/2/4` | **adapt-interface** | `UpdateIndex=FirstUpdate+InstanceID*8+(VertexID>>2)`；`vSize=1<<vLogSize`；`CornerOffset=(VertexID&1,(VertexID>>1)&1)`；`vCorner=vPage+vSize*CornerOffset`；`OutPosition=(vCorner/PageTableSize)*float2(2,-2)+float2(-1,1)`；`DrawIndexedPrimitive(QuadIndexBuffer,0,0,32,0,2*8,ceil(NumUpdates/8))` | Maho 用 CPU memcpy + `vkCmdCopyBufferToImage` 上传整条链；UE 用一次 instanced 光栅化把"矩形列表"按层写进页表：更新数与其覆盖面积解耦，且天然按 mip 分批；逐层 colorWriteMask 代替"一层一张页表纹理" |
| VT-R12 | 异步上传缓存（租约式 staging + 单 pass 批量 `UpdateFromBufferTexture2D`） | `Engine/Source/Runtime/Engine/Private/VT/VirtualTextureUploadCache.h:51-153, 219-230`；`.cpp:50-62, 550-630` | `EVTUploadType{StagingTexture,StagingCopy,PersistentBuffer}`、`FVTUploadTileAllocator`、`FHandle{FormatIndex:6,StagingBufferIndex:12,TileIndex:14}`、`NUM_STAGING_TEXTURES=3`、`PrepareTileForUpload`、`SubmitTile`、`UpdateFromBufferTexture2D`、`MaxUploadMemory=64MB`、`MaxUploadRequests=2000` | **adapt-interface** | 句柄位域 6/12/14（格式 64 种、暂存块 4096 个、每块 16384 tile），一个 uint32 定位任意 tile 的 CPU/GPU 地址；每个 (格式,图块尺寸) 池配 3 张 staging 纹理轮流用，避免与在飞帧冲突；提交时把整个 pool 的 pending 折叠成一个 RDG Copy pass，逐 tile `UpdateFromBufferTexture2D(tex,0,Region(...),stride,buf,offset)`；`SubmitSkipBorderSize` 允许 SVT 跳过已烤好的保护带，只传内部（省 12% 带宽） | Maho 是"每页一次 memcpy + 每页每层一次 copy"，无租约、无批量、无内存预算；这套 API 形状可直接映射到 Vulkan（`vkCmdUpdateBuffer`/`vkCmdCopyBufferToImage` 批量） |
| VT-R13 | 请求去重哈希表（开放寻址 + 计数合并，无堆分配） | `Engine/Source/Runtime/Renderer/Private/VT/UniquePageList.h:26-84`；`UniqueRequestList.h:190-259` | `FUniquePageList`、`HashSize=16384`、`MaxUniquePages=8192`、`MurmurFinalize32`、`FUniqueRequestList::AddLoadRequest`、`TStaticHashTable<1024,4096>` | **direct-port** | `HashIndex=MurmurFinalize32(Page)&(HashSize-1)`；`while(true){ uint32 i=HashIndices[HashIndex]; if (i==0xffff) {新槽} else if (Pages[i]==Page) { Counts[i]=min(Counts[i]+Count,0xffff); break; } HashIndex=(HashIndex+1)&(HashSize-1); }`；`HashIndices` 初始化为 `0xff`（不是 0），空槽判定与"下标 0"解耦；容量固定 2 的幂、永不 rehash | Maho 用线性扫描对 `PendingPages` 去重（O(n²)），一次 21845 页的 `MarkRegionDirty` 会退化成 4.8 亿次比较；这个结构固定容量、零分配、线性探测，完全适配纯插件架构 |
| VT-R14 | 虚拟地址空间分配器（四叉树块 + 部分空闲对齐级别） | `Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureAllocator.h:104-180` | `FAddressBlock`、`EBlockState`、`PartiallyFreeMipDepth=4`、`FPartiallyFreeMip`、`SubdivideBlock`、`ComputeFreeMip`、`LinkFreeList/UnlinkFreeList` | **reference-only** | 块地址 `vAddress:24+vLogSize:4`，四叉树父子关系用 `Parent/FirstChild/FirstSibling/NextSibling` 索引；`FAddressBlock(Block,Offset,Dimensions)` 用 `vAddress+(Offset<<(Dimensions*Block.vLogSize))` 生成子块；部分空闲列表按"可容纳的对齐级别"分 4 档（1×1/2×2/4×4/8×8），避免每次分配递归到叶子 | Maho 每张虚拟纹理独占一整块页表，不需要共享地址空间分配器；但要做"多张 VT 共用一张页表"（UE 的做法，也是页表纹理数量从 N 降到 1 的关键）就必须有这套四叉树分配。P3 阶段参考，不要现在移植 |
| VT-R15 | 颜色/法线/高度数据的打包与解包（YCoCg-BC3、BC5 法线、16 bit 高度、BGR565） | `Engine/Shaders/Private/VirtualTextureCommon.ush:932-999` | `VirtualTextureUnpackBaseColorYCoCg`、`VirtualTextureUnpackNormalBC3/BC5/BC5BC1/BGR565`、`VirtualTextureUnpackHeight`、`VirtualTextureUnpackBaseColorSRGB`、`UnpackHeightScaleBias` | **direct-port** | YCoCg：`Y=a; Scale=1/((255/8)*b+1); Co=(r-128/255)*Scale; Cg=(g-128/255)*Scale; rgb=(Y+Co-Cg,Y+Cg,Y-Co-Cg)`；法线：`n.xy=packed.xy*(255/127)-1; n.z=sqrt(saturate(1-dot(n.xy,n.xy)))*sign`；高度：`h=r*scale+bias`（硬编码 range）；BGR565 位域解包 | Maho 的 RVT 只有 RGBA8 单格式，任何法线/高度层都会被截断成 UNorm8；这些函数是配套"上 BC 压缩"时直接可用的解包端，全部无分支纯算术 |
| VT-R16 | RVT 页批渲染的 UV/边界推导（摩尔坐标 → UVRange + UVBorder + DestRect） | `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp:134-218`；`RuntimeVirtualTextureRender.h:21` | `FRenderPageDesc`、`UVRange`、`UVBorder`、`DestRect`、`MaxRenderPageBatch=8`、`MaxTextureLayers=3`、`DivisorX/Y` | **adapt-interface** | `X=ReverseMortonCode2_64(vAddress); Y=ReverseMortonCode2_64(vAddress>>1); DivisorX=BlockWidthInTiles/(1<<vLevel); UV=(X/DivisorX,Y/DivisorY); UVSize=(1/DivisorX,1/DivisorY); UVBorder=UVSize*(TileBorderSize/TileSize); UVRange=[UV-UVBorder,UV+UVSize+UVBorder]; DestRect=(pPageLocation*(TileSize+2*Border),+TileSize+2*Border)` | Maho 的 RVT provider 只拿到 `PageX/PageY/Mip`，边界与 UV 全靠 provider 自己算——每个 provider 都可能算错（尤其 border 与 mip 缩放）。UE 把这一步固化，provider 只负责画；`UVRange` 比页本身大一圈 border，保证双线性在页缝处有真数据 |
| VT-R17 | RVT 生产者饱和/就绪状态机（Saturated 让页面生产优雅推迟） | `Engine/Source/Runtime/Renderer/Private/VT/RuntimeVirtualTextureProducer.cpp:273-289`；`VirtualTextureSystem.h:225-232` | `FVTRequestPageResult{Handle,Status}`、`EVTRequestPageStatus{Available,Pending,Saturated,Invalid}`、`EUpdatePhase{Begin,End}`、`IsReady` | **adapt-interface** | `RequestPageData` 先判 `Finalizer.IsReady()`：假 → `Saturated`（不消耗预算、不占物理页、下帧重试）；真 → `Available`（分配物理页 → 交给 `Finalizer` 批渲染 → `EndUpdate` 时 `Finalize`）；`Saturated` 与 `Pending` 的区别是"生产者现在根本不能工作"vs"数据还在 IO 路上" | Maho 的 bake 回调没有返回值，无法表达"本帧做不了"；加上这三种状态后，RVT 才能依赖本帧场景数据而不出错帧 |
| VT-R18 | 摩尔序虚拟地址与 24 bit 地址压缩（每轴 `<<1` 交错，层级 `>>2` 上升） | `Engine/Source/Runtime/Renderer/Private/VT/TexturePageMap.h:16-29`；`VirtualTextureSystem.cpp:1697-1706` | `FTexturePage{vAddress:24,vLogSize:8}`、`FMath::MortonCode2`、`FMath::ReverseMortonCode2`、`vPageX<<vLevel` | **direct-port** | `vAddress=MortonCode2(X)\|(MortonCode2(Y)<<1)`；`X=ReverseMortonCode2(vAddress)`、`Y=ReverseMortonCode2(vAddress>>1)`；升一级 `vAddress>>=2`；24 bit 可表示 4096×4096 页；shader 反馈的是"相对该 mip 的页坐标"，CPU 用 `vPageX=(packed&0xfff)<<vLevel` 还原到 mip0（`VirtualTextureSystem.cpp:1702-1703`） | Maho 用 row-major 页索引 + `MipOffset/MipWidth` 数组做寻址，每层都要查表、非方阵要 `min()` 夹取；摩尔序把"按级上升"变成一条 `>>2`，且 LOD 无关的地址复用天然成立 |

### 3.4.4 Maho 值得保留的架构亮点

1. **纯值类型契约**（`IVirtualTexture.h:7-16, 91-98, 129-192`）：句柄而非对象、无 UObject/无 std 所有权跨界，`dumpbin /DEPENDENTS` 只有 `MahoCore+CRT+KERNEL32`（`CMakeLists.txt:14-22`）。这条工业界很少有人守住，务必保住——UE 的 VT 接口（30+ 虚函数 + `TRefCountPtr` + `EPixelFormat`）正是因为它做不到而无法脱离引擎复用。
2. **"永不黑洞"的结构性保证**：root mip 永久驻留 + 页表预写最近驻留祖先（`VirtualTextureModule.cpp:869-881, 1302-1343`）+ shader 侧 `Valid` 恒 1（`IVirtualTexture.h:355-363`）。UE 用"locked 页 + OnUnmap 时回填祖先"达到同样效果，但依赖运行期状态；Maho 是构造性保证，首帧就正确，这点更优，重构时不要退化。
3. **`.mvtex` 的结构证明**（`VirtualTextureCodec.h:399-585`）：magic/version/几何/链长/tile 数/payload 长度/无重复/无空洞/偏移严格递增且不重叠——`Coverage` 数组逐页覆盖证明（`:507-582`）比大多数引擎的容器校验都严格，直接给"恶意/损坏归档不可能让 streamer 拿到越界偏移"这个强不变量。
4. **零阻塞设计意图 + 可观测计数器**（`VirtualTextureModule.cpp:14-17, 1086-1091`；`IRHI.h:1120-1126`）：所有上传走 `CpuToGpu` 持久映射、所有回读走 mapped invalidate+memcpy，并有 `GetBlockingUploadCount/GetBlockingReadbackCount` 可断言。这个"可被回归测试钉住的性能契约"很成熟，UE 侧反而靠 stat 与人工看。
5. **布局所有权交给 frame graph**（`VirtualTextureModule.cpp:18-22, 1677-1715`）：插件自己不发 `Transition`，用 Publish pass 的 WRITE claim 把外部消费者排序在后。这是把 Vulkan layout 地狱封装掉的正解，比"每个 pass 自己 transition"稳。
6. **每帧预算 + 统计块作为一等公民**（`IVirtualTexture.h:173-192`）：`StreamedInPages/EvictedPages/RvtBakedPages/FeedbackRequests` 每个字段都被注释成"可断言的回归观察量"，这个习惯要保留（本报告所有验收断言都建立在此之上）。
7. **文档即契约**：文件头把"为什么是这样"写清楚（例如 `IVirtualTexture.h:18-28` 一段话讲完整个架构），在后续重构/多人协作时的价值远超代码本身；UE 对应位置只有零散注释。
8. **页表 clamp 处理非方阵 mip**（`VirtualTextureModule.cpp:1327-1328` 的 `min(X>>Shift,CoverageX-1)`）：16384×4096 这类非方阵在最后几级 mip 会出现 `MipWidth` 与 `>>Shift` 不一致，Maho 显式夹取了；这点比"假设 2 的幂方阵"的实现更稳，重写时别丢。

## 3.5 NanoMesh

### 3.5.1 Maho 当前真实实现画像

**审计文件（Maho，11 个）**

| 文件 | 角色 |
|---|---|
| `Plugins/NanoMesh/Public/NanoMesh/INanoMesh.h` | 簇/组/资产/服务契约、常量、CPU 孪生声明 |
| `Plugins/NanoMesh/Public/NanoMesh/NanoMeshCodec.h` | `.masset` v2 编解码与结构证明 |
| `Plugins/NanoMesh/Private/NanoMeshBuilder.h` | Cluster-LOD DAG 构建器（Morton/分块/分组/简化/误差/页表） |
| `Plugins/NanoMesh/Private/NanoMeshModule.cpp` | 模块与 Build 服务 |
| `Plugins/NanoMesh/CMakeLists.txt` | 依赖红线 |
| `Plugins/GPUDriven/Public/GPUDriven/IGPUDriven.h` | 消费侧 ABI、量化顶点、统计 |
| `Plugins/GPUDriven/Public/GPUDriven/IGPUDrivenStage.h` | 阶段契约 |
| `Plugins/GPUDriven/Public/GPUDriven/Hzb.h` | HZB CPU 参考实现与不变量 |
| `Plugins/GPUDriven/Private/GPUDrivenInternal.h` | 80 B range、流式资产、页池 |
| `Plugins/GPUDriven/Private/GPUDrivenShaders.h` | cull/HZB/VisBuffer/反馈 GLSL |
| `Plugins/GPUDriven/Private/GPUDrivenModule.cpp` | 注册、上传、两阶段剔除、流式泵 |

**UE 5.6 审计文件（31 个）**

```text
Engine/Source/Developer/NaniteBuilder/Private/Cluster.h
Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp
Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.cpp
Engine/Source/Developer/NaniteBuilder/Private/ClusterDAG.h
Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.h
Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.cpp
Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp
Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.cpp
Engine/Source/Developer/MeshSimplifier/Private/MeshSimplify.h
Engine/Source/Developer/MeshSimplifier/Private/Quadric.h
Engine/Source/Developer/MeshSimplifier/Private/Quadric.cpp
Engine/Source/Runtime/Engine/Public/Rendering/NaniteStreamingManager.h
Engine/Source/Runtime/Engine/Public/Rendering/NaniteResources.h
Engine/Source/Runtime/Engine/Private/Rendering/NaniteStreamingManager.cpp
Engine/Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp
Engine/Source/Runtime/Renderer/Private/Nanite/NaniteShared.h
Engine/Source/Runtime/Renderer/Private/Nanite/NaniteFeedback.cpp
Engine/Source/Runtime/Core/Public/Math/Sphere.h
Engine/Source/Runtime/Core/Private/Math/Sphere.cpp
Engine/Shaders/Shared/NaniteDefinitions.h
Engine/Shaders/Private/Nanite/NaniteDataDecode.ush
Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf
Engine/Shaders/Private/Nanite/NaniteCullingCommon.ush
Engine/Shaders/Private/Nanite/NaniteHZBCull.ush
Engine/Shaders/Private/Nanite/NaniteRasterizer.ush
Engine/Shaders/Private/Nanite/NaniteRasterizer.usf
Engine/Shaders/Private/Nanite/NaniteRasterizationCommon.ush
Engine/Shaders/Private/Nanite/NaniteHierarchyTraversal.ush
Engine/Shaders/Private/Nanite/NaniteHierarchyTraversalCommon.ush
Engine/Shaders/Private/Nanite/NaniteStreaming.ush
Engine/Shaders/Private/Nanite/NaniteStreaming.usf
```

**Builder 实现画像**

```text
FClusterLodBuilder::Build                         NanoMeshBuilder.h:621-656
 ├─ ValidateInput                                  662-781   全流+索引+有限性+退化三角形
 ├─ CopyStreams                                    818-930   属性流归一化/派生/排序
 ├─ BuildLevelZero                                 934-1005  AABB→Morton(10bit)→sort→ChunkTriangles
 ├─ BuildHierarchy                                 1009-1127 串行 while 层循环
 │   ├─ VertexClusters 表                          1016-1027 unordered_map<V, vector<C>>
 │   ├─ MakeGroups                                 1130-1269 贪心 2..4 + 落单并入最近
 │   ├─ MakeGroupsContiguous                       1276-1354 重排簇表 + 重排索引块
 │   ├─ SimplifyGroup x N                          1431-1651 组内 QEM，串行
 │   │   ├─ MakeStreamMirror / LocalOf             1442-1467
 │   │   ├─ 边界锁（外部簇 + 单用边）              1486-1534
 │   │   ├─ 平面 quadric + 关联表                   1537-1567
 │   │   ├─ CollectCandidates + TryCollapse        1583-1614
 │   │   └─ 物化（未移动保留槽位 / 移动新槽位）     1619-1650
 │   └─ 单调误差 + 共享 ParentBounds               1068-1108
 ├─ Finalize                                        2285-2325 TotalBounds + 镜像重建
 └─ BuildPageTable                                  2064-2281 按组边界切页 + 重排
```

**消费侧实现画像**

`RegisterNanoMesh`（`GPUDrivenModule.cpp:1831-2069`）把一个资产注册成"一个共享顶点窗口 + 每簇一个 80 B range"，并把 `SelfError/ParentError` 与两个局部包围球塞进 range；`RegisterStreamingNanoMesh`（`:5972-6135`）只装 Root Page；cull 是 local_size_x=64、一 lane 一个实例（实为实例×簇），做逐簇屏幕误差投影、8 角点 clip-space AABB 的 HZB 遮挡、4 桶 MDI、两阶段（上一帧 HZB 剔除 + 本帧 HZB 复测）剔除、GPU→CPU 持久映射反馈 + LRU 页池，以及"硬件光栅化 VisBuffer + 全屏解析"两趟终端形态。

**关键量化事实**

| 指标 | 数值 | 证据 |
|---|---|---|
| 每簇最大三角形/顶点 | 128 / 128（默认 64 tri） | `INanoMesh.h:54, 57` |
| 每组簇数 | 2..4（`KMaxClustersPerGroup=4`） | `NanoMeshBuilder.h:93` |
| 层级深度上限 | 16 | `INanoMesh.h:66` |
| 页最大簇数 | 1024，默认 8 | `INanoMesh.h:177` |
| 实例上限 | 2¹⁸ | `IGPUDriven.h:63` |
| range 记录 | 80 B | `GPUDrivenInternal.h:141-167` |
| 反馈容量 | 256 条/帧 | `GPUDrivenModule.cpp:43` |
| 每帧装页 | 4（硬编码） | `GPUDrivenInternal.h:1301` |
| 10k 簇 × 100 实例 | 10⁶ 条 112 B 实例记录逐条评估 | `GPUDrivenShaders.h:638-745` + `GPUDrivenModule.cpp:2175-2214` |

### 3.5.2 P0 专题：GPU LOD cut 不是划分（父子同绘带的证明与止血）

**声明的不变量**（`INanoMesh.h:30-37`）：对任意 `Threshold>=0`，集合 `{C | C.SelfError<=T && C.ParentError>T}` 是网格在该误差预算下的完整、不重叠划分。

这个命题**在统一标量阈值下成立**（`NanoMeshBuilder.h:2355-2371` 的 `SelectCut` 正是它）。但 GPU 消费侧把 `T` 换成了逐簇投影值，并用两个不同的球作分母：

```glsl
// GPUDrivenShaders.h:520-556（与 KPhase2Shader 185-221 逐字相同）
float SelfProj   = (Range.Min.w    * MaxScale * ProjScale) / max(length(SelfCenter   - eye) - SelfRadius,   1e-3);
float ParentProj = (Range.Extent.w * MaxScale * ProjScale) / max(length(ParentCenter - eye) - ParentRadius, 1e-3);
return (SelfProj <= T) && (ParentProj > T);
```

其中 `SelfCenter/SelfRadius = Range.LocalBounds` 是该簇自己的三角形包围球，`ParentCenter/ParentRadius = Range.ParentBounds` 是父组所有子簇的联合球（`NanoMeshBuilder.h:1419-1420` `EmitCluster` 先令 `Bounds==ParentBounds`，再由 `1098-1101` 用 `GroupBounds` 覆盖子簇 `ParentBounds`）。CPU 孪生逐字复刻了同一缺陷（`GPUDrivenModule.cpp:1574-1615`）。

记 `proj(S,x)=S*MaxScale*ProjScale/max(abs(c_x-eye)-r_x,1e-3)`（`c_x/r_x` 为包围球中心/半径）。

**引理**：对任意子簇 `C` 与它所在组的父簇 `P`，恒有 `proj(S_G, G) >= proj(S_G, P)`，其中 `S_G` 为组误差、`G` 为组联合球、`P` 为父簇自己的球。

*证明*：`G` 的联合球由组内全部输入顶点 + 父簇全部输出顶点构造（`ComputeGroupBounds`，`NanoMeshBuilder.h:1692-1706`），`P` 的球只由 `P` 自己的三角形构造，且 `P` 的三角形顶点是 `G` 顶点集合的子集（未移动顶点继承原槽位、移动顶点是新槽位但坐标在组内）。故 `r_G >= r_P` 且 `c_G` 与 `c_P` 位于同一区域，因此 `abs(c_G-eye)-r_G <= abs(c_P-eye)-r_P`，取倒数后 `K(G) >= K(P)`，乘以同一 `S_G` 得证。证毕。

**推论（存在父子同绘带）**：取 `T` 落在 `[proj(S_G,P), proj(S_G,G))`，则子簇 `C` 因 `ParentProj(C)=proj(S_G,G)>T` 被保留；父簇 `P` 在其"上层判定通过"的前提下，因 `SelfProj(P)=proj(S_G,P)<=T` 也被保留 ⇒ **C 与 P 同绘**。反方向（两者都不绘）要求 `proj(S_G,G)<=T<proj(S_G,P)`，与引理矛盾 ⇒ **不会出现空洞**。

所以缺陷的准确表述是：**不会空洞，但会出现一段连续距离的过度绘制**。该带的宽度取决于 `r_G/r_P` 的比值——组内子簇越分散、组球相对单簇球越大，带越宽。视觉后果是粗簇三角形与细簇三角形在同一深度缓冲上互相穿插：细簇在细节处胜出，但粗簇大平面穿过细簇浅起伏处会出现深度近等值跳动（z-fighting speckle），表现为 LOD 过渡处闪烁/缝合线；叠加 `HasUnresidentChildren` 流式回退（`GPUDrivenShaders.h:545-553`）时，父子同绘还会发生在"页还没到"的帧上，抖动更明显。

**UE 为什么没有这个问题**：UE 用层级遍历，在节点处一次性决定是否继续下行。`NaniteClusterCulling.usf:288-311` `ShouldVisitChildInternal` 只用"节点自身的 `Bounds.Sphere`"这一个球配 `MaxParentLODError` 决定是否继续下行；`:313-338` `SmallEnoughToDraw` 决定"到达的簇是否值得绘制"。二者不是两个独立补集判定，而是遍历的两步：只有在父节点被 visit 的前提下才评估子节点，因此"每路径恰好一个叶"由遍历构造保证。`NaniteHierarchyTraversal.ush:245-360` 的持久化线程遍历把这一性质固化为工作队列。

**方案 A（最小止血，保持逐簇扁平评估）**：把两半强制归一化到同一分母——`SelfProj` 也用父组球计算，判定退化为对同一 `K` 的单调比较 `keep iff Min.w*K<=T<Extent.w*K`，代数上恢复"恰好一层"。

```glsl
const vec3  GroupCenter = (Inst.Model * vec4(Range.ParentBounds.xyz, 1.0)).xyz;
const float GroupRadius = Range.ParentBounds.w * MaxScale;
const float GroupDist   = max(length(GroupCenter - uView.uCameraPos.xyz) - GroupRadius, 1.0e-3);
const float K           = MaxScale * ProjScale / GroupDist;

const float SelfProj   = (Range.Min.w    > 0.0)    ? Range.Min.w    * K : 0.0;
const float ParentProj = (Range.Extent.w >= 1e29)  ? 1.0e30          : Range.Extent.w * K;
return (SelfProj <= Threshold) && (ParentProj > Threshold);
```

代价：丢失"子簇更大/更小"的几何差异，阈值略保守或略激进（K 用组球而非簇球）；可接受，因为误差链本身保证 `S_C <= S_G`。三处拷贝（`GPUDrivenShaders.h:185-221`、`:520-556`、`GPUDrivenModule.cpp:1574-1615`）必须同步修改；建议抽成 `KClusterLodCutGlsl` 单一片段，从结构上消除漂移。

**方案 B（根治）**：补层级节点层，把切割做成自顶向下遍历（见 NM-02），"每路径恰好一个叶"由构造保证，不再依赖代数补集。

**验收**：构造组内误差跨度 4× 的合成资产（3 层、每层 4 簇、误差 1/4/16）；相机从 1 m 推到 200 m，每 0.5 m 采样；对每个距离用 CPU 参考实现枚举被选中簇，断言每簇被选中次数恰好为 1；同时跑统一阈值版 `SelectCut` 作为语义基准，验证修复后的投影版在极限情况下退化到统一阈值版。

### 3.5.3 与 UE 5.6 的差距清单（20 项）

| ID | 级别 | 差距 | Maho 证据 | UE 5.6 源码证据 | 影响 | 加固方案 |
|---|---|---|---|---|---|---|
| NM-01 | **P0-Critical** | GPU 侧 LOD cut 的 Self/Parent 两半使用不同包围球，破坏 DAG 切割"恰好一层"性质（父子同绘带） | `GPUDrivenShaders.h:520-556`（与 `KPhase2Shader` 185-221 逐字相同）：`SelfProj` 用 `LocalBounds`、`ParentProj` 用 `ParentBounds`，`return SelfProj<=T && ParentProj>T`；`LocalBounds` 是簇自己的三角形球，`ParentBounds` 是父组联合球（`NanoMeshBuilder.h:1419-1420`，`1098-1101` 用 `GroupBounds` 覆盖子簇 `ParentBounds`）；CPU 孪生逐字复刻（`GPUDrivenModule.cpp:1574-1615`）；`INanoMesh.h:30-37` 的不变量只对统一标量阈值成立（`NanoMeshBuilder.h:2355-2371`） | `NaniteClusterCulling.usf:288-311` `ShouldVisitChildInternal` 只用节点自身 `Bounds.Sphere` 配 `MaxParentLODError` 决定"是否继续下行"；`:313-338` `SmallEnoughToDraw` 决定"到达的簇是否值得绘制"；二者是层级遍历的两步，不是两个独立补集判定；`NaniteHierarchyTraversal.ush:245-360` 持久化遍历把"每路径恰好一个叶"固化为工作队列 | 数学上不会产生空洞，但会在整段过渡距离内父子同绘：过度绘制 + 粗细几何互相穿插的 LOD 抖动/缝合线闪烁；带宽随组内误差跨度增大而变宽；叠加流式回退时抖动更明显 | 见 3.5.2 方案 A（单分母，三处同步）与方案 B（节点层遍历）。验收：合成资产扫 200 个距离，每簇被选中次数恒为 1，同绘计数为 0 |
| NM-02 | **P1-High** | 完全没有簇实例层级（无 BVH 节点层、无持久化遍历），每帧 `O(实例数×簇数)` 全量评估 | `GPUDrivenShaders.h:638-745` cull 是 local_size_x=64 的"一 lane 一个实例（实为实例×簇）"，只做扁平球-视锥 + 逐簇投影 + HZB；`AppendNanoMeshInstances`（`GPUDrivenModule.cpp:2175-2214`）把一个对象展开成 `ClusterCount` 个实例，10k 簇资产 ×100 实例=10⁶ 条 112 B 实例记录全部逐条评估；唯一层级是 `GPUDrivenShaders.h:1642-1702` 的 `KBvhCullShaderBody`：按"一线程一内部节点"测两子 AABB，且明确 NEVER descends（`:1683-1687` `Count==0` 直接 `continue`），只写每实例 1 bit 掩码，掩码粒度仍是实例（=簇），无法剪掉整棵子树；`IGPUDriven.h:63` `KGPUDrivenMaxInstances=1<<18` 是硬上限 | `NaniteEncode.cpp:941-1002` 定义 4-wide `FHierarchyNode`（`LODBounds/Bounds/MinLODErrors/MaxParentLODErrors/ChildrenStartIndex/NumChildren`）并 pack 成 52 dword 节点切片；`:3386-3458` `BVH_SortNodes` 用 SAH 选轴；`:3465-3520` `BuildHierarchyTopDown` 构造"至多一层不满"的等深 4 叉树；`NaniteHierarchyTraversal.ush:245-360` 用 groupshared 队列 + `InterlockedAdd` 做持久化节点/簇遍历，`:102-105` 用 `InterlockedMax` 直接生成下一层 indirect dispatch 参数；`:362-419` 是分层 `NodeCull/ClusterCull` 变体 | 剔除成本随"资产簇密度 × 实例数"线性增长，而不是随"屏幕覆盖的节点数"增长：远景里几乎全部簇被视锥/投影拒绝，但每条仍要付 range fetch + 两次投影 + 5 次 HZB tap。这也是 2¹⁸ 实例上限成为真实瓶颈的原因，且无法表达"整棵子树不可见"这一最强剪枝 | 在资产里增加"节点表"：以 `FNanoClusterGroup` 为叶子、按 4 叉 SAH 自底向上合并成 `FHierarchyNode`（可直接移植 `BVH_SortNodes + BuildHierarchyTopDown`，纯数学、无 UObject）；每节点存 4 个 `LODBounds` + `MinLODError/MaxParentLODError`（`FFloat16` 打包）。GPUDriven 侧在 range 之外加一张 208 B 节点表，cull 改"一 lane 一节点"的持久化遍历（GLSL 450 用 groupshared 队列 + `atomicAdd` 两趟，`FQueueState` 可直接照搬）。先做最小闭环：节点层只用于视锥剪枝（保守，仍是 bit mask 语义，保证可见集不变），再推进到"节点处决定 LOD"。验收：节点层开关像素级一致（修好 NM-01 后），cull dispatch 线程数下降 ≥5× |
| NM-03 | **P1-High** | 页表禁止拆组 + Root Page 承载全部顶层簇，页粒度/流式响应/常驻显存三处受损 | `INanoMesh.h:170-177` 把"永不拆组"写进 ABI 契约；`NanoMeshBuilder.h:2064-2281` `BuildPageTable` 的 chunker 按 GROUP 计数（`2127-2140` 只允许在组边界换页），复核失败（`2154-2176` 的 `OldToNew`/组连续性校验）就整表放弃、退回扁平资产；页 0 收纳"每一个顶层簇"（`2076-2101`），页数不受 `MaxClustersPerPage` 约束；`NanoMeshCodec.h:364-395, 815-843` 把"页必须完整覆盖 Clusters 与 Indices 且连续无洞"作为校验条件，因此"组跨页"在格式层非法 | `NaniteEncode.cpp:2204-2241`：一个组写入多个 `FClusterGroupPart`（`Page->PartsStartIndex/PartsNum`），并记录 `Group.PageIndexStart/PageIndexNum`（`2237-2240`，含 `check(PageIndexNum<=NANITE_MAX_GROUP_PARTS_MASK)`）——组天然允许跨页；`:974-997` `PackHierarchyNode` 用 `ResourcePageIndex_NumPages_GroupPartSize` 把"起始页+页数+组片大小"打包进节点，`985-988` `RemoveRootPagesFromRange` 把 root 页从流式请求范围剔除；`:2115-2143` `TryAddClusterToPage` 判据是"GPU 字节 + 簇数"双预算，不是簇个数整齐切分 | 页粒度被迫等于整组，`MaxClustersPerPage` 默认仅 8（`INanoMesh.h:177`），而 UE streaming 页上限 `2^(17-9)=256` 簇、root 页 64 簇——页数量级差 30×，同样工作集的 IO 次数与页表开销高一个量级；一个 4 簇组、每簇 128 三角形，页最小粒度被抬到 512 三角形，无法做细粒度"近处补页"；Root Page 无上限，10 层 DAG 顶层簇数若不受控，常驻显存不可预测 | 引入 `ClusterGroupPart` 间接层：`FNanoClusterGroup` 不再描述"连续簇区间"，而是"若干 `(PageIndex,PageClusterOffset,ClusterCount)` 的片"；页表从"组的容器"降级为"索引的容器"，从而允许组跨页。给 root 页加显式预算（`MaxRootPages + 目标常驻 KB`），超预算把多余顶层簇下沉为流式页并在 DAG 顶层插合成根。文件格式版本 3（`NanoMeshCodec.h` 的 `PayloadVersion` 已是 2，可按其"没有 v1 reader"的先例升级）。验收：v3 下 `Pages.size()` 增长 ≥3× 且所有页 Clusters+Indices 严格 tiling；Root Page 字节不超预算；"组跨页"场景像素与不跨页一致 |
| NM-04 | **P1-High** | 流式反馈无优先级/无页范围合并/无父页传播，CPU 去重 O(n²)，LRU 线性扫描且无引用位/质量闭环 | `GPUDrivenShaders.h:1541-1619` 反馈内核每 lane 一个实例，`atomicAdd(uFeedback[0],1)` 后写 `(AssetId<<16)\|PageIndex`，容量硬编码 `KStreamingFeedbackCapacity=256`（`GPUDrivenModule.cpp:43`），无优先级字段、无去重、无范围合并；`PumpStreaming`（`:5849-5970`）：`5884-5912` 对每条请求做"遍历所有 StreamingAssets + 线性查 Pending 数组"的双重 O(n²) 去重；`5924-5956` LRU 是"每次淘汰都全量扫描所有资产的全部页找最小 `LastUsedFrame`"，没有 referenced-this-frame 位、没有 MRU 两趟压缩；全流程没有"池超订时降质"闭环；父页传播完全缺失 | `NaniteStreaming.ush:19-47` `RequestPageRange` 把优先级打包成 `(PriorityCategory<<30)\|(asuint(Priority)>>2)`，clamp 到 `[1,NANITE_MAX_PRIORITY_BEFORE_PARENTS=0xFFFFFFE0]`（`NaniteDefinitions.h:132`，为"父页 +1"预留头部空间），并用 `(StartPageIndex<<BITS)\|NumPages` 表达页范围；`NaniteStreamingManager.cpp:2980-3073` 用 `priority+1` 递归请求父页闭包；`:3075-3128` `MoveToEndOfLRUList/CompactLRU/VerifyLRU`：`LRU_INDEX_MASK` + `LRU_FLAG_REFERENCED_THIS_UPDATE(31-32)` 两趟压缩；`:3130-3220` `SelectHighestPriorityPagesAndUpdateLRU` 用最大堆选页，并调用 `QualityScalingManager->Update` 形成闭环；`:2706-2744` 还把量化优先度与 `MAX_RESOURCE_PREFETCH_PAGES=16` 的预取区分开 | 256 条/帧扁平请求 + O(n²) 去重，使"可见簇→缺页→请求"路径在高密度场景下退化为抖动；没有优先级意味着 LRU 淘汰的可能是"下一帧就要用"的页（经典驱逐震荡）；没有父页传播意味着细页先到、粗页缺失时有一帧空洞 | ① 请求记录扩到 3 dword：`RuntimeResourceID / (StartPage<<5\|NumPages) / Priority`，Priority 按 UE 公式量化以保 1 帧内可比较；② shader 侧先做页范围合并：对同一实例相邻簇用 subgroup ballot 或 groupshared 归并成"连续页区间"再发一条；③ CPU 去重从线性扫改 `(AssetId,PageIndex)` 开放寻址小表或按页索引的 marked 位图（O(1) 查）；④ 父页传播：安装页前按 DAG 的 `GeneratingGroupId` 链把父页请求出来并以 `priority+1` 排队；⑤ LRU 换 UE 双位方案（referenced 位 + `CompactLRU`），root 页永不参与淘汰；⑥ 增加池占用阈值触发的质量闭环（超订时按比例抬高 `LodErrorThreshold`）。验收：稳态 `FeedbackRequestsTotal/帧 <= 可见缺页簇数` 且 3 帧内收敛；连续 1000 帧 `EvictedPages` 不再抖动增长 |
| NM-05 | **P1-High** | 流式 IO 同步阻塞在录制线程，且每页安装触发整段 range 表重上传 + `O(C×G×P)` 线性查找 | `GPUDrivenModule.cpp:4075` `PumpStreaming(Slot)` 在 `SetupPassesForFrame` 里被调用（录制线程），`:5849-5875` 直接 `RHI->ReadbackBuffer` 同步读反馈；`StreamPageIn`（`:5714-5751`）在函数体内直接 `Vfs->ReadFileRange(路径,FileOffset,ByteSize)`；每次安装/淘汰都调 `RefreshStreamingRangeFlags`（`:5652-5712`）：`:5673-5711` 对每个簇调 `FindPageOfCluster`（`:5575-5588` 线性扫描所有页），并在 `:5691-5708` 再对每个簇的生成组遍历所有成员、对每个成员再 `FindPageOfCluster` ⇒ `O(Clusters×Groups×Pages)`；最后 `:5711` `UploadStreamingRanges` 把整段 `ClusterCount` 条 80 B range 重传；`StreamingPagesPerFrame` 硬编码 4（`GPUDrivenInternal.h:1301`），预算默认 64 MiB（`:1292`） | `NaniteStreamingManager.cpp:86-89` `MaxPendingPages` 默认 128 且 CVar 可调；`:1251-1254` `PendingPageStagingMemory.SetNumUninitialized(MaxPendingPages*NANITE_ESTIMATED_MAX_PAGE_DISK_SIZE)` 预留整块暂存；`:3345-3375` 在 `PendingPageStagingAllocator` 上 `TryAllocate` 后把页数据读进暂存区（IO 完成回调）；`:1942-2060` 批量安装：用 `GPUPageToLastPendingPageIndex` 做 per-GPU-page 的"最后写入者胜出"，并强制"所有 uninstall 先于 install"避免同帧读写竞争；`:2543-2680` `DetermineReadyPages` 逐页判定就绪后才计入 `TotalPageSize`；页在 CPU 侧只重定位 4 字节 fixup（`NaniteStreaming.usf:78-121`），不重传整表 | 一次磁盘读落在帧线程，最坏直接造成帧时间尖峰（64 MiB/4 页预算下每帧最多 4 次同步读）；每次页驻留变化都重传整段 range 表：10k 簇资产每次=800 KB 上传，一帧装 4 页=3.2 MB 纯重复；`O(C×G×P)` 在 10k 簇/5k 组/100 页约 5×10⁹ 次比较，是明确的性能悬崖；4 页/帧无法匹配 UE 的 128 待处理 + 16 预取 | ① 页读移出录制线程：注册页时把整段页字节预读进与 UE 同构的 staging 环形缓冲（预分配 `MaxPendingPages×估计页尺寸`），`PumpStreaming` 只做"就绪页安装"，绝不在帧线程 IO；② 给簇记录页索引：`FNanoCluster` 增 `PageIndex` 字段（或 range Flags 已有 bits 8..23 页号 + 配套 `ClusterIndex→PageIndex` 扁平数组），`FindPageOfCluster` 降 O(1)，`RefreshStreamingRangeFlags` 降 O(C)；③ 只上传播动过的 range：`UploadStreamingRanges` 改"收集 dirty 簇索引 → 逐条 UploadBuffer"或按页粒度只传该页簇区间；④ `StreamingPagesPerFrame` 提为可配置并加"按字节预算"而非按页数；⑤ 引入"所有 uninstall 先于 install"批处理顺序。验收：稳态 `UploadedBytesTotal` 增量≈变动字节数；帧时间 p99 不再出现 IO 尖峰 |
| NM-06 | **P1-High** | 流式页不携带量化顶点，页载入时 CPU 重算量化、CPU 镜像必须常驻——流式并未真正降低系统内存 | `NanoMeshCodec.h:32, 509` 页记录 `ByteSize=IndexCount*4`，页载荷只有索引；`:950-970` `DecodeSinglePageIndices` 也只解索引；`GPUDrivenModule.cpp:5714-5828` `StreamPageIn` 第 3 步（`5770-5794`）对 `Page.VertexCount` 个顶点用 `Asset.Meta.Positions/Normals/UV0` 现场 `QuantizePosition/EncodeOctahedralNormal/PackUV`，第 4 步（`5798-5810`）把全局索引 rebase 成页内局部索引；`FStreamingAsset.Meta` 是整份 `FNanoMeshAsset` 的拷贝（`GPUDrivenInternal.h:1280`），即页流式化后 CPU 仍持有全量 `Positions/Normals/UV0/Indices` | `NaniteEncode.cpp:2630-2860` `BuildPages` 在烘焙期就产出每页完整 GPU 字节（`EncodeGeometryData` `1626-1734` 把位置/法线/切线/UV/蒙皮打包进页），`3190-3220` `PageStreamingState.BulkOffset/BulkSize/PageSize` 记录磁盘与 GPU 两种尺寸；运行时 `NaniteStreamingManager.cpp:2032-2100` 安装路径把已编码页字节整块拷进 GPU 页，不做任何量化；`NaniteDataDecode.ush:590-636` 解码按 `(PageIndex,ClusterIndex)` 直接 Load4，页头 `NANITE_GPU_PAGE_HEADER_SIZE` 之后就是打包簇 | 页流式化收益只落在显存上，系统内存仍是一份未压缩完整资产（每顶点 12 B 位置 + 12 B 法线 + 8 B UV）。2 GB 场景按 Maho 格式需先有 2 GB 常驻才能渲染，与"虚拟几何"初衷直接冲突；每页安装的 CPU 量化成本=页顶点数×(量化+八面体编码+UV 打包)，4 页/帧预算下每帧都要付 | 把 `.masset` 页载荷从"纯索引"升级为"索引 + 该页顶点跨度的已量化顶点"（8 B 位置 + 4 B 八面体法线 + 4 B UV = 16 B/顶点，与 `KStreamingVertexBytes` 一致），页 `ByteSize` 分别给出磁盘字节与 GPU 字节（参照 `NaniteEncode.cpp` 的 `BulkSize/PageSize` 双字段）。`StreamPageIn` 退化为"memcpy 进池窗口 + rebase 索引"，不再触碰 CPU 量化；随后可安全让 `FStreamingAsset` 只保留页表 + 簇表 + 包围球。验收：注册流式资产后不再有全量几何常驻（RSS 或插件内存计数器断言）；`StreamPageIn` 不再调用 `QuantizePosition` |
| NM-07 | **P1-High** | Builder 全单线程 + `std::unordered_map` 热路径，无并行/无任务图/无取消，烘焙吞吐差一个数量级 | `NanoMeshModule.cpp:119-127` 每次 Build 在调用线程串行跑完整管线；`NanoMeshBuilder.h:1016-1027` 每层重建 `unordered_map<Vertex,vector<Cluster>>`；`1136-1173` `MakeGroups` 建 `unordered_map<u64,u32> PairWeights` + 排序；`1507-1530` 与 `1731-1747` 用 `unordered_map<u64,u32>` 统计 `EdgeUse`；`1442-1467` 用 `unordered_map<u32,u32> GlobalToLocal`；`1578-1614` 折叠循环是"每轮重建候选集（`1728-1827`）+ 逐条 `TryCollapse`"，`KMaxCollapsePasses=64` 上限；全程无 `ParallelFor`、无 atomic 计数、无任务依赖图、无取消 | `ClusterDAG.cpp:180-196` 用 `ParallelFor` 建 L0 簇（1024 批）；`320-349/361-420` 两趟 `ParallelFor` 建 external-edge 哈希与邻接（`Add_Concurrent`）；`512-533` `ParallelFor` 并行 `ReduceGroup`；`GraphPartitioner.cpp:297-352` `PartitionStrict` 用 `TLocalWorkQueue` 递归切分（子图 >256 才 spawn worker）；确定性靠"事后强制全序"而非串行：`ClusterDAG.cpp:414-419` 按 GUID `KeySort` 邻接、`545-561` 按 GUID 排序父簇、`GraphPartitioner.cpp:339-343` `Ranges.Sort()`；`231-235` 与 `325-354` 全程带 `FCancellationToken` 取消检查 | 烘焙是离线成本，但单线程 + 哈希热路径让百万三角形网格构建时间落在"数十秒"量级，直接决定内容迭代速度；没有取消机制，编辑器里无法中断。UE 的"并行化 + 事后排序"是"既快又确定"的标准解法，Maho 已有确定性排序思路，缺的只是并行化 | ① `SimplifyGroup` 的 per-group 循环改并行（每组已是私有 mesh，`NanoMeshBuilder.h:1439-1475` 的 `FSimplificationMesh` 天然无共享），用 `std::atomic<uint32>` 分配簇索引 + 每线程私有 vector，最后按 `(GroupIndex,簇内顺序)` 归并成确定性顺序；② `unordered_map` 热路径换"排序后的扁平数组 + 二分/游标"：顶点→簇多重映射用一轮 counting sort（键空间=顶点数，`O(V+C)`）；边统计用 `(u64 key)` 基数排序；③ 候选队列从"每轮重建"改"一次建堆 + 惰性失效"（`1725-1727` 注释已称惰性失效，实现却在 `1590` 每 pass 重建）；④ 加取消令牌。验收：同一网格 8 线程产出与单线程逐字节相同（现有"构建两次对拍"扩成 N 次），耗时 ≤1/4 |
| NM-08 | **P1-High** | 简化只用 10 系数平面 quadric，无属性 quadric/边约束 quadric/体积约束/面积保持/边长限制 | `NanoMeshBuilder.h:396-484` `FQuadric` 只有 `M[10]` 的平面外积、`Evaluate/SolveOptimal`；`1541-1567` 每三角形按面法线累加平面 quadric，顶点 quadric 只含几何信息；`1700-1811` 折叠代价=合并 quadric 在 `(A,B,中点,最优解)` 四点取最小，`1785-1788` 用"距组中心 >2R"拒绝越界解；没有任何属性项进入代价函数——属性只在折叠提交后由 `InterpolateAttributes`（`317-388`）按声明方式混合，因此 UV 接缝、材质边界、切线镜像边在代价里完全不可见 | `Quadric.h:326-352` `FQuadricAttr` 在 `FQuadric` 之上带每属性梯度（`TQuadricAttr:382-383` 的 `g[NumAttributes][3]` 与 `d[NumAttributes]`）与 `VOLUME_CONSTRAINT` 的 `nv/dv`；`Quadric.h:163-213` `FEdgeQuadric` 专门惩罚"只被一侧使用的边"，`MeshSimplify.cpp:117-181` 在找不到反向共享边时插入该约束，并在 `162-176` 用 `Weight*=0.5` 避免重复计数；`MeshSimplify.cpp:100-115` `CalcTriQuadric` 把三顶点属性一起喂进 quadric；`Quadric.cpp:694-760` `Optimize` 解 `(N-BB^T/a)p=Bd/a-dn`，`791-890` `OptimizeVolume` 加拉格朗日乘子解体积约束，`1008-1065` `OptimizeLinear` 在边段上解约束；`Cluster.cpp:466-482` 先用 `FFloat32` 指数位把三角形尺寸归一化到 0.25；`484-537` 给出属性权重表；`566-567` 目标误差以平方传入；`572-579` 可选 `FoliageOverOcclusionBias/PreserveSurfaceArea` | 没有属性 quadric，UV 拉伸/材质渗色不会被当作误差：一块贴图密集的曲面会被平面 quadric 判为"便宜"而优先简化，导致 LOD 切换时纹理明显蠕动；没有边约束 quadric，UV 缝与开口边会被折叠掉造成接缝/漏光；没有体积约束与面积保持，薄壁/植被会塌陷丢失轮廓；没有边长限制，会出现细长退化三角形。这些都是"能跑但不好看"的典型症状，无法通过参数调优解决 | `Quadric.h` 是纯数学模板（`TVec3 + double + LUPFactorize`），只依赖 `FVector3f` 转换，可直接剥离成 Maho Math 层头文件：① 引入 `FQuadricAttr`（位置 10 系数 + 每属性 `g[i][3]/d[i]` + `a`），属性权重按 `Cluster.cpp:484-537` 表初始化，UV 权重 `1/(128*TriangleUVSize)`、骨骼 0；② 加 `FEdgeQuadric` 到 `CollectCandidates`：对 `EdgeUse` 计数为 1 的边（Maho 已在 `1521-1529` 统计）插入边约束，用 0.5 折减避免重复；③ 加 `FFloat32` 指数归一化（`Cluster.cpp:466-482`），把每组三角形尺寸缩放到 ~0.25，使误差阈值量纲与 UE 一致并消除大坐标浮点精度问题；④ 加面积保持作为可选后处理。注意 Maho 的 interpolate 语义与 UE 的"属性由 quadric 解出"是两种路线：若采用 Hoppe quadric，属性应在折叠时由 `CalcAttributesAndEvaluate` 直接给出，`InterpolateAttributes` 退化为"用户声明的离散语义兜底"（`DiscreteDominant` 仍需要）。验收：同资产同三角形预算下 UV 面积误差下降，接缝顶点逐帧不变（零裂缝不变量保持） |
| NM-09 | **P1-High** | 组规模 2..4 + 无图划分（Morton 仅作排序），簇数/层级数膨胀、父节点去重率低 | `NanoMeshBuilder.h:93` `KMaxClustersPerGroup=4`；`1130-1269` `MakeGroups` 是"按共享顶点权重贪心长到 4 个"，`1217-1266` 把落单簇并入质心最近的组；分组后 `1276-1354` 强行把组做成簇表连续区间；Morton 只用于三角形排序（`959-992`），不参与"簇→组"图划分；`BuildHierarchy`（`1009-1127`）每层"组→父簇"，因此约 `log_4(N)` 层；`MaxLodLevels=16`（`INanoMesh.h:66`）是硬顶 | `ClusterDAG.cpp:202-203` `MinGroupSize=8/MaxGroupSize=32`；`445-452` 用 `FGraphPartitioner(LevelClusters.Num(),8,32)` 并对 `FDisjointSet` 建 locality links；`459-482` 邻接代价=`共享边数*(同父?1:16)+4`——显式"兄弟聚类"奖励；`GraphPartitioner.cpp:34-124` 用 `METIS_PartGraphKway` 做 k-way 划分（`UFACTOR=200` 允许不均衡），`126-282` 递归 bisect，`297-352` `PartitionStrict` 并行；`ClusterDAG.cpp:280-304` 当层内簇数 ≤32 时整层并成一组；`259-278` 单簇时按材质数把 `MaxClusterSize` 降到 64/32；`NaniteDefinitions.h:23-28` 每簇 128 三角形/256 顶点 | 组只有 2..4 个成员时，父级简化只能对 2..4 个簇的并集去重，父簇与子簇的几何信息差最小 ⇒ 相同视觉误差下需要更多层（层数 `~log_4 N` 而非 `log_16 N`），簇总数与页数同步膨胀；UE 的 8..32 组 + 兄弟奖励 + METIS 全局划分能在同层消掉更多冗余、簇形状更紧凑（利于包围球与法锥）。这也是 Maho 需要把 `MaxLodLevels` 设到 8~16 的原因 | Maho 红线禁止第三方，不能用 METIS，但 `BuildLocalityLinks` 整段是纯自研可移植（Morton 1023 桶 + RadixSort + 并查集 island run + 双向 16 邻域 + 每元素 5 条最近邻链接，`GraphPartitioner.h:82-226`）；移植后用"贪心合并 + 局部改进"替代 METIS：以邻接代价（共享边数 + 兄弟奖励）为键做并查集式聚合，直到组规模落在 `[8,32]`，最后用一次"移动边界元素"的局部搜索压低切割代价。关键是把组上限从 4 提到 8..32，并在代价里加入 `NumSharedEdges*(bSiblings?1:16)+4` 兄弟项。验收：同资产簇总数下降 ≥2×、DAG 层数下降 ≥1，且"零裂缝"不变量（边界锁定）仍成立 |
| NM-10 | **P1-High** | 无软件光栅化、无 subpixel 判定，所有几何都走硬件光栅化 | `IGPUDriven.h:360-384` 的 VisBuffer 是"硬件光栅化 + 恒等索引缓冲 + 软件顶点拉取"（`GPUDrivenShaders.h:1181-1266`），Pass 2 用全屏三角形解析（`1272-1530`）；管线里没有任何"三角形是否足以覆盖像素"的判定，也没有 SW 光栅路径；分段/子像素没有兜底，只有 Cluster LOD cut 间接限制三角形尺寸 | `NaniteRasterizer.ush:28-130` `SetupTriangle` 是完整定点 SW 光栅器（子像素、Top-Left 填充规则用 `saturate` 微调 C0/C1/C2、`ScaleToUnit` 归一化、`Barycentrics_dx/dy` 解析梯度、`DepthPlane`），`132-300` 提供 Rect/Scanline/Adaptive 三种扫描策略；`NaniteClusterCulling.usf:313-338` `SmallEnoughToDraw` 用 `ProjectedEdgeScale` 与 `EdgeLength*LODScaleHW` 比较，决定该簇走 HW 还是 SW（`327-335`），这是"像素成本下界"的开关；`NaniteDefinitions.h:5-8` `NANITE_SUBPIXEL_BITS=8` | 当一簇三角形投影面积远小于像素（远景大 LOD、掠射角、细长三角形）时，硬件光栅器为每个三角形付完整 setup/quad 开销并产生大量小于 1 像素的片元，而 SW 光栅器可用一条扫描线把整簇便宜地光栅化。缺少这条路径意味着远距离成本曲线不再是平的，且无法对"亚像素三角形"做保守合并 | `SetupTriangle` 全部运算是纯浮点/定点（无 UE 类型），可直接移植进 GLSL 450：Rect/Scanline 两种策略够用（Adaptive 阈值按 UE 经验取 8 像素宽）。实现顺序：① cull 里算每簇 `ProjectedEdgeScale`（用 `GetProjectedEdgeScales` 移植件）与 `EdgeLength`（`FNanoCluster` 目前不存，需在 `EmitCluster` 时按 `Cluster.cpp:927-946` 的 max edge length 公式补字段）；② 可见簇分 HW/SW 两个 indirect 桶；③ SW 桶用一个 compute 光栅器写 VisBuffer（与 Maho VisBuffer 格式对齐）。验收：远景帧 raster 时间下降且 VisBuffer 与 HW 逐像素一致 |
| NM-11 | **P1-High** | 顶点/索引零压缩（u32 索引 + 每顶点约 20 B 原始属性），无 16 bit 顶点引用/zigzag delta/strip/每簇量化 | `INanoMesh.h:281-288` 直接存 `Positions(FVec3=12B)/Normals(12B)/UV0(8B)/Indices(u32)`，页载荷是裸 u32 索引（`NanoMeshCodec.h:509, 950-970`）；GPUDriven 侧量化到 8 B 位置 + 4 B 八面体法线 + 4 B UV = 16 B/顶点（`IGPUDriven.h:73-112`），索引仍是 u32；没有顶点复用/strip 编码，也没有"页内簇局部顶点"概念——全局寻址（`FNanoCluster::VertexOffset` 恒 0，`INanoMesh.h:206`） | `NaniteEncode.cpp:1626-1734` `EncodeGeometryData` 用 16 bit 顶点引用（`PageClusterIndex<<NANITE_MAX_CLUSTER_VERTICES_BITS \| zigzag-delta`），`1734` 是那位运算；`1610-1624` `ShortestWrap` 把 delta 折到最短环绕区间；`1868-1886` 位置按每轴 bit 数打包且以 bit 中心为起点做 delta；`1150-1232` `EncodeUVFloat` 是自带指数/mantissa 的自定义浮点；`NaniteDefinitions.h:169-185` 位置 21 bit/轴、法线 15 bit、切线 12 bit+符号、UV 14 bit mantissa、颜色 8 bit、骨索引/权重 16 bit；`NaniteDefinitions.h:38` `NANITE_USE_STRIP_INDICES=1` | 同一几何在 Maho 格式下磁盘与显存约为 UE 的 3–5×：u32 索引 vs 16 bit 顶点引用是 2×，属性未压缩再叠 2–3×。直接决定显存常驻页数、PCIe 带宽与页流式有效带宽，也让 64 MiB 默认预算能容纳的页数少 3–5× | 两步：① 索引压缩——每簇顶点重编号为 `[0,NumVerts)`，索引用 16 bit（簇上限 128 顶点完全够），并在页内做 zigzag 最短环绕 delta（`ShortestWrap` 逐行可移植），索引体积减半；② 属性压缩——每簇量化：位置按簇 AABB 的 21 bit/轴（必要时 16 bit）、法线 15 bit 八面体、UV 用 `EncodeUVFloat`（14 bit mantissa）、颜色 8 bit；每簇头存 Min + 每轴 bit 数（`NaniteEncode.cpp:1004-1147` 的 `CalculateQuantizedPositionsUniformGrid` 可直接移植，含 `1016-1046` 精度启发式与 `1053-1080` 超大簇自动降精度循环）。注意 `DiscreteDominant` 的 bone index 必须走单独 16 bit 通道，不能与位置量化混在一起。验收：同资产磁盘字节下降 ≥2.5×，解码顶点位置最大误差 ≤ `1/2^21 * AABB 尺寸` |
| NM-12 | **P1-High** | 桶容量溢出静默丢弃可见几何，无 overflow 计数器/高水位告警 | `GPUDrivenShaders.h:732-737`：`Slot=atomicAdd(uCounts[Bucket],1); if (Slot>=capacity) return;`——直接丢，无任何回写；Phase2 同构（`372-377`）；CPU 侧读回只有 `GetGpuVisibleCount/GetGpuDeferredCount/GetGpuBucketCounts`（`IGPUDriven.h:779-793`），`FGPUDrivenFrameStats` 只有 `Instances/MeshRanges/DrawCalls/Visible/Scattered`（`478-496`），没有"因容量丢弃多少"字段 | `NaniteFeedback.cpp:26-53` 用 GPUMessage 读回 `(PeakNodes,PeakCandidateClusters,PeakVisibleClusters)`，与 `GetMaxNodes/GetMaxCandidateClusters/GetMaxVisibleClusters` 比较，任何峰值超容量都报 Warning 并记录 high-water mark（`131-142` `Update` 就是这套逻辑），还会在屏幕上提示 `Increase r.Nanite.MaxNodes`；`NaniteCullRaster.cpp:4104-4133` 把 `MaxCandidateClusters/MaxNodes/MaxVisibleClusters` 作为 shader 参数显式传入，`632-641` 的 buffer 分配也按这些上限来 | 几何被静默删除是"最难查"的一类 bug：画面缺一块但没有任何指标指向它，只能靠人眼比对。4 桶 × per-bucket capacity 的窗口设计下，一个材质/状态集中的场景很容易把某个桶打满 | 在 `KCount` 缓冲多留 1–2 个 word 作为"溢出计数"，shader 在 `Slot>=capacity` 时 `atomicAdd` 溢出计数而不是静默 `return`；CPU 侧把该计数读回（走已有延时计数器通道，不加阻塞读回），加进 `FGPUDrivenFrameStats`，并在 `MAHO_DO_CHECK` 下按高水位打 Warning；同时把 per-bucket capacity 从固定值改成"按上一帧实测峰值×1.25 动态上调"。验收：人为把 capacity 调小 10% 时，帧统计溢出计数非 0 且画面缺口与该计数相关；恢复容量后计数归零 |
| NM-13 | **P2-Medium** | HZB 遮挡测试用 8 角点 clip-space AABB，极度保守；无近平面裁剪变体、无像素中心 footprint、mip 选择非位运算 | `GPUDrivenShaders.h:579-636`（与 `240-296` 重复一份）：8 个角点投影到 clip 后取 UV 包围矩形，再在"矩形四角+中心"5 次采样取 MIN，用 `MipLevel=clamp(ceil(log2(max(MaxDim*0.5,1))),0,MaxMip)`；遇到 `Clip.w<=1e-4` 直接 `return false`（"不遮挡"），没有近平面裁剪的正确包围；mip 级别用 `ceil(log2())` 而非 `firstbithigh` | `NaniteHZBCull.ush:565-595` `ProjectSphere` 是 Mara & Morgan 2013 的精确 2D 多面体包围（闭式解 `t=sqrt(x²+z²-r²)`、`A=t*z+r*x`、`B=t*z-r*x`、一次除法同时得 min/max），`589-595` `SphereToScreenRect` 只在两轴各调一次；`598-638` `ProjectSphereNearClip` 处理近平面裁剪；`640-646` 正交变体；`648-704` `SphereCullFrustum` 统一三种情形并给出 `Depth`；`HZBCull.ush:71-107` `GetScreenRect` 用像素中心（注释：像素中心判定通常少画约 5% 的簇）、HZB mip0 固定半分辨率（`97-99`）、`MipLevelForRect` `40-69` 用 `firstbithigh` 求最小 mip 并对齐量化再多降一级；`135-201` `GetMinDepthFromHZB` 用 `GatherLODRed` 做 4×4 MIN 并对"一像素宽/高"做掩码 | 球在屏幕上的真实足迹是二次曲线包围的四边形，用"8 角点 AABB"会显著放大矩形（尤其球大、视场宽时），HZB 采样读到更远/更杂 texel，MIN 结果更小 ⇒ `Near16 < MinOccluder` 更难成立 ⇒ 该被遮挡的簇被保留。剔除率明显低于 UE，且随簇尺寸增大而恶化 | 把 `OccludedByPyramid` 里的"8 角点 AABB"整段替换为移植的 `SphereToScreenRect/SphereToScreenRectNearClip/SphereToScreenRectOrtho`（纯数学；只需把 `ViewToClip` 换成 Maho `uViewProj`，Reverse-Z 只影响 z、不影响 xy 投影公式），mip 选择换 `firstbithigh`（GLSL 450 用 `findMSB`）。Maho HZB 是 RGBA8 双通道 16 bit，`GatherLODRed` 优化不适用，但"像素中心 + 4×4 MIN"可照搬。验收：同场景 `Visible` 计数上升（剔除更狠）而像素输出不变；`Hzb.h` CPU 参考同步更新并加"球心投影 vs 精确包围"对拍单测 |
| NM-14 | **P2-Medium** | HZB 深度用 16 bit 定点且 round-to-nearest，MIN 归约的遮挡体可能被舍入到"更近"，存在过剔除风险 | `GPUDrivenShaders.h:104-107` 深度→RGBA8：`Depth16=uint(clamp(depth,0,1)*65535+0.5)`（四舍五入）；`387-432` HZB 下采样对 16 bit 值取 MIN 后同样写回两通道；`289-295` 比较 `Near16<MinOccluder`；`Hzb.h:9-22` 契约注释只讨论"MIN 对应更远"的方向性，未讨论量化方向 | `NaniteHZBCull.ush:135-201` 全程 fp32 采样、不做量化；`NaniteRasterizer.usf:315` 与 `1834` 的 `DeviceZ` 也是浮点直写；UE HZB 是 `R32_FLOAT` 级别精度（`SampleLevel/GatherLODRed` 直接读 float），没有任何定点截断环节 | 保守性要求遮挡体只能向"更远"舍入（Reverse-Z 下即向下取整）。当前 round-to-nearest 有一半概率把遮挡体抬到更近，`Near16<MinOccluder` 在"物体近边缘恰好压住遮挡体"时可能误判为被遮挡 ⇒ 该保留的可见簇被剔除（边缘细缝/闪烁）。16 bit 在 Reverse-Z 远端相对精度很差：near=0.1/far=∞ 时 `depth=0.1/(0.1+d)`，100 m 处 depth≈1e-3，1 LSB≈1.5e-5 相当于 1.5 m 深度跨度，量化误差足以跨越一个簇的近表面 | 最小修复：两处量化都改 `floor`（`uint(floor(clamp(depth,0,1)*65535.0))`），保证遮挡体只会向"更远"舍入、单调保守。更好：HZB 换 `R32_FLOAT`（`ReadbackTexture` 只接受 RGBA8 是调试探针约束，不该反噬生产路径），或退一步 `R16_FLOAT` 但保证 MIN 在浮点上做。验收：构造"近边缘压在遮挡体上"的合成场景，改成 floor 前后剔除数只能减少、不能增加；把该不变量写进 `Hzb.h` 契约与单测 |
| NM-15 | **P2-Medium** | 整个资产共用一个 AABB 的 UNORM16 位置量化（非每簇），大规模网格精度退化 | `IGPUDriven.h:89-112` `QuantizePosition` 以 `(Min,Extent)` 归一化到 UNORM16；`GPUDrivenModule.cpp:1935-1937` `RegisterNanoMesh` 用 `ComputeExtent(Asset.Positions)` 得到整份资产 Min/Extent，`1994-1995` 把同一 Min/Extent 写进每一个簇 range 的 xyz 通道；shader 侧 `GPUDrivenShaders.h:842` 用 `Range.Min.xyz+aPosition*Range.Extent.xyz` 解码；流式路径同样用 `Asset.MeshMin/MeshExtent`（`5781-5782`） | `NaniteEncode.cpp:1004-1147` 是每簇量化：全局 `QuantizationScale` 由精度设置决定（`1016-1046` 启发式 `7-round(avg(log2(extent)))`，下限 4），每簇再算自己的 `IntClusterMin` 与每轴 `NumBitsX/Y/Z`（`1114-1120`），顶点减簇最小值后按最少位宽打包（`1129-1134`），并把簇包围盒吸附到量化栅格（`1139-1140`），最后 `Cluster.QuantizedPosStart/Precision` 供解码；`NaniteDefinitions.h:169` 上限 21 bit/轴（`3*21=63<64`） | UNORM16 对 20 m 网格是 0.3 mm（可接受），但对 2 km 地形/建筑是 3 cm——正好是"接缝裂开"和"法线抖动"的量级。且精度不随 LOD 提升：最细与最粗 LOD 共用同一量化格，等于放弃"靠近时更精确"这一虚拟几何核心优势 | 把 range 的 Min/Extent 从"资产 AABB"改为"簇 AABB"（80 B range 的 xyz 已够用，w 被 `SelfError/ParentError` 占用，因此误差需另挪字段，或在 range 之外加一张每簇 24 B 量化表）。量化位宽按 UE 的 21 bit 打包（3 个 21 bit 塞进 8 字节），并用 `CalculateQuantizedPositionsUniformGrid` 的精度启发式选全局 scale。注意流式页"共享顶点必须编码成同样 8 字节"的不变量（Maho 注释 `5768-5769` 有强调）在"每簇量化"下不再成立——共享顶点会因所属簇不同而量化到不同值，因此必须在页内以"页 AABB"为量化域（比资产 AABB 小得多），把不变量降级为"页内一致"。验收：2 km 资产顶点重建误差 < 1 mm；页内共享顶点 8 字节完全一致（逐字节对拍） |
| NM-16 | **P2-Medium** | VisBuffer 字段宽度不一致（写入 16 bit，解析拒绝 ≥4096），无 64 bit VisBuffer/无深度分桶/无材质分桶与 2×2 quad shading | `GPUDrivenShaders.h:1264` 写入 `((vRangeId&0xFFFF)<<16)\|(vTriangleId&0xFFFF)`；解析端 `1407-1410` 却用 `if (RangeId>=4096u) discard;` 拒绝——写入允许到 65535，解析只接受 4095（且 4096 与 `KGPUDrivenMaxMeshRanges=4096` 是巧合耦合）；格式是 `R32G32_UInt`（`1281-1295`）；Pass 2 是逐像素 discard 的全屏着色（`1395-1529`），用解析梯度做 `textureGrad`，但没有 2×2 quad 着色、没有材质 bin、没有 depth bucketing | `NaniteCullRaster.cpp:6076` 的 VisBuffer64 是 64 bit（`PixelFormat64`），同时带 `Atomic64Compatible`；`NaniteDefinitions.h:20-21` `NANITE_NUM_DEPTH_BUCKETS_PER_BLOCK_BITS=8` 与 `NaniteClusterCulling.usf:340-353` `DepthToBucket`（log2 分布，注释明确比线性好）说明 UE 把可见簇按深度分桶以提升局部性；`NaniteDefinitions.h:279-282` 的 `SHADING_BIN_*` 与 `FNaniteShadingBinMeta(584-597)` 是材质/像素分桶着色；`NaniteRasterizationCommon.ush:303-360` `TNaniteWritePixel` 的 2×2 quad 语义（`QuadActiveAnyTrue` 在 `NaniteRasterizer.usf:2745`） | (a) 4096 硬上限让一个资产最多 4096 簇，而 10 层 DAG 在 128 三角/簇下很容易超过；(b) 逐像素 discard 无法复用 2×2 quad 的导数/材质求值，helper lane 浪费约 3/4 着色算力，也没有材质分桶带来的状态排序收益；(c) 没有深度分桶意味着光栅与着色的内存局部性差 | ① 立刻消除宽度不一致：解析端上限改为从 CPU 侧上传的真实 range 数（`uView.uParams.z`），不再硬编码 4096；② VisBuffer 升级为 `R32G32B32A32_UInt` 或 `R32G32_UInt` + 并行 16 bit 深度附件，`RangeId` 扩到 20 bit、`TriId` 保持 12–14 bit；③ 着色改按像素的 2×2 quad 协作：一个线程组处理 8×8 像素块，先 ballot 哪些像素同簇，再统一求材质，helper lane 只做梯度；④ 引入材质 bin（Maho 已有 `MaterialId`、`FGPUDrivenMaterialGpu 64B`）把同材质像素聚到相邻 bin。验收：1e6 像素 resolve 着色耗时下降 ≥30%，超范围 RangeId 不再静默 discard（改可观测计数） |
| NM-17 | **P2-Medium** | 顶点槽位只追加不复用，全局寻址导致跨级共享顶点被多页重复上传（显存放大） | `NanoMeshBuilder.h:1617-1635`：每个"移动过的"顶点都 `Asset->Positions.push_back(Working.Position)` 并获得全新槽位，只有未移动顶点才保留 `SourceIndex`（`1627-1631`）；因为 Indices 全局寻址（`FNanoCluster::VertexOffset` 恒 0），每层新产生顶点都永久留在 `Positions`；流式侧 `StreamPageIn`（`5798-5810`）把全局索引 rebase 成页内局部索引，但页的 `VertexCount` 来自"该页所有索引的 min..max 跨度"（`NanoMeshBuilder.h:2195-2232`），因此粗页与细页会各自上传同一批共享顶点 | 每个 `FCluster` 自带私有顶点池（`Cluster.h:130+` 的 `Verts/Indexes`，`Cluster.cpp:34-160` 的 `AddVert` 用 `FHashTable` 按位置去重、`FindVert` 查重），父簇不引用子簇顶点；`NaniteEncode.cpp:1626-1734` 的顶点引用是页内簇局部索引（`PageClusterIndex<<bits \| delta`），所以"一页一次上传"天然不重复；`NaniteEncode.cpp:2477-2503` `BuildVertexMaps` 再按页做一次跨簇顶点去重 | 设每层 50% 顶点保持不动，8 层后 `Positions` 约为原始顶点的 1.5–2.5 倍（每层新增 50%），叠加"页跨度"效应后显存进一步膨胀。UE 的簇私有顶点池让总顶点数约等于 `Σ每层簇顶点数`，且每层随简化下降，总量收敛。300k 顶点资产 Maho 可能到 700k+ 槽位（约 8.4 MB 未压缩 / 5.6 MB 量化后），UE 同资产约 1.5–2 MB | ① 短期：`SimplifyGroup` 物化时做"位置+属性哈希去重"（复用 `SamePosition`，`NanoMeshBuilder.h:123-126`），把与已存在槽位逐位相同的移动顶点映射回旧槽位；② 中期：`FNanoCluster` 增 `FirstVertex/VertexCount` 的簇局部顶点窗（放弃全局寻址，`VertexOffset` 不再是 0），每簇自带顶点、父簇不引用子簇——UE 模型，也是编码压缩（16 bit 页内引用）的前置条件；③ 页 `VertexCount` 随之变成"页内簇顶点并集"，需在页构建时做一次并集去重。这会破坏 `INanoMesh.h:199-206` 的全局寻址 ABI 契约，属破坏性变更，需版本升级。验收：同资产 `Positions` 槽位数下降 ≥40%，且"零裂缝"不变量仍成立（未移动顶点必须保持原槽位这条要保留） |
| NM-18 | **P2-Medium** | 正交/阴影视图下 LOD 投影公式失效（`ProjScale` 只取 `vp[1][1]` 且下限 0.1） | `GPUDrivenShaders.h:530` `ProjScale=max(abs(uView.uViewProj[1][1]),0.1)`，`195` 同构；`GPUDrivenModule.cpp:1587` 的 CPU 孪生逐字复刻；`bDepthOnly` 的阴影视图（`IGPUDriven.h:339-347`）复用同一个 cull kernel，于是 CSM 每个级联都用这个"伪透视"尺度做 LOD 切割 | `NaniteClusterCulling.usf:242-246` `GetProjectedEdgeScales` 第一件事就是正交早退：`if (NaniteView.ViewToClip[3][3]>=1.0f) return float2(1,1);`；透视分支 `247-286` 用视前向点积与球锥几何算出真正 min/max 边缘尺度（含近平面夹紧 `264-275`）；UE 还通过 per-view 的 `LODScale/LODScaleHW` 区分主视图与阴影视图 | 正交视图下 `abs(vp[1][1])` 与真实像素尺度无关，LOD 切割退化成任意常数比较：可能把整个级联推到最粗 LOD（阴影分辨率丢失）或最细（阴影 pass 成本爆炸）；下限 0.1 还会在极端投影下掩盖问题。CSM 通常占 Nanite 光栅成本很大一块，问题会直接体现在阴影质量或阴影 pass 帧时间 | 移植 `GetProjectedEdgeScales` 全文替换 `ProjScale`：输入改 `(球 world 中心/半径,ViewForward,NearPlane,ViewToClip)`，输出 `float2(min,max)` 边缘尺度；正交早退直接返回 `(1,1)` 并让 LOD 阈值退化为物体空间尺寸比较。给 `FGPUDrivenViewDesc` 加 per-view `LODScale`（主视图与阴影各自可调）。三处拷贝（cull/phase2/CPU 孪生）必须同步替换——建议抽成 `GPUDrivenShaders.h` 里的单一片段字符串常量，由三处拼接，从结构上消除三份拷贝。验收：CSM 4 级联在"正交+同一资产"下可见簇数随级联距离单调下降；CPU 孪生与 shader 对同一输入输出逐位一致 |
| NM-19 | **P3-Low** | 包围球用算术均值中心（非 Ritter/最小包围球），且 `NormalCone` 算了却完全未被消费 | `NanoMeshBuilder.h:159-184` `MakeSphere` 用"算术均值中心 + 最大距离"作半径（注释自称"按构造证明包含"，只保证包含、不保证紧）；`190-241` `MakeCone` 算面积加权轴 + 最差 dot 得到合法法锥；但 GPUDriven 的 80 B range 只有 `Min/Extent/LocalBounds/ParentBounds` 四个 vec4（`GPUDrivenInternal.h:141-167`），没有 cone 字段，`IGPUDriven.h` 整条链路从未读取 `NormalCone` ⇒ 法锥是死数据 | `Sphere.cpp:12` 明确实现 `[Ritter 1990, An Efficient Bounding Sphere]`，通过 `TSphere(points,count)` 构造（`Sphere.h:80, 368-369`）；`Cluster.cpp:911-947` 用 `FSphere3f(Positions)` 得紧包围球，并同时保留 `FBounds3f(922)`、`SurfaceArea(943-944)`、`EdgeLength(927-946)` 三份不同用途度量；`Sphere.h:394-405` 还提供 `ComputeBoundingSphereForCone`（锥→球） | 松球让 HZB 屏幕矩形变大、剔除变保守（直接减少可剔除簇数）；法锥算了不用意味着白付构建成本，且放弃"整簇背向相机"这一最便宜的剔除（对封闭薄壳/植被尤其有效） | ① `MakeSphere` 换 Ritter 增量构造（两遍：先取 x/y/z 极值对里最远的一对定初始球，再一遍扩张），纯数学十几行；② 把 `FNanoNormalCone` 真正接进 ABI：range 腾出位置存 cone axis + cutoff（octahedral 16 bit×2 + 8 bit cutoff 塞进一个 u32），cull 加"相机在锥的背向半空间 ⇒ 整簇背向 ⇒ 剔除"判定。验收：包围球半径平均下降 ≥10%（偏斜分布样本）；背面剔除在封闭资产远景额外剔除 ≥20% 簇且像素不变 |
| NM-20 | **P3-Low** | 无 trim/LOD 过渡平滑，阈值跨越时整簇硬切换 | `GPUDrivenShaders.h:220` cut 是纯布尔 `(SelfProj<=T)&&(ParentProj>T)`，选中/不选中之间没有任何过渡项；VisBuffer Pass 1 直接按命令绘制，片元着色里也没有基于投影误差的抖动（`1525-1528` legacy 分支与 `1520-1523` linear 分支都没有） | `NaniteEncode.cpp:2177-2178` 与 `946` 存在 `Group.bTrimmed` 概念（trim 掉的组在页分配与层级构建中被跳过）；`NaniteClusterCulling.usf:313-338` `SmallEnoughToDraw` 用 `LODScaleHW` 与投影尺度做连续比较，配合 per-view `LODScale` 可做连续偏置；`NaniteDefinitions.h:193` `NANITE_CULLING_FLAG_FALLBACK_RASTER` 与 VSM 的 `bDetailGeometry` 路径说明 UE 在"要不要画"上留了比布尔更多自由度 | 阈值附近来回移动相机时，一簇几何整块出现/消失，视觉上是经典 LOD popping。Maho 的误差链保证切换"几何差异 ≤ 阈值"，popping 幅度被约束，但仍可见（尤其细长/高频几何） | 在 VisBuffer Pass 2 着色里加基于"当前簇误差/阈值"的屏幕门限 dither（Bayer 或蓝噪 + discard），让细簇在接近切换阈值时按比例减少覆盖像素；粗簇始终保留（它本来就会被画），形成"细簇逐渐淡出"过渡。VisBuffer 已保证每像素一次着色，dither 不增加着色成本，只增加少量 discard。验收：相机沿直线穿过 LOD 边界时连续 60 帧像素差峰值下降 |

### 3.5.4 可复用 UE 5.6 数学/算法移植清单（22 项）

| 编号 | 算法 | UE 路径:行号 | 符号 | 复用级别 | 关键公式 / trick | 剥离 UE 耦合的落地方式 |
|---|---|---|---|---|---|---|
| NM-R01 | `ProjectSphere / SphereToScreenRect`（Mara & Morgan 2013 球体 2D 多面体精确包围） | `Engine/Shaders/Private/Nanite/NaniteHZBCull.ush:565-595`；近平面 `598-638`；正交 `640-646` | `ProjectSphere`、`SphereToScreenRect`、`t=sqrt(x²+z²-r²)`、`A=t*z+r*x`、`B=t*z-r*x`、`ResultScale=ViewToClip[0][0]` | **direct-port** | `t=sqrt(x²+z²-r²)`；`A=t*z+r*x`；`B=t*z-r*x`；`Min=(t*x-r*z)*B`；`Max=(t*x+r*z)*A`；结果 `*=ResultScale/(A*B)`（用 A·B 作公分母只做一次除法） | 直接替换 `GPUDrivenShaders.h:579-636` 的 8 角点 AABB；GLSL 450 把 `float4x4` 换成 Maho `uViewProj`，Reverse-Z 只影响 z、不影响 xy 公式。全部 8 次乘加 + 1 次 sqrt + 1 次 rcp，比 8 次 `mat4*vec4` 还便宜 |
| NM-R02 | `GetProjectedEdgeScales`（球锥→屏幕 min/max 边缘尺度，含正交早退与近平面夹紧） | `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:240-286` | `GetProjectedEdgeScales`、`Center/Radius`、`ZNear`、`DistToClusterSq`、`Z=dot(ViewForward,Center)`、`X=sqrt(DistToClusterSq-Z²)`、`DistToT=sqrt(DistToClusterSq-R²)`、`ScaledCosTheta/ScaledSinTheta`、`By/Ty`、`Bx` | **direct-port** | `DistToT=sqrt(max(0,abs(C)^2-R^2))`；`By=(R*X+DistToT*Z)/abs(C)^2`；`Ty=(-R*X+DistToT*Z)/abs(C)^2`；近平面 `H=ZNear-Z`、`Bx=max(X-sqrt(R^2-H^2),0)`、`By=ZNear*rsqrt(Bx^2+ZNear^2)`；正交 `return (1,1)` | 替换 `GPUDrivenShaders.h:195/530` 的 `ProjScale=abs(uViewProj[1][1])`；Maho LOD cut 是"误差(米)×投影尺度/距离"，这个函数给出"投影尺度(像素/米)"，量纲正好对接；副作用是同时得到 min/max，可用于 HW/SW 光栅分流 |
| NM-R03 | `MipLevelForRect` + `GetScreenRect` 像素中心足迹 | `Engine/Shaders/Private/Nanite/NaniteHZBCull.ush:40-69, 71-107, 135-201` | `RectPixels`、`DesiredFootprintPixels=4`、`MipOffset=log2(Desired)-1`、`MipLevelXY=firstbithigh(RectPixels.zw-RectPixels.xy)`、`HZBTexels` | **direct-port** | `MipLevel=max(max(x,y)-MipOffset,0)`；若 `(zw>>Mip)-(xy>>Mip)>MaxPixelOffset` 则 +1；`HZBTexels=Pixels>>1` 再 `>>=HZBLevel` | 替换 `GPUDrivenShaders.h:272-277` 的 `ceil(log2())`；`firstbithigh` 是全速指令、`log2` 约 1/4 速；"对齐量化可能吞掉最多 2^k-1 像素，因此再降一级"是保证保守性的关键；注释给出的"像素中心判定少画约 5% 簇"是可验证收益 |
| NM-R04 | `SetupTriangle` 定点软件光栅器（half-space 边函数 + Top-Left 规则 + 解析重心梯度 + 深度平面） | `Engine/Shaders/Private/Nanite/NaniteRasterizer.ush:5-26, 28-130, 132-300` | `FRasterTri`、`SubpixelSamples=256`、`Edge01/Edge12/Edge20`、`DetXY`、`bBackFace`、`C0/C1/C2`、`ScaleToUnit`、`DepthPlane`、`Barycentrics_dx` | **direct-port** | `DetXY=Edge01.y*Edge20.x-Edge01.x*Edge20.y`；`C0=Edge12.y*V1.x-Edge12.x*V1.y`；`ScaleToUnit=SubpixelSamples/(C0+C1+C2)`；`C -= saturate(e.y+saturate(1-e.x))`（Top-Left 一个表达式）；`DepthPlane={V0.z,V1.z-V0.z,V2.z-V0.z}*ScaleToUnit` | Maho 完全没有 SW 光栅路径；Rect 策略约 60 行、纯浮点无 UE 类型，可直接落成 GLSL 450 compute（每 workgroup 一簇，subgroup ballot 早退）。`C0/C1/C2` 除以 256 是无损的（2 的幂），这是定点确定性的关键 |
| NM-R05 | `TSlidingWindowVertexCache`（warp 协作的顶点滑窗缓存） | `Engine/Shaders/Private/Nanite/NaniteRasterizationCommon.ush:225-291` | `CachedVert`、`NumCached`、`TriangleVerts[3]`、`PullExisting/PullRemaining`、`WaveReadLaneAt`、`WaveActiveMax`、`InvalidMask=WaveBallot`、`NumTrisCached=firstbitlow` | **reference-only** | 滑窗 `(NumCached,NumCached+32]`；顶点 v 的 lane 为 `(lane-FirstUncachedLane)&31+NumCached`；命中判定 `VertIndex<NumCached`（无需哈希）；`WaveBallot + firstbitlow` 一次得到"有多少三角形能完整命中" | Maho VisBuffer VS 是"每顶点一次 SSBO 拉取"（`GPUDrivenShaders.h:1236-1238`），未利用索引局部性。移植前提是簇内索引约束在 32 窗口内（UE 在 `ConstrainClusterFIFO` 保证）；GLSL 450 需 subgroup 扩展，不可用则退化为 groupshared |
| NM-R06 | `FQuadricAttr / TQuadricAttr`（Hoppe 1999/2000 带外观属性的 QEM）+ 体积约束 | `Engine/Source/Developer/MeshSimplifier/Private/Quadric.h:159-160, 232-320, 326-352, 357-384, 451-575`；`Quadric.cpp:694-760, 791-890, 1008-1065` | `QScalar=double`、`FQuadric`、`FQuadricAttr`、`VOLUME_CONSTRAINT`、`TQuadricAttr` 的 `g[i][3]/d[i]`、`FQuadricAttrOptimizer` 的 `BBt/Bd` | **direct-port** | 位置项 `nxx,nyy,nzz,nxy,nxz,nyz,dn(vec3),d2,a`；属性项 `g[NumAttr][3],d[NumAttr]`；体积项 `nv(vec3),dv`；优化 `M=N-BB^T/a`、`b=Bd/a-dn`、`p=M^{-1}b`；体积约束用 4×4 鞍点 `[[M,nv],[nv^T,0]]` | Maho `FQuadric`（`NanoMeshBuilder.h:396-484`）只有 10 个系数、只有位置项；`Quadric.h` 是纯模板数学，只需 `TVec3→FVec3`、保留 `QScalar=double`。属性数量增加时只增加秩 1 项，矩阵不增大 |
| NM-R07 | `FEdgeQuadric` + 属性不连续边约束 | `Engine/Source/Developer/MeshSimplifier/Private/Quadric.h:163-213, 300-320`；`MeshSimplify.cpp:117-181` | `p01=p1-p0`、`n=normalize(p01×FaceNormal)`、`a=Weight*abs(p01)`、`nxx=a*n.x²...`、`Dist=-(n·p0)`、`dn+=a*(-p0)-(a*Dist)*n`、`d2+=a*(p0·p0)-(a*Dist)*Dist` | **direct-port** | 不是用一个平面，而是用"包含该边、法线垂直边且垂直面法线"的平面（`n=p01×faceNormal`），误差只在"离开这条边"时增长；a 按边长加权，使不同长度边可比；重复计数折减 0.5 让"同一条属性缝两侧"只罚一次 | Maho `CollectCandidates`（`1731-1747`）已统计 `EdgeUse`，但把 `Entry.second!=2` 的边直接排除（不折叠也不惩罚）。这个 quadric 让"开口边/非流形边"保持位置但允许邻域折叠，是修复"UV 缝被抹平"的标准手段；边界锁解决跨组裂缝，组内 UV 缝仍会丢，正好补上 |
| NM-R08 | `FFloat32` 指数位归一化（损失函数量纲归一 + 浮点精度保护） | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:466-482` | `TriangleSize=sqrt(SurfaceArea/NumTris)`、`CurrentSize(FFloat32)`、`DesiredSize(0.25f)`、`Exponent=clamp(Desired.Exp-Current.Exp,-126,127)`、`PositionScale`、`TargetError*=PositionScale` | **direct-port** | 只改浮点数的指数位（不改尾数），`FloatScale=2^(exponent difference)`，一次位运算代替乘法链；`Exponent+127` 填入 `FloatScale.Components.Exponent` | Maho 直接用世界坐标做 quadric 累加（`1541-1567`），误差阈值是绝对米数，毫米级小件与公里级地形共用一套 epsilon，易触发 `KQuadricDeterminantEpsilon` 误判与 float 精度塌陷。指数缩放位精确无损，不破坏确定性 |
| NM-R09 | Nanite 属性权重表（法线/切线/颜色/UV/骨骼各自最优惩罚尺度） | `Engine/Source/Developer/NaniteBuilder/Private/Cluster.cpp:484-537` | `Normal=(1,1,1)`、`TangentX=(0.0625,0.0625,0.0625)`、`TangentYSign=0.5`、`Color=(0.0625)×4`、`UVWeight=1/(128*TriangleUVSize)`、`BoneInfluence=0` | **direct-port** | `TriangleUVSize=max(sqrt(UVArea/NumTris),THRESH_UVS_ARE_SAME)`；UV 权重含义是"1 像素 UV 误差=1/128 世界单位误差"；骨骼权重全 0 是"用代价函数表达离散语义"的技巧 | Maho 的 `ENanoInterpolationType`（`INanoMesh.h:97-103`）只表达"如何混合"，不表达"折叠时代价多大"。这张表把语义与代价接上：法线最贵、切线与颜色便宜 16 倍、UV 按密度自适应、离散属性 0；建议保留 Maho 显式 `DiscreteDominant` 分支，同时把权重 0 作为 quadric 输入 |
| NM-R10 | `BuildLocalityLinks`（Morton + 并查集 island run + 双向 16 邻域找 5 个最近邻） | `Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.h:82-226` | `SortKeys`、`RadixSort32`、`IslandRuns`、`MaxLinksPerElement=5`、每方向最多 16 次迭代 | **direct-port** | `SortKeys=MortonCode3(x*1023)\|MortonCode3(y*1023)<<1\|MortonCode3(z*1023)<<2`；`IslandRuns` 由 `DisjointSet.Find` 的连续段生成；遇同 island 或不同 GroupID 就跳到 run 边界；每元素维护 top-5 最近邻（插入排序 5 次比较） | Maho 的 Morton（`NanoMeshBuilder.h:129-157`）只做"排序+顺序切块"，没利用"并查集连通分量+最近邻补边"；这段能给贪心分组建出真正图结构，从而把组规模提到 8..32 并用图代价分组。纯自研、不依赖 METIS，完全符合零第三方红线 |
| NM-R11 | `FGraphPartitioner` 递归二分 + 确定性收敛（`PartitionStrict`） | `Engine/Source/Developer/NaniteBuilder/Private/GraphPartitioner.cpp:126-282, 284-352`；k-way `34-124` | `BisectGraph`、`PartitionStrict`、`TLocalWorkQueue`、`PartitionWeights[]={ (T/2)/T, 1-(T/2)/T }`、`TargetPartitionSize=(Min+Max)/2`、`METIS_OPTION_UFACTOR=bLoose?200:1`、`SwappedWith`、`Ranges.Sort()` | **reference-only** | 原地前后对撞分割：Front 从前往后跳过 0 类、Back 从后往前跳过 1 类，交换 `min(Front,Back)` 位置元素，并把交换关系记进 `SwappedWith` 以便子图重映射；`UFACTOR=200` 允许 20% 不均衡 | METIS 是第三方（Maho 禁用），但结构可完整借用：递归二分 + 目标权重 + 原地对撞 + 子图重映射 + 事后 `Ranges.Sort` 保确定性。Maho 需要"不用 METIS 的等价物"：bisect 判据换"按 Morton 中位数切 + 一次边界元素贪心移动"（Kernighan-Lin 风格局部改进） |
| NM-R12 | `ClusterDAG::FindCut`（堆驱动 DAG 切割 + TargetOvershoot 过冲） | `Engine/Source/Developer/NaniteBuilder/Private/ClusterDag.cpp:949-1061` | `FBinaryHeap<float> Heap`、`Heap.Add(-RootCluster.LODError,RootIndex)`、`bHitTarget=CurNumTris>TargetNumTris\|\|MinError<TargetError`、`TargetOvershoot`、`VisitedGroups` 位图 | **direct-port** | 把 `LODError` 取负放进最小堆，堆顶就是"最应该被替换的粗簇"；每次弹出把它生成组的子簇全部压入并按 `NumInstances` 累加三角形数；`TargetOvershoot` 先多展开一点再多折叠到精确目标，避免离散粒度欠调 | 这是"给定误差预算求 LOD 切割"的离线参考实现，可作为 NanoMesh 资产验证工具（不是运行时路径）：用它在 CPU 产生精确切割，与 GPU 逐簇投影切割对拍，正好暴露 NM-01 的父子同绘缺陷 |
| NM-R13 | `CalculateQuantizedPositionsUniformGrid`（每簇 21 bit/轴量化 + 精度启发式 + 超限自动降级） | `Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp:1004-1147` | `MaxPositionQuantizedValue=2^21-1`、`PositionPrecision=7-round(avg(log2(extent)))`（下限 4）、`QuantizationScale=2^precision`、`NumBitsX/Y/Z=CeilLogTwo(Max-Min+1)`、包围盒吸附 | **direct-port** | `precision=7-round(avg(log2(clusterExtent)))`（分辨率与几何密度同阶）；若 `abs(Max-Min)>21bit` 则 `Scale*=0.5` 并 `precision--`（最多 100 次）；每轴独立 `ceilLogTwo` 而非统一取最大轴，可省 1–2 bit/顶点；包围盒对齐到量化栅格使"解码位置-包围盒"误差为 0 | 直接替换 `IGPUDriven.h:89-112` 的"整资产 AABB + UNORM16"；三步都可单独复用：精度启发式、超限降级循环、包围盒吸附（避免半 LSB 恒定偏移在深度比较上可见） |
| NM-R14 | 16 bit 顶点引用 + `ShortestWrap` 最短环绕 zigzag delta | `Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp:1610-1624, 1626-1734, 1868-1886` | `VertexRefData`、`PageClusterIndex<<NANITE_MAX_CLUSTER_VERTICES_BITS`、`EncodeZigZag(ShortestWrap(VertexIndexDelta,8))`、`ShortestWrap(Value,bits)`、`EncodeZigZag(X)=(X<<1)^(X>>31)` | **direct-port** | `ShortestWrap` 把 delta 折到 `[-2^(bits-1),2^(bits-1))`：加法后减去 `2^bits` 若更靠近 0 就取它；zigzag 后所有小绝对值变成小无符号数，变长编码/前缀和压缩才有意义 | Maho 索引是裸 u32 且全局寻址，没有页内/簇内局部化。引入"16 bit 页内顶点引用"绕不过两个问题：跨簇 delta 跳变（环绕折叠）、负 delta 符号（zigzag）；这两段各约 10 行 |
| NM-R15 | `EncodeUVFloat`（[0,1] 为 denormal 的自定义浮点 UV 编码） | `Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp:1150-1232` | `exponent bits=5`、`mantissa bits=14`、`DecodeUVFloat` | **direct-port** | 若 `abs(v)<1` 进入 denormal 区以获得均匀精度：尾数全部用于小数部分，得到均匀 `2^-14`；超过 1 后退化为普通指数浮点；解码是位运算 + 一次乘法 | Maho UV0 是 `FVec2(8B)` 或 UNORM16 对（4B）。UNORM16 在 [0,1] 均匀，但 UV 常需 >1 平铺或负数，UNORM 直接截断；fp16 在 [0,1] 只有 10 bit 尾数。这个自定义 float 是"[0,1] uniform、[1,∞) 指数型"的两全方案，是 14 bit 装下 UV 的关键 |
| NM-R16 | 优先级打包 + 父页传播的原子请求（Nanite 流式请求协议） | `Engine/Shaders/Private/Nanite/NaniteStreaming.ush:9-48`；`NaniteStreamingManager.cpp:2980-3073` | `FStreamingRequest{RuntimeResourceID_Magic,PageIndex_NumPages_Magic,Priority_Magic}`、`NANITE_MAX_PRIORITY_BEFORE_PARENTS`、`WaveInterlockedAddScalar_` | **direct-port** | `Priority=clamp((Category<<30)\|(asuint(fPriority)>>2),1,0xFFFFFFE0)`；`PageIndex_NumPages=(StartPageIndex<<NANITE_MAX_GROUP_PARTS_BITS)\|NumPages`；计数存在 `[0]` 的 `RuntimeResourceID_Magic` 里；`asuint(f)>>2` 保持浮点大小关系（正浮点位模式单调），丢最低 2 bit 换 30 bit 空间 | Maho 反馈是"每实例一条 `(AssetId<<16)\|PageIndex`"，无优先级、无范围、无父页。三个设计点都可直接搬：浮点→整数优先度几乎免费；上限留 32 个值给父页 +1；计数存第 0 条记录使整个 buffer 只有一种记录类型，读回时 `Ptr[0]` 就是数量 |
| NM-R17 | 多缓冲 GPU 读回（`FReadbackManager`：`LockLatest/QueueReadback`，1 帧延迟且永不阻塞） | `Engine/Source/Runtime/Engine/Private/Rendering/NaniteStreamingManager.cpp:1015-1127` | `ReadbackBuffers[NumBuffers]`、`NextReadBufferIndex`、`NumPendingBuffers`、`LockLatest`、`QueueReadback` | **adapt-interface** | `LockLatest`: `while(NumPendingBuffers>0 && ReadbackBuffers[idx].Buffer->IsReady()) { Latest=...; idx=(idx+1)%Num; --NumPending; }`；`QueueReadback`: `if (NumPending==Num) return;` | Maho 反馈读回已是"持久映射+invalidate+memcpy"（无 `WaitIdle`），但读的是"本帧刚写入"的同一 buffer，存在读写竞争（只能靠 RDG slot 序列侥幸避开）。UE 用 N 个独立 buffer + "只取已就绪最旧一个"，天然 1–2 帧延迟但绝不阻塞，队列满直接丢弃而不是等待 |
| NM-R18 | LRU + referenced-this-update 位 + `CompactLRU` | `Engine/Source/Runtime/Engine/Private/Rendering/NaniteStreamingManager.cpp:3075-3128, 3130-3220` | `LRU_INDEX_MASK=0x7FFFFFFF`、`LRU_FLAG_REFERENCED_THIS_UPDATE=0x80000000`、`RegisteredPageIndexToLRU[]`、`LRUToRegisteredPageIndex[]`、`MoveToEnd`、`CompactLRU`、`VerifyLRU` | **direct-port** | `MoveToEnd`：旧位置置 `INDEX_NONE`，页追加尾部并带 referenced 位；`CompactLRU`：单趟把非 `INDEX_NONE` 项前移并重建双向映射；`VerifyLRU` debug 下全量一致性校验 | Maho LRU 是"每次淘汰全量扫描找最小 `LastUsedFrame`"（`GPUDrivenModule.cpp:5928-5950`），O(驻留页数)/次且无法表达"这一帧被引用过"。把标记位塞进索引高位，一次 32 bit 读取同时得到"是否本帧引用"与"LRU 位置"；压缩用读写双指针单趟，避免链表指针追逐 |
| NM-R19 | 批量页安装：per-GPU-page "最后写入者胜出" + uninstall 全部先于 install | `Engine/Source/Runtime/Engine/Private/Rendering/NaniteStreamingManager.cpp:1942-2060` | `GPUPageToLastPendingPageIndex(TMap<GPUPageIndex,PendingPageIndex>)`、`BatchNewPageKeys(TSet<FPageKey>)`、`ResidentPageMap`、`InstallGPUPage` | **adapt-interface** | 次序：清 `ResidentPageMap` → 全部 `UninstallGPUPage(bApplyFixup=!BatchNewPageKeys.Contains(...))` → 重建 `ResidentPageMap` → 逐页 `Install`（只处理 `PendingPageIndex==LastPendingPageIndex`） | Maho 安装/淘汰逐页即时完成（`StreamPageIn/EvictPage` 各自 Free+Upload+RefreshRangeFlags），同帧"淘汰页 A、安装页 B 到同一窗口"存在顺序敏感竞争。UE 先把本帧所有页级变更聚合再应用：同 GPU 页多次写只保留最后一次，所有卸载先于所有安装；顺带把 N 次整表 range 重传合并成 1 次 |
| NM-R20 | `BVH_SortNodes` + `BuildHierarchyTopDown`（等深 4 叉层级 + SAH 选轴） | `Engine/Source/Developer/NaniteBuilder/Private/NaniteEncode.cpp:3386-3394, 3396-3458, 3465-3520, 941-1002` | `BVH_Cost`、`BVH_SortNodes`、`BuildHierarchyTopDown`、`FHierarchyNode`、`PackHierarchyNode` | **direct-port** | `BVH_Cost=Σ节点包围盒表面积(SAH)`；`BuildHierarchyTopDown`：`TopSize` 取使 `TopSize*Fanout<=N` 的最大幂；`ChildSizes[4]=Small+min(Excess,MaxExcessPerChild)` 从后往前分配余数；每层做 `FanoutBits` 次二分排序，每桶内试 x/y/z 轴取 SAH 最小；`FFloat16` 打包 min/max 两个 LODError 进一个 u32 | Maho 完全没有节点层（唯一层级是 `GPUDrivenShaders.h:1642-1702` 那个不下降的实例掩码）。这段是从"簇组"造出"层级"的完整参考：等深树保证最坏深度可控，SAH 选轴保证同层节点紧凑，位域打包保证节点小（52 dword=208 B） |
| NM-R21 | `FSphere3f` 点集包围球（Ritter 1990）与 `ComputeBoundingSphereForCone` | `Engine/Source/Runtime/Core/Private/Math/Sphere.cpp:12`；`Sphere.h:80, 368-369, 394-405` | `TSphere(const TVector<T>* Points,int32 Count)`、`ComputeBoundingSphereForCone(Origin,Dir,R,CosAngle,SinAngle)` | **direct-port** | Ritter：先找 x/y/z 方向最远的一对点定初始球（覆盖最坏情况），第二遍对每个点球外扩张——两遍 O(n)，平均比最小包围球大不到 5%；锥→球：`CosAngle>0` 时 `Center=Origin+Dir*R*cos`、`Radius=R*sin`；否则 `Center=Origin+Dir*(R/(2cos))`、`Radius=R/(2cos)` | Maho `MakeSphere`（`NanoMeshBuilder.h:163-184`）是"均值中心+最大距离"，对偏斜分布可松至 2×；Ritter 两遍扫描、无第三方、无递归。`ComputeBoundingSphereForCone` 正好把已算出但从未使用的 `FNanoNormalCone` 变成可用剔除球 |
| NM-R22 | `DepthToBucket`（log2 分布的深度分桶） | `Engine/Shaders/Private/Nanite/NaniteClusterCulling.usf:340-353` | `A=1/(log2(MaxZ)-log2(MinZ))`、`B=-log2(MinZ)*A`、`T=log2(clamp(Z,MinZ,MaxZ))*A+B`、`Bucket=clamp(floor(T*NANITE_NUM_DEPTH_BUCKETS_PER_BLOCK),0,N-1)` | **direct-port** | 深度取 log2 后线性映射；clamp 到 `[MinZ,MaxZ]` 避免 `log2(0)=-inf` 与 `log2(负数)=NaN` | Maho 有 4 个"渲染状态桶"但没有深度桶，光栅与着色的内存局部性靠运气。UE 注释明确对比 log2 vs 线性并选前者，因为透视投影下屏幕面积按 `1/z` 分布，log2 分桶才能让每桶像素数大致均匀；移植成本 5 行 |

### 3.5.5 Maho 值得保留的架构亮点

1. **机制纯化到极致且可验证**：`NanoMesh.dll` 的 PE 导入表被约束在 `MahoCore+CRT+KERNEL32`（`INanoMesh.h:6-13`），断言在头文件里（`INanoMesh.h:395-407`），Asset 依赖改为运行时探测（`NanoMeshModule.cpp:88-92`）。这使烘焙器能在 CLI/headless 跑，是测试与工具链的巨大优势，不要为了抄 UE 而引入 RHI 依赖。
2. **确定性由构造保证**：每个阶段都有全序（Morton+三角形号 `NanoMeshBuilder.h:972-980`；quadric cost+顶点号 `1813-1825`；属性类型排序 `924-929`；分组邻居排序 `1161-1173`），并有"构建两次逐字节对拍"的单测。UE 要靠事后 GUID 排序（`ClusterDAG.cpp:545-561`）才拿到同样性质，Maho 的"先排序后处理"更简单。
3. **hostile input 的边界门做得比 UE 更严**：`NanoMeshCodec.h:662-684` 的 OOM/overread gate 在任何 `resize` 之前用 64 位算术比较"声称字节"与"实际剩余字节"；`497-500` 保留位强制为 0；`815-843` 校验页表必须严格 tiling；`806-813` 校验每个索引落在顶点范围内。这是可交付工业资产的水准。
4. **页目录前置于 payload 头部 + 绝对字节偏移**：`NanoMeshCodec.h:45-51, 882-948` 让"先读几百字节拿到全部页规划、再按需 `ReadFileRange`"成为可能，且 `DecodePageDirectory` 可以吃一个前缀。这个设计（一页=一个连续字节区间=一次 copy）是正确的。
5. **CPU 孪生谓词 + 可证伪计数器**：`PassesClusterLodCutCpu`（`GPUDrivenModule.cpp:1574-1615`）与 shader 逐字对应（虽然也因此复制了 P0 缺陷，但"有孪生"本身是对的）；`FGPUDrivenFrameStats/FGPUDrivenBvhStats/FGPUDrivenStreamingStats` 把"剔除真的跑了""页真的进出过""scatter 只搬了 10 行"变成可断言事实（`IGPUDriven.h:478-554`）。
6. **HZB 有 CPU 参考实现且把契约写成不变量**：`Hzb.h:9-22` 把 Reverse-Z 下 MIN 归约、奇数尺寸 clamp-to-edge、比较方向、层数公式逐条写成契约，并由单测锁定 GLSL 内核。这是"shader 是字符串所以编译器管不了"这一现实下的正确工程手段。
7. **两阶段剔除的"重导出而非读队列"决断**：`GPUDrivenShaders.h:118-123` 明确写出"不读 Phase-1 写的队列、而是用两个金字塔重新推导谓词"，因为本 RHI 下两个 pass 可能在不同 command buffer、写可见性无保证。这是对本引擎真实约束的正确判断，并用 `!bPreviousOccluded → return` 保证不会重复追加。
8. **Reverse-Z 与退化情形的显式防御**：normal matrix 用 cofactor（`transpose(inverse)`）+ det 守卫（`GPUDrivenShaders.h:851-854`）、`normalize(vec3(0))` 的 NaN 用 1e-4 距离守卫兜底（`707-709`）、barycentric 的 `D` 用 1e-9 守卫（`1455-1457`）、包围球距离用 1e-3 下限（`199/534`）、`MipLevel` 用 clamp 到 `MaxMip`。这些"每一处除法都有守卫"的习惯应保留并对外文档化。
9. **delta scatter（128 B 记录）与 per-bucket 计数器**：`IGPUDriven.h:462-475` + `GPUDrivenShaders.h:26-77`：稳态帧只上传变更行，并有 `Scattered` 计数可证伪；4 桶 partition 用 O(N) 代替排序。方向正确（UE 用更重的 binning 是因为它还有材质/深度/光栅模式多维分桶），Maho 保持 4 桶 + 加深度桶是合适的增量。
10. **服务注册 + 可选依赖**：GPUDriven 只把 Render/RHI 列为启动序依赖而不链 `.lib`（`GPUDrivenModule.cpp:6164-6168`），NanoMesh 对 Asset 是运行时探测。这让插件可以在缺少上层模块时仍能起来做纯机制测试，比 UE 的模块依赖图更灵活。

# 4. 分阶段加固与迭代路线图

## 4.1 路线图设计原则

1. **按"四条连线"组织，而不是按模块组织**：Phase 1 关闭正确性缺口（P0），Phase 2 建立"变化量驱动"的数据结构（L2 dirty→GPU）与"需求驱动"的驻留闭环（L3 demand→residency），Phase 3 打通 instance→field（L1）与 geometry→raster（L4），并把五个模块的重复组件抽成共享机制。
2. **先止血、后结构**：10 个 P0 中有 9 个可在 2–3 周内以极小改动关闭；不要用"等架构重构"拖延 P0。
3. **每一项都有可证伪验收**：不用"体感变好"作为完成标准；每个工作项必须能写出一个失败时会红、通过时会绿的断言（计数、字节比对、像素比对、耗时上限）。
4. **确定性是不可退让的红线**：任何并行化/增量化的改造，必须保持"同输入两次构建逐字节一致"；这条 CI 门槛先于性能收益。
5. **零第三方、零 UObject 耦合**：91 项可复用算法全部是纯数学/纯容器/纯 shader；Maho 自己的 SpatialAccel BVH 替代 Embree，Maho 的 RHI/RDG 替代 FRDGBuilder，不引入任何新依赖。
6. **格式变更必须版本化**：`VoxelSDF page/mip`、`VT 多层页表`、`NanoMesh 节点表/页含顶点` 三处都会改磁盘或 GPU ABI，必须带版本号、"旧版拒绝"与"迁移工具"，不允许"读一半猜一半"。

## 4.2 Phase 1：止血与高性价比直接移植（2–3 周）

**目标**：关闭全部 10 个 P0；顺手关闭 7 个"改动极小、收益极大"的 P1；建立确定性/静默失败回归基线。**不新增任何磁盘格式版本，不做大规模 ABI 变更。**

| 编号 | 工作项 | 对应差距 | 改动规模 | 依赖 | 验收 |
|---|---|---|---|---|---|
| P1-01 | VT 反馈 1/256 像素抖动 + 容量 256→4096 + `FeedbackOverflow` 计数 | VT-01 | S | 无 | 1080p 全屏缺页 `Overflow==0 && LostPages==0`；GPU 增量 < 0.15 ms |
| P1-02 | VT 图块 IO 移出 RDG execute：新增 `FVTUploadQueue`，Setup 前提交、execute 只做已完成 memcpy | VT-02 | M | RHI 异步读或线程池 | 稳态 120 帧 `GetBlockingUploadCount/ReadbackCount` 不变；最坏帧录制增量 < 0.3 ms |
| P1-03 | VT 页表只重建/只上传脏页及其祖先链（先不做 GPU 光栅化） | VT-03（第一步） | M | 无 | 全量脏 vs 8 页脏耗时比 < 50×；页表内容与全量重建逐字节一致 |
| P1-04 | VT `VtId` 世代化（`VtIndex:3 + Generation:4`）或 255 拒绝注册；CPU 请求改跨帧持久队列 | VT-04 / VT-05 | S | 无 | 连续注册/注销 1024 次后 `FeedbackRequests>0`；500 页 `MarkRegionDirty` 在 `ceil(500/budget)+2` 帧内完成 |
| P1-05 | SpatialAccel SAH 整型 UB：唯一 `ComputeBin` + `AxisExtent>1e-3` 才分箱；UBSan 档位 | SA-01 | S | 无 | UBSan 零报告；1000 次乱序 fuzz 逐字节一致 |
| P1-06 | SpatialAccel 双段栈（inline 64 + heap）+ LBVH `KMaxLbvhDepth=48` + 上传前 `maxDepth<=60` 断言 | SA-02 | S | 无 | 栈溢出计数恒 0；共线/共面极端场景可见集完整 |
| P1-07 | SpatialAccel 空盒改 `±FLT_MAX`；`EnsureBuffer` 先建后删；`DestroyGpuBvh` 三帧延迟队列 | SA-11 / SA-12（部分） | S | 无 | 退化输入不再产生 NaN；切换 TLAS 无 validation error |
| P1-08 | SpatialAccel TOI 序压栈 + 平行轴掩码 slab（CPU + GLSL 同步） | SA-05 + SA-R01/R02 | S | P1-05/06 | `VisitedNodes`（10⁵ 射线）下降 ≥25%；零方向不再静默"命中" |
| P1-09 | SurfaceCache 卡记录加 `WorldToLocal` + origin + `bAxisXFlipped`（96→112 B）；中继 shader 全程世界空间 | SC-01 | M | 无 | 8 组旋转 oracle 容差 ≤1e-3；镜像实例 u 方向正确 |
| P1-10 | SurfaceCache `RegisterObject` 失败路径清零已写记录 + 槽位不变量；staging 槽按本帧卡数配额 | SC-05 / SC-04 | S | 无 | 失败注册后 live slot 计数为 0；64 卡一次上传逐纹素比对零损坏 |
| P1-11 | VoxelSDF cascade 初始化填 255 + `bClipmapValid` 门控；GLSL 改绝对取模 + CPU `FullBakeOrigin` + `bFullRecapture` | VX-01 / VX-02 | M | 无 | 空场景恒 `+MaxDistance`；连移 3R 后与 CPU 误差 < 1 量化步；R+3 传送哨兵残留 0 |
| P1-12 | VoxelSDF staging slot 加 `(Frame,Fence)`；scratch 改局部/per-slot；Stats 原子化；Decode 复用 `IsFiniteInRange` | VX-08 / VX-13 | S | RHI fence（P1-14） | 8 帧×2 次上传字节一致；TSan 零报告；Inf/NaN 载荷单测全 false |
| P1-13 | NanoMesh LOD cut 单分母（`ParentBounds` 作唯一 K），三处拷贝同步并抽 `KClusterLodCutGlsl`；HZB 深度 `round→floor`；VisBuffer 解析上限改真实 range 数；桶溢出计数 | NM-01 / NM-14 / NM-16(a) / NM-12 | S | 无 | 合成资产 200 距离每簇选中恰 1 次；floor 后剔除数只减不增；溢出计数可观测 |
| P1-14 | RHI 补显式 `FRHIFence`（或复用 slot timeline semaphore）；VT 反馈环加 Epoch；统一 `FMahoDiag` 计数通道 | 跨模块 | M | RHI/Owner | 无 fence 时拒绝读回并计 `DeferredDrains`；120 帧 blocking 计数不增长 |
| P1-15 | CI：确定性 harness（五模块各 1 组逐字节对拍）+ 10 个 P0 回归用例 + `-fsanitize=thread/undefined` 档位 | 跨模块 | M | P1-01..14 | CI 全绿；任一 P0 回归失败即阻断合入 |

**Phase 1 完成定义（DoD）**：10 个 P0 全部关闭；上述 15 项验收全部有自动化断言；在目标硬件上跑一个含地形/建筑/植被/道具的基准场景，不出现闪烁、漏光、错位、NaNs、validation error；确定性 harness 连续 100 次运行零差异。

## 4.3 Phase 2：工业级数据结构与 GPU 管线升级（8–12 周）

Phase 2 分两段，2A 先改"数据怎么存、怎么建"，2B 再改"数据怎么传、怎么调度"；两段都以 Phase 1 的确定性 harness 为回归基线。

### 4.3.1 Phase 2A：数据结构、构建与编码（4–6 周）

| 编号 | 工作项 | 对应差距 | 改动规模 | 验收 |
|---|---|---|---|---|
| P2A-01 | VoxelSDF brick 分配器换 `FreeSlots + 高水位/bitset` | VX-05 | S | 64³ brick 建体从分钟级到秒级；Indirection/BrickPool 与旧实现字节一致 |
| P2A-02 | VoxelSDF 烘焙接 Maho BVH + 逐 brick `ParallelFor` + 窄带 `voxelDiag×4`，保留绕数 oracle | VX-06 / VX-09 | L | 10k tri/128³ < 2 s（8 核）；与 oracle 差异仅在 band 外 255 区 |
| P2A-03 | VoxelSDF asset 加 mip 链（2×2×2 box **min** 保守降采样）+ 按 mip `(Scale,Bias)` + mip 降级采样 | VX-04(a) / VX-09 | M | 同显存表面量化误差 ≤1/4 体素；远场查询单调且不小于真实距离 |
| P2A-04 | SurfaceCache 页表（128×128 物理页 + 127 可用纹素）+ 3–4 级 mip + 距离 ResLevel + 重分配滞后 | SC-02 | L | 64 卡场景显存下降 ≥30%；连续 300 帧 ResLevel 变更次数低于阈值 |
| P2A-05 | SurfaceCache per-object `CardLookup[6]` + `FLumenMeshCardsData` 等价结构 | SC-03 | M | shader 记录读取从 64 降到 6；新旧路径逐像素一致 |
| P2A-06 | SurfaceCache 捕获升级：插值法线 + sqrt(albedo) + 2 通道法线 + R16 深度 + Opacity 层 | SC-06 / SC-08 | M | 贴图资产卡采样与直接着色差异 < 5%；空纹素不再产生权重 |
| P2A-07 | SpatialAccel refit 脏段位图 + 64 KB 分段上传（先不做 GPU refit） | SA-04 | M | refit 后上行 ≤ 全量 5% |
| P2A-08 | SpatialAccel 时间切片状态机 + `ParallelFor` 分箱/划分 + 可选 `PrimAabbBuffer` | SA-08 / SA-03 | L | 10⁶ 图元构建无 >1 ms 帧尖峰；CPU/GPU 射线命中集完全一致 |
| P2A-09 | SpatialAccel fat AABB（2% 加肥 + `Contains` 跳过）+ `MissLink` 二选一（实现或删除） | SA-07 / SA-06 | M | 平均节点访问数不随帧数上升；无死字段 |
| P2A-10 | VirtualTexture 页表多层化（`R32G32B32A32_UINT` 或 `R32G32_UINT`）+ `.mvtex v2` 带 `LayerMask` | VT-09 | L | 三层 RVT 读回三层互异；Layer=1 与 provider 写入 ±1 LSB |
| P2A-11 | VirtualTexture 格式抽象（BC1/BC5/BC7 + 分池 + sRGB/线性双视图）+ 异步转码 | VT-11 / VT-02 深化 | L | 三层 16K 显存 ≤60 MB；`.mvtex` 体积缩 ≥4× |
| P2A-12 | VirtualTexture LRU 二分堆 + `PageFreeThreshold` + Lock/Unlock + 驻留调节器（mip bias） | VT-07 | M | 50% 工作集 300 帧 `EvictedPages` 增速 <5/帧，MipBias 不震荡 |
| P2A-13 | VirtualTexture shader 各向异性 LOD + 三线性 + 抖动 + 地址模式 | VT-06 | M | 16K 地形 `RequestedMip` 随距离单调；页缝 PSNR >45 dB |
| P2A-14 | NanoMesh 属性 quadric + 边约束 quadric + `FFloat32` 指数归一化 + 属性权重表 | NM-08 | L | 同预算 UV 面积误差下降；接缝零裂缝 |
| P2A-15 | NanoMesh 组规模 8..32 + `BuildLocalityLinks` + 兄弟奖励代价 + Builder 并行 + 取消令牌 | NM-09 / NM-07 | L | 簇总数下降 ≥2×；8 线程耗时 ≤1/4 且逐字节一致 |
| P2A-16 | NanoMesh 页 v3：页内含已量化顶点 + 16 bit 顶点引用 + zigzag delta + 每簇/页量化 | NM-03(a) / NM-06 / NM-11 | XL | 磁盘体积下降 ≥2.5×；流式后无全量几何常驻；共享顶点页内逐字节一致 |
| P2A-17 | 统一 `MahoPageAllocator` / `MahoInstanceTable` 接口草案（先在 VT/SurfaceCache/NanoMesh 内部复用，不改 ABI） | 跨模块 | M | 三处分配器共用同一单测集；无行为回归 |

### 4.3.2 Phase 2B：GPU 管线、上传与调度（4–6 周）

| 编号 | 工作项 | 对应差距 | 改动规模 | 验收 |
|---|---|---|---|---|
| P2B-01 | VoxelSDF 脏 brick 列表 + scatter 上传（或 per-brick 区域 Copy）+ 每帧字节预算 | VX-03 | L | 单 brick 修改帧 staging <1 KiB、GPU 拷贝恰 1 个 8³ block |
| P2B-02 | VoxelSDF GPU object buffer（bounds 2×float4 + data 4×float4）+ 对象裁剪 + compose compute + 早退 | VX-07 | L | 两重叠 instance 并集与 CPU `min` 逐 voxel 一致；256 instance 线性可测 |
| P2B-03 | VoxelSDF `UpdateClipmapCascades` compute（整级重算 → page/slab 增量）+ RDG Setup 挂接 | VX-01 第二步 | L | cascade 与世界 voxel 一一对应；单 voxel 移动仅边界 slab 改写 |
| P2B-04 | VoxelSDF 流式：per-asset `Wanted/ResidentNumMips` + readback 环 + 预算降 mip + 逐出 | VX-04(b)(c) | L | 200 asset 逐帧上传 ≤预算、峰值 ≤105%、逐出后更保守 |
| P2B-05 | SurfaceCache 直接光阴影（shadow map/RSMD/SDF）+ 斜率自适应 bias；8×8 card tile + 每 tile 光源上限 | SC-07 | L | 门框/墙角无漏光；太阳旋转 90° 5 帧收敛无鬼影 |
| P2B-06 | SurfaceCache 一次弹射（上帧 radiance 半球采样）+ 二阶矩历史 + 4 深反馈回读环 | SC-10 / SC-07(间接) | L | 太阳旋转 5 帧无鬼影；反馈命中率与预算可打印 |
| P2B-07 | SpatialAccel 增量插入/删除 + 旋转重平衡 + 稳定槽位 + free-list（放弃 preorder refit 假设） | SA-07 深化 | XL | 增删实例不整树重建；拓扑质量不随时间退化 |
| P2B-08 | SpatialAccel `GlobalPayloads` 旁路 + `QuerySweep` + `QueryPairs` | SA-09 / SA-10 | M | 地形场景根剪枝恢复；sweep 与扩张盒结果一致；pair 无重复 |
| P2B-09 | VirtualTexture RVT 移到场景后 + `Saturated/Pending/Available` 状态机 + 分离 SVT/RVT/Repaint 预算 | VT-10 / VT-12 | L | 地形 RVT P99/P50 <1.3；SVT 16K 到 90% 覆盖 ≤40 帧 |
| P2B-10 | VirtualTexture 跨线程 RCU/不可变快照 + 显式 fence/Epoch | VT-13 / VT-16 | M | TSAN 零报告；10 分钟压力无请求丢失 |
| P2B-11 | VirtualTexture 统一虚拟地址分配器（四叉树共享页表） | VT-R14 | L | 页表纹理数量从 O(VT) 降到 O(space)；无地址冲突 |
| P2B-12 | NanoMesh 节点层：4-wide SAH 等深树 + 208 B 节点表 + 持久化 groupshared 遍历 + indirect 自链 | NM-02 | XL | cull dispatch 线程数下降 ≥5×；节点层开关像素一致 |
| P2B-13 | NanoMesh 流式：异步暂存 + 批量安装（uninstall 先于 install）+ O(1) 页索引 + 优先级/父页闭包/范围合并 | NM-04 / NM-05 | XL | 稳态上传字节≈变动字节；反馈 3 帧收敛；1000 帧无抖动 |
| P2B-14 | 遥测：五模块统一 `UploadedBytes/Micros/Overflow/LostPages/Deferred` + CSV 通道 | 跨模块 | M | 一帧可打印四元组；CVar 关闭零开销 |

## 4.4 Phase 3：跨子系统 AAA 闭环（8–12 周）

**目标**：把 Phase 2 的"每模块闭环"接成"跨模块闭环"，并在真实 AAA 内容上验证预算、画质与稳定性。

| 编号 | 工作项 | 对应差距 | 验收 |
|---|---|---|---|
| P3-01 | 抽共享 `MahoStreamingCore`：统一反馈环（抖动/哈希压缩/优先级/父页/多缓冲回读），VT + NanoMesh + VoxelSDF 共用 | 跨模块 / VT-08 / NM-04 | 三个消费者共用同一实现；各自 LostPages=0、延迟 ≤3 帧 |
| P3-02 | 抽共享 `MahoPageAllocator`：页/槽 + LRU 双位 + 阈值 + 锁定 + 驱逐重烤，VT + SurfaceCache + VoxelSDF 共用 | 跨模块 / VT-07 / SC-02 | 三处驱逐语义一致；无槽位泄漏/双重释放 |
| P3-03 | 抽共享 `MahoInstanceTable`：packed bounds/data + flags 位域 + 能力位 + pow2 扩容，SDF/Card/Cluster 共用 | 跨模块 / VX-07 / SC-01 | 三种实例共用打包/上传代码；无 char* 悬垂 |
| P3-04 | VoxelSDF page-table 化 clipmap + GPU page 分配/归还/早退 + tile 压实 + indirect dispatch | VX-R10/R11 | 空页零成本；clipmap 更新与 page 数成正比 |
| P3-05 | VoxelSDF 消费端：表面膨胀 + 抖动 + 未覆盖保底步长 + 跨 cascade `MinRayTime` + AO + 梯度 | VX-12 / VX-R07/R08/R09 | 薄面 45° 掠射漏光率与 UE 同参数可比；AO 条带方差下降 |
| P3-06 | NanoMesh HW/SW 光栅分流 + `SetupTriangle` SW 光栅器 + 双 indirect 桶 | NM-10 | 远景 raster 时间下降；VisBuffer 与 HW 逐像素一致 |
| P3-07 | NanoMesh VisBuffer64 + 深度/材质分桶 + 2×2 quad 着色 + 桶容量动态上调 | NM-16(b)(c) | 1e6 像素 resolve 耗时下降 ≥30%；无静默丢几何 |
| P3-08 | SurfaceCache 八面体探针 radiance cache 接线（或删除）+ 天空 cube mip + SH 接入中继 | SC-08 / SC-13 / SC-10 | 探针/深度可视化可调试；天空 SH 能量正确 |
| P3-09 | SurfaceCache 2×2 quad 着色 + 材质 bin + 卡图集 guard border/mip/Linear | SC-09 / SC-10 | 低分辨率卡不再块状；页缝 PSNR >45 dB |
| P3-10 | VirtualTexture Adaptive VT + 共享地址空间 + RVT 生产图（多生产者/依赖） | VT-R14 / VT-10 深化 | 运行期页表增长不重编；多 RVT 依赖顺序正确 |
| P3-11 | 跨模块联动协议：统一 frame graph 资源契约、统一 fence/epoch、统一 Diag/CSV、统一 binding registry | 跨模块 | 任一模块可在缺少其它模块时降级运行；无 binding 冲突 |
| P3-12 | AAA 内容验证：开放世界（地形+建筑+植被+道具）、室内（门框/墙角/薄面）、快速移动/传送、长会话（>2 h） | 全部 | 无闪烁/漏光/错位/NaN/崩溃；预算达标；GPU capture 可解释 |

## 4.5 依赖图与关键路径

```text
Phase 1（止血）
  P1-14 RHI fence ──┬── P1-12 VX staging/codec
                    └── P1-02 VT IO 出线程
  P1-05/06/07 SA 基础 ── P1-08 TOI/slab
  P1-01/03/04 VT 反馈/页表/ID
  P1-09/10 SC 世界变换/回滚
  P1-11 VX cascade 清零/取模
  P1-13 NM LOD cut/HZB/溢出
        │
        ▼
Phase 2A（数据结构/构建/编码）
  P2A-01/02/03 VX ──┐
  P2A-04/05/06 SC ──┤
  P2A-07/08/09 SA ──┼── Phase 2B（GPU 管线/上传/调度）
  P2A-10..13 VT ────┤      P2B-01/02/03/04 VX
  P2A-14..16 NM ────┘      P2B-05/06 SC
  P2A-17 共享组件草案      P2B-07/08 SA
                            P2B-09/10/11 VT
                            P2B-12/13/14 NM/遥测
        │
        ▼
Phase 3（跨模块 AAA 闭环）
  P3-01/02/03 共享 StreamingCore/PageAllocator/InstanceTable
  P3-04/05 VX 消费端      P3-06/07 NM 光栅
  P3-08/09 SC 探针/着色   P3-10 VT Adaptive/RVT
  P3-11 统一协议          P3-12 AAA 内容验证
```

**关键路径**：`P1-14 RHI fence` → `P1-02 VT IO` → `P2B-09 RVT post-scene` → `P3-10 RVT 生产图`；以及 `P2A-14/15 NM 简化/分组` → `P2A-16 页 v3` → `P2B-12/13 节点层/流式` → `P3-06/07 光栅`。前者决定 VT/RVT 能否工业化，后者决定 NanoMesh 能否规模化。

## 4.6 跨模块共享组件规格（Phase 3 落地）

### 4.6.1 `MahoStreamingCore`

- **职责**：GPU 写请求 → CPU 惰性读 → 去重/压缩 → 优先级排序 → 父页/依赖传播 → 预算截断 → 跨帧持久队列。
- **输入**：每消费者一个 `FStreamingRequest` 记录（`ResourceId / PageRange / Priority / Category`），统一 3 dword。
- **输出**：每帧 `TBudget` 个"已就绪请求"，按 locked > streaming > producer > invalidate 排序，页权重 = `Count*(1+Level)`。
- **可复用证据**：VT-R02/R03/R04/R10/R13/R18；NM-R16/R17/R18/R19。
- **验收**：三个消费者共用后，各自 `LostPages==0`、`FeedbackLatency<=3`、`Overflow==0`。

### 4.6.2 `MahoPageAllocator`

- **职责**：页/槽分配、LRU 双位、`PageFreeThreshold` 迟滞、锁定、驱逐重烤、按占用率定容量。
- **键**：`(LastUsedFrame<<4)|Level`（同帧优先淘汰更细 mip，保住祖先）。
- **接口**：`Acquire(Owner,Level)` / `Release` / `Lock/Unlock` / `EvictUntilFree` / `GetVisibleResidency` / `GetMipBias`。
- **可复用证据**：VT-R05/R07/R08/R09；SC-R05；VX-R10。
- **验收**：VT/SurfaceCache/VoxelSDF 三处共用同一单测集；无槽位泄漏、无双重释放、无驱逐震荡。

### 4.6.3 `MahoInstanceTable`

- **职责**：packed bounds/data + flags 位域 + 能力位 + pow2 扩容 + delta scatter。
- **布局**：bounds 2×float4（center+radius, extent+flags）、data 4×float4（worldToVolume 3×4、volumeExtent+bias、volumeToWorldScale+assetIndex）。
- **能力位**：`bSupportsExactGpuRay / bSupportsPageTable / bSupportsMips / bHasWorldTransform`。
- **可复用证据**：VX-R13；SC-R01；SA-R14；NM R16。
- **验收**：SDF/Card/Cluster 三种实例共用打包/上传代码；无 `const char*` 悬垂；扩容不丢数据。

### 4.6.4 `FMahoDiag`

- **职责**：统一计数（`UploadedBytes / Micros / Overflow / LostPages / Deferred / Stale`）+ 一次性告警（限流）+ CSV 通道 + 高水位。
- **规则**：任何 `return false`/`discard`/`overflow` 路径必须先 `INC`，再决定是否日志；CVar 关闭时零额外开销。
- **可复用证据**：UE 的 `CSV_DEFINE_CATEGORY`、`INC_DWORD_STAT`、`NaniteFeedback` 高水位告警。
- **验收**：任一 P0/P1 回归用例失败时，Diag 能指出"哪个阶段、丢了多少、为什么"。

### 4.6.5 `MahoShaderBindingRegistry`

- **职责**：集中声明 `(set,binding,type,owner,version)`；构建期生成校验表；运行期 `static_assert`/日志双保险。
- **规则**：新增 binding 必须注册；同一 binding 冲突直接拒绝创建 PSO；每个 GLSL 片段带 `MAHO_ABI_VERSION` 与结构体 `sizeof` 断言。
- **可复用证据**：`ISurfaceCache.h:1411` 的 `binding=12`、`GPUDrivenModule.cpp:3069-3072` 的 4 SSBO/8 纹理预算、`ISpatialAccel.h:284-478` 的拼接模式。
- **验收**：五模块同时加载无 binding 冲突；ABI 不匹配在 PSO 创建期失败而非运行期读错位。

## 4.7 风险与回退策略

| 风险 | 触发条件 | 影响 | 缓解/回退 |
|---|---|---|---|
| 并行化破坏确定性 | NanoMesh Builder/SpatialAccel 构建并行 | 逐字节回归失败，无法定位 | 先并行"每组私有"阶段，再按 `(GroupIndex,簇内顺序)` 确定性归并；CI 先于性能合入；失败回退串行开关 |
| RHI 无显式 fence | Phase 1 P1-14 受阻 | VT/VX 流式无法独立验证 | 先复用 slot timeline semaphore；退一步用 `WaitIdle` + 大 staging 保证正确性，性能后补 |
| 描述符 ABI 4 SSBO/8 纹理 | 新增节点表/页表/反馈 | PSO 创建失败或挤占现有资源 | 先做能力位与可选绑定；节点表优先走 Storage Buffer 复用现有槽；必要时扩展 RHI 描述符预算（独立工作项） |
| 页/节点格式迁移 | NanoMesh v3、VT 多层、VX page/mip | 旧资产不可读 | 版本号 + "旧版拒绝" + 迁移工具；迁移工具先在 CI 资产上跑通；保留 v2 reader 一个版本周期 |
| 重建内容成本 | VX 窄带/mip、NM 属性 quadric | 全量重烘时间长 | 先对新资产启用；旧资产按需重烘；提供"保守降采样"快速路径 |
| 硬件差异（BC/UAV 别名/subgroup） | VT 压缩、NM SW 光栅 | 目标平台不支持 | 能力查询 + legacy 路径（解压到 RGBA8 / groupshared 替代 subgroup）；CI 覆盖至少两种 GPU |
| 范围蔓延 | Phase 2/3 工作项过多 | 里程碑延期 | 每阶段只承诺表中项；新需求进 backlog；Phase 3 的 AAA 验证先做"最小可复现场景" |
| 静默失败回归 | 新增 `discard/return` 路径 | 旧 P0 类问题复发 | `FMahoDiag` 强制计数 + CI 断言 `Overflow/Lost/Stale==0`；code review checklist 增加"失败路径是否可观测" |

## 4.8 验收指标总表（建议直接写进 CI）

| # | 指标 | 目标 | 适用阶段 | 证据来源 |
|---|---|---|---|---|
| 1 | 同输入两次构建 `memcmp` | 0 差异（五模块各 1 组，100 次） | Phase 1+ | VX/SpatialAccel/NM 现有确定性 |
| 2 | 10 个 P0 回归用例 | 全绿，任一失败阻断合入 | Phase 1 | 本报告 1.3 |
| 3 | VT `FeedbackOverflow / LostPages` | 恒 0 | Phase 1+ | VT 统计 |
| 4 | VT `GetBlockingUploadCount/ReadbackCount` | 稳态 120 帧不增长 | Phase 1+ | `IRHI.h:1120-1126` |
| 5 | VoxelSDF clipmap 与 CPU 采样误差 | < 1 量化步（移动 3R 后） | Phase 1 | VX-02 验收 |
| 6 | SpatialAccel CPU/GPU 射线命中集 | 完全一致（静态+动态各 10⁴ 射线） | Phase 2A | SA-03 验收 |
| 7 | SpatialAccel `VisitedNodes` | 下降 ≥25% | Phase 1 | SA-05 验收 |
| 8 | SurfaceCache 旋转/镜像 oracle | 容差 ≤1e-3 | Phase 1 | SC-01 验收 |
| 9 | NanoMesh LOD cut 每簇选中次数 | 恒 1（200 距离扫描） | Phase 1 | NM-01 验收 |
| 10 | NanoMesh 磁盘体积 | 下降 ≥2.5× | Phase 2A | NM-11 验收 |
| 11 | NanoMesh Builder 8 线程耗时 | ≤单线程 1/4，且逐字节一致 | Phase 2A | NM-07 验收 |
| 12 | 显存/内存峰值 | ≤预算 105% | Phase 2B | VX-04/SC-02/VT-11 |
| 13 | 帧时间 P99/P50 | 地形 RVT <1.3；流式稳态无 IO 尖峰 | Phase 2B | VT-10/VT-02 |
| 14 | Vulkan validation error | 0（含 TLAS 切换、页驱逐、PSO 重建） | Phase 1+ | SA-12/VT-16 |
| 15 | 遥测四元组 | 上传字节/耗时/占用率/脏页数可打印 | Phase 2B | VX-14/VT-08/SC-10 |

---

# 附录 A：证据索引与路径对照

## A.1 Maho 证据根目录

| 子系统 | 根目录 | 证据文件数 |
|---|---|---|
| VoxelSDF | `Plugins/VoxelSDF` | 5 |
| SurfaceCache | `Plugins/SurfaceCache` | 5 |
| SpatialAccel | `Plugins/SpatialAccel` + `Plugins/GPUDriven` | 4 + 3 |
| VirtualTexture | `Plugins/VirtualTexture` + `Plugins/RHI` / `Plugins/Render` / `Plugins/Common/VFS` | 3 + 3（契约核对） |
| NanoMesh | `Plugins/NanoMesh` + `Plugins/GPUDriven` | 5 + 6 |

## A.2 UE 5.6 路径纠偏（实测）

| 任务书/常见线索 | UE 5.6 实际位置 |
|---|---|
| `Runtime/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp` | `Engine/Source/Developer/MeshUtilities/Private/MeshDistanceFieldUtilities.cpp`（`Runtime/MeshUtilities` 已不存在，只剩 `MeshUtilitiesCommon`） |
| `Shaders/Private/GlobalDistanceFieldShared.ush` | `Engine/Shaders/Private/DistanceField/GlobalDistanceFieldShared.ush` |
| `Shaders/Private/DistanceField/GlobalDistanceFieldUpdate.usf` | `.../DistanceField/GlobalDistanceFieldUpdate.ush`（`.usf` 不存在，且只有 41 行，主体在 `GlobalDistanceField.usf`） |
| `Engine/Private/DistanceFieldAtlas.cpp` 里的 `FDistanceFieldVolumeTexture` | 5.6 已把 mesh DF 的 atlas/砖分配/流式整体搬到 `Renderer/Private/DistanceFieldStreaming.cpp`（1804 行）；`DistanceFieldAtlas.cpp`（1594 行）只剩 async queue、DDC key、Landscape atlas |
| `LumenCardTile.ush` / `LumenCardCommon.ush` | 在 `Engine/Shaders/Private/Lumen/` 下，不在 `Shaders/Private/` 根 |
| `MeshCardRepresentationUtilities.cpp` | `Engine/Source/Developer/MeshUtilities/Private/` 下 |
| `NaniteBuilder` 的 `ClusterDag.cpp` | `Engine/Source/Developer/NaniteBuilder/Private/ClusterDag.cpp`（注意大小写 `Dag`） |

> 另注：VoxelSDF 侦察员报告 `grep`/`glob` 对 `D:` 卷本次返回空结果（ripgrep 未匹配到实际存在字符串），全部 UE 检索改用 `pwsh` 的 `Select-String`/`Get-ChildItem` 完成；`read` 工具对 `D:` 正常。因此本报告 UE 行号均为"读过/检索到"，而非记忆。

## A.3 统计对账

| 模块 | 差距总数 | P0 | P1 | P2 | P3 | 可复用 | direct | adapt | ref |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| VoxelSDF | 14 | 2 | 6 | 4 | 2 | 15 | 11 | 3 | 1 |
| SurfaceCache | 13 | 1 | 6 | 5 | 1 | 19 | 14 | 4 | 1 |
| SpatialAccel | 13 | 3 | 5 | 4 | 1 | 17 | 9 | 5 | 3 |
| VirtualTexture | 17 | 3 | 10 | 3 | 1 | 18 | 11 | 6 | 1 |
| NanoMesh | 20 | 1 | 11 | 6 | 2 | 22 | 18 | 2 | 2 |
| **合计** | **77** | **10** | **38** | **22** | **7** | **91** | **63** | **20** | **8** |

## A.4 未验证/边界声明

1. **VoxelSDF**：`IRHI::UploadBuffer` 的语义（是否内部映射+memcpy、是否有隐式同步）未在允许路径内，fence 结论基于"函数名+注释"推断，实现前应读 RHI 头确认；`GlobalDistanceFieldMip.usf` 与 `DistanceFieldShadowing.usf` 只做目录级确认；`DistanceFieldObjectCulling.cpp`、`DistanceFieldScreenGridLighting.cpp` 只做存在性确认，未逐行读；Maho 的 `FVec3/FMat4` 精度（是否 double 别名）未确认，LWC 建议假定为 float32。
2. **SurfaceCache**：UE 侧只完整读 14 个文件；`LumenSceneDirectLighting.cpp`（2105 行）、`LumenRadianceCache.cpp`（2053 行）、`LumenMeshCards.cpp`（1155 行）、`LumenSceneRendering.cpp`（3089 行）是定点 grep + 分段读，CVar 默认值、调度公式、页表结构、tile 打包已取证到行号，但完整调用链未逐行走读；`CVarLumenSceneGPUDrivenUpdate` 默认 0（`LumenSceneRendering.cpp:225-230`），说明 5.6 的 Lumen 场景更新默认仍是 CPU 侧驱动，GPU-driven 是 WIP；Maho 的 `FProbeAtlasDesc/OctFillProbeBorder/EvaluateSkyShIrradiance` 判死代码依据是"全仓库 grep 仅命中 `ISurfaceCache.h` 自身"，不排除仓库外消费者，落地前应在宿主工程再 grep 一次；性能判断为结构性推论，未实测。
3. **SpatialAccel**：未做编译/实测；复杂度与带宽为结构性推算（64 B × 10⁵ 节点、6.8 MB/次等）；UE 侧未逐行读 `AABBTree.h` 全文，但所引行号均为实读。
4. **VirtualTexture**：本报告只覆盖 VT；任务模板提到的 BVH/Cluster DAG/VisBuffer/SurfaceCard/Relight/RadianceCache 属其它子系统，不在本节范围；性能数字为结构性估算，未在目标硬件实测。
5. **NanoMesh**：未做编译/实测；P0 的"父子同绘"是数学推导 + 代码路径分析，建议用 3.5.2 的合成资产验收坐实；UE 侧 31 个文件中部分为定点读（`NaniteCullRaster.cpp` 3089 行、`NaniteStreamingManager.cpp` 3000+ 行），所引行号均为实读。

---

# 附录 B：评审检查清单

## B.1 首席架构师评审十问

1. **P0 是否真的关闭，而不是"看起来不闪了"？** 每个 P0 是否有可自动化的失败/通过断言（本报告 1.3 的验收列）？
2. **确定性是否被保住了？** 并行化/增量化的每个 PR 是否都跑"两次构建逐字节一致"？是否有意引入浮点求和顺序变化？
3. **静默失败是否变成可观测？** 每个新增 `return false`/`discard`/`overflow` 是否先 `INC` 再日志？CI 是否断言 `Overflow/Lost/Stale==0`？
4. **跨模块组件是否真的共享，而不是复制三份？** `MahoStreamingCore/PageAllocator/InstanceTable` 是否有单一实现与单测集？
5. **格式变更是否版本化？** `VoxelSDF page/mip`、`VT 多层`、`NanoMesh 节点表/页含顶点` 是否有版本号、旧版拒绝、迁移工具？
6. **预算是否可退化？** 显存/上传/帧时间超预算时，系统是"降 mip / 丢低优先级 / 延后一帧"，还是"整体失败/卡死"？
7. **CPU/GPU 是否同源？** VoxelSDF 采样、SpatialAccel 射线、NanoMesh LOD cut 是否仍有 CPU 孪生与 shader 不一致的风险？孪生是否由同一片段生成？
8. **fence/生命周期是否显式？** 是否还有"我相信宿主会等"的隐式契约？删除 GPU 资源是否延迟三帧？
9. **绑定/ABI 是否可协商？** 新增 binding 是否注册？4 SSBO/8 纹理预算是否被突破？ABI 不匹配是否在 PSO 创建期失败？
10. **AAA 内容是否验证过？** 是否有开放世界/室内/快速移动/长会话四类场景的固定回归？是否有 GPU capture 与预算报告？

## B.2 不可退让的红线

- **零第三方**：不引入 Embree/METIS/BC 编码器等；用 Maho SpatialAccel BVH 与自研图划分/编码替代。
- **零 UObject/RDG 耦合**：新功能继续走"Pure Mechanism + 运行时探针"，CPU 半边保持无设备。
- **确定性**：同输入两次构建逐字节一致；并行化必须事后确定性归并。
- **构造性正确**：优先"结构上不可能错"（如 VT 的祖先回填、VoxelSDF 的保守量化），而不是"运行时兜底"。
- **失败可观测**：不允许静默丢弃；每个失败路径有计数、有告警、有回归断言。

## B.3 每阶段 DoD 速查

| 阶段 | 必须关闭 | 必须有的自动化 | 不允许带入下一阶段 |
|---|---|---|---|
| Phase 1 | 10 个 P0 + 8 个快赢 P1 | 确定性 harness、P0 回归、TSan/UBSan、fence 断言 | 任何未关闭的 P0；任何"靠体感"的验收 |
| Phase 2A | 数据结构/编码类 P1（VX-05/06/09、SC-02/03/06、SA-03/04/08、VT-06/07/09/11、NM-07/08/09/11） | 字节/像素/体积对拍、构建耗时、内存峰值 | 未版本化的格式变更；未跑迁移工具的资产 |
| Phase 2B | 上传/调度/流式类 P1（VX-03/04/07、SC-07/10、SA-07、VT-10/12/13、NM-02/04/05/12） | 上传字节、帧时间 P99、反馈收敛、无 validation error | 任何"整卷/整树/全表"路径仍作为唯一路径 |
| Phase 3 | 剩余 P2/P3 + 跨模块共享组件 + AAA 验证 | 共享组件单测、AAA 场景回归、GPU capture、预算报告 | 未接入 Diag 的新模块；未注册的 binding |

---

# 结语

五个子系统的共同画像是：**格式与 CPU 正确性已经达到可交付水准，GPU 闭环与跨模块协议还停留在原型**。这不意味着需要重写——恰恰相反，91 项可复用算法中有 63 项可以直接移植，10 个 P0 中有 9 个可以用"清零/门控、单一分母、整型夹取、双段栈、抖动、IO 出线程、增量脏页、世界变换入记录"这类小改动关闭。

真正需要架构决策的是三件事：
1. **是否接受"先止血、再结构"的节奏**——如果要等"大一统重构"再修 P0，内容生产会持续被静默错误污染。
2. **是否愿意把确定性作为 CI 红线**——它是 Maho 相对 UE 的唯一"测试优势"，失去它就失去了逐字节回归的能力。
3. **是否愿意做跨模块共享组件**——VT/NanoMesh/VoxelSDF 的反馈环、页分配器、实例表本质是同一件东西；不做共享，就会在 Phase 3 复制出三套需要同步维护的闭环。

把 Phase 1 做完，Maho 从"不安全的半成品"变成"正确的最小可用系统"；把 Phase 2 做完，五个子系统各自达到工业级数据结构与预算控制；把 Phase 3 做完，才谈得上与 UE 5.6 在 AAA 内容上同台。**每一个需要的公式、每一条需要的证据，都已经在本报告的 3.x.3 与 3.x.4 中列出；剩下的是决策与执行顺序。**

