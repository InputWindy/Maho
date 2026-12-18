# V0 / V1 / V2 方向光虚拟阴影

依据本树 docs/ue_distill/RenderVsm{Clipmap,Pages,Raster,Cache,Projection}.md、RenderVsmSmrt_UE56_DISTILL.md、RenderVsmStaticCache_UE56_DISTILL.md 和 RenderShadow{Reception,Casters,Coverage,Rays}.md。本轮以固定切面的确定性硬影建立可测对照，并加入 UE 5.6 接收端 Normal Bias 与原生方向光 SMRT（Shadow Map Ray Tracing）路线。保留旧求交契约和检查用例，显式选择新后端，VSM 不调用求交，不使用相机候选缩减投射集合。单视图单投影方向光，每个方向光槽独立辨认，空请求合法，超出支持的投影集合须报错。V2 扩展灯与视图共享，V3 做持久静态页缓存：物理深度池与物理页元数据跨帧保留，页表每帧重建；整页滚动复用、LRU 淘汰、真实内容修订失效，且只有未缓存页进入 Clear、Cull 与 Raster。`FVsmBudget::StaticCache` 默认开启，`--vsm-cache=on|off` 可显式切换以做等价对照。静态/动态双页缓存进一步按 `FChange::Dynamic` 区分静态/动态投射者，物理池分裂为动态合并切片与静态缓存切片，并在 Scene 发布时用旧/新包围盒做 GPU 局部失效（`Vsm.Invalidate`）与逐纹素合并（`Vsm.Merge`），使动态刚体移动不再触发整池失效。静态/动态分离与局部失效的数学依据见 `docs/ue_distill/RenderVsmStaticCache_UE56_DISTILL.md`。

## 生产和消费

版本化 GpuScene 接口新增独立 VSM 预算、帧句柄和报告，存放于 GpuScene 的 VirtualShadowMap 模块。保持 RDG 内核与其依赖的 GPAG、顶点工厂、表面和光表同层，不在插件间互引私有定义。独立预算和帧快照为以后接入跨图缓存服务保留边界。播放器提供预算和检查，新增 --vsm-pages=N 选择该生产者，需 --shadow-visibility；--vsm-filter=point|smrt 选择采样，默认 smrt；--vsm-normal-bias= 设置 UE 式法线偏置，0 关闭；--vsm-bias= 仍是投影分辨率偏置。方向光 SMRT 参数也可逐项覆盖：--vsm-smrt-rays、--vsm-smrt-samples、--vsm-smrt-source-angle、--vsm-smrt-ray-length-scale、--vsm-smrt-extrapolate-slope、--vsm-smrt-texel-dither。旧生产者保留原语义。View.Tree 继续为全部允许投射的槽求同一切面，VSM 省去射线专用 View.Casters。直接光 Prepare 产出原始灯和接收者，Project 填逐灯遮挡量，Apply、Consume、Indirect.Compose 继续使用原缓冲。按后端分别验证报告，不混用射线命中和片元计数。VT 在同图压实之前记录实际请求与命中。失败提交不发布，无同步等待。

## 逐像素可见度契约

每像素记录为 15 个字（位置 0–2、位置微分 3–10、标志 11、面向修正后的单位着色法线 12–14），随后是 `ShadowMaskWords(HighWater)` 个请求位图和 `ShadowFactorWords(HighWater) = (HighWater+1)/2` 个 16-bit 线性遮挡量（每槽 0 为可见、65535 为完全遮挡，两槽共用一个 DWORD）。Apply 以 `visibility = 1 - occlusion / 65535` 乘入逐灯项。射线后端仍只写 0 或 65535；VSM 的 Point 模式同样只写两端，SMRT 写 0、65535 或中间分数可见度。`ShadowHeader[17]` 精确统计完全遮挡（occlusion == 65535）的请求数，因此 `After[7] + H[17] == Before[7]`、`Contributions + H[17]` 与未遮挡贡献数守恒不变；部分遮挡保留正贡献，不改变计数。检查校验未请求槽为零、完全遮挡计数精确，以及射线后端的请求与命中数。

## Normal Bias 与方向光 SMRT

Normal Bias 按 UE 5.6 `VirtualShadowMapProjectionCommon.ush:139-145` 的米制公式 `max(0.0002, (NormalBias/1000) * d / cotHalfFovX)` 沿着色法线偏移接收点；法线由直接光 Prepare 按正面标志翻转并安全单位化，背景或无效法线写零。Mark 与 Project 使用同一个偏移后的世界点计算 Clipmap 级和投影坐标，避免命中未标记页。`vsBias` 保留接收平面斜率补偿，并在 `abs(z) == 0` 或斜率触及上限时安全钳位到 1 米。

`EVsmFilterType::Point` 采样单个接收纹素，对应 UE 经典阴影单点回退（`SampleVirtualShadowMapDirectional`）。`EVsmFilterType::Smrt` 等价移植 UE 5.6 方向光 `TraceDirectional` + `SMRTRayCast`：

- 每个接收点先用 `GetMappedClipmapId` 探测实际映射页；中心页缺失计入未服务故障，页表回退到更粗级时把 SMRT 基准级提升到该级并累计粗级采样。
- 斜率使用 G-Buffer 着色法线（`shBuffer[12..14]`）在阴影基下的 `nu/nv/nz` 推导，按 UE `±0.05` UV 斜率的几何含义换算为每纹素 `25/scale` 并钳制；`ComputeOptimalSlopeBiasDirectional` 为 `2*max(0, dot(slope, texelOffset))`，再以 UE 的 `100 cm = 1 m` 上限钳制。射线起点深度加入斜率偏置与浮点圆整护栏，并保留 `max(0, bias - rayStartOffset)` 的扣除结构；当前尚未接入屏幕空间射线，`rayStartOffset` 为零。
- 射线长度 `RayLengthScale * distanceToEye`；texel dither 只扰动射线起点 `xy`，不扰动步进方向。射线在虚拟纹素空间从靠光端按 `Pow2(x)=x*x` 的二次 SampleTime 回扫到接收点，共 `SamplesPerRay + 1` 个样本。
- 步进状态机使用显式 `hasHistory`：首有效样本无容差比较 `SampleDepth > ReferenceDepth`；后续样本 `CompareTolerance = 1.05 * |ΔReferenceDepth|`，`bBehind` 走 `DepthHistory/DepthSlope` 外推，否则更新斜率（`ExtrapolateMaxSlope` 由 UE 厘米每 t 精确换算为 `*0.01` 米每 t）；命中区间为 `0 < C - R < T`。
- 页缺失、越出虚拟范围与空纹素（`key == 0u`）都返回无效，既不误判遮挡也不更新历史与斜率；只有中心页缺失才计入未服务故障。多射线圆盘采样使用 `R2Sequence` + `InterleavedGradientNoise` + `UniformSampleDiskConcentric` 的静态单帧低差异组合（`FrameId = 0`），不使用白噪声哈希；太阳全角经 `sin(0.5 * radians(angle))` 得到圆盘半径。
- 可见度为未命中射线占比 `RayMissCount / RayCount`，写入既有 16-bit UNORM 遮挡槽；不启用 wave 级提前退出，保持 Vulkan 1.1 确定性。

## 图与字布局

每遍使用原 LightWork 推送常量及 Vertex 的二维派发索引。`Vsm.Meta` 与 `Vsm.Arguments` 是图内瞬态缓冲；`Vsm.Depth` 与 `Vsm.PageMeta` 属于 `FDirectLighting` 持有的持久缓存缓冲，通过 RDG `ImportExternalBuffer` 以最后一次成功提交留下的状态进入本图。页表、层记录和报告每帧由 `Vsm.Reset` 重建；物理深度与页元数据跨帧存活。

| Vsm 阶段 | 绑定 | 工作组数 |
| --- | --- | --- |
| Setup | 0 vMeta, 1 shBuffer, 2 vDepth, 3 vPageMeta | 1 |
| Mark | 0 vMeta, 1 shBuffer | ceil(像素数 / 64) |
| PageUpdate | 0 vMeta, 1 vPageMeta | ceil(物理容量 / 64) |
| Invalidate | 0 vInvalidations, 1 gDirectory, 2 gTable, 3 vPageMeta, 4 vMeta | max(1, 上传失效条目数)，每个工作组一个条目，lane 对应 clipmap 级 |
| Count | 0 vMeta, 1 vPageMeta | 32 × 16384 / 64 |
| PageList | 0 vMeta, 1 vPageMeta | 1 |
| Allocate | 0 vMeta, 1 vPageMeta | 同 Count |
| Propagate | 0 vMeta | 同 Count |
| Clear | 0 vMeta, 1 vPageMeta, 2 vDepth | 物理容量，每组核 dirty 数 |
| Cull | 0–3 场景和几何, 4 vQueue, 5 vMeta | max(1, Scene.HighWater) |
| Seal | 0 vMeta, 1 vArgs | 1 |
| Raster 或 RasterTextures | 0–3 场景和几何, 4 vDepth, 5 vMeta, 6–7 纹理表与反馈，另带 Atlas | 由 vArgs 间接派发，每任务一组 |
| Merge | 0 vMeta, 1 vPageMeta, 2 vDepth | 物理容量，每组核 dirty 数 |
| Project | 0 vMeta, 1 shBuffer, 2 vDepth | 同 Mark |

vMeta 前 64 字为报告。0 版本 2，1 故障，2 物理容量，3 簇任务容量，4 灯槽加一（无则零），5 本帧有脏页（静态或动态层）的层位集，6 去重请求页，7 映射页（命中 + 保留 + 新分配），8 投射实例，9 任务，10 投射簇面数，11 深度写入片元，12 遮罩，13 拒绝，14 VT 采样，15 VT 请求层数，16 粗级采样，17 未服务，18–23 光栅保留，24–32 灯轴 u/v/w，33 首级指数，34 投影分辨率偏置，36 额外分辨率偏置，37 NormalBias 浮点位模式，38 `EVsmFilterType`，39 `SmrtRayCount`，40 `SmrtSamplesPerRay`，41 `SmrtRayLengthScale` 浮点位模式，42 `SmrtExtrapolateMaxSlope` 浮点位模式，43 `SmrtTexelDitherScale` 浮点位模式，44 `SmrtSourceAngleDegrees` 浮点位模式。45 缓存标志（bit0 静态缓存开启，bit1 本帧全失效；锚点非有限或超精度保护阈值时由 Setup 置位），46 本帧新请求页（普通路径只计主请求；过载路径计祖先与精确类），47 缓存命中页，48 失效页（滚动/整池/LRU），49 保留但本帧未请求的页，50–51 帧序号低/高字，52 本帧新分配且需重光栅的页，53 本帧需重绘静态层的物理页（新分配 + 命中页静态失效），54 新祖先请求，55 新精确请求，56 `depthDeltaW = currentEyeW - cacheOriginW` 的浮点位模式（整池失效帧与静止帧为规范正零），57 本帧需重绘动态层/合并的物理页（恒有 53 ≥ 52、57 ≥ 53、7 ≥ 57），58 命中且静态层免重绘的页（47 − (53 − 52)，由 Seal 写入），59 本帧被 Per-Bounds 局部失效击中并标脏或挂起失效的页数，60 Merge 实际合并的页数（恒等于 57），61–63 为零。所有计数可检溢出。其后 32 × 16 字层记录（+12/+13 当前 grid 浮点位模式，+14/+15 本帧整页偏移；+14=0x80000000 表示该级失效），接 32 × 16384 字页表，随后每簇 5 字任务（槽、双字代次、簇、层掩码），从实际缓冲长度推导任务容量，按视图完整切面簇上界分配。vDepth 有两套物理切片：切片 0 为动态/最终合并深度（每页 16384 字，供 Project 采样），切片 1 为持久静态缓存深度（偏移 `(容量 + page) × 16384`）。

vPageMeta 前 256 字为头：0–31 保留（4 为持久缓存深度基准锚点 `cacheOriginW`，即上次真正全失效时的相机灯轴 W 坐标位模式；正常漫游帧不重写它），32 + 4×level 为每级 grid/scale 锚点，160 + 2×level 为新祖先/新精确请求计数，224 为淘汰列表游标，225 为候选数；随后每物理页 4 字（flags、owner level、owner page、LastRequestedFrame），再后为按 (LastRequestedFrame, page) 升序的 2 × nextpow2(Pages) 字候选列表。flags bit0 valid、bit1 动态层 dirty、bit2 pinned、bit3 静态层 dirty、bit4 持久待消费动态失效、bit5 持久待消费静态失效（对应 UE `VSM_EXTENDED_FLAG_INVALIDATE_DYNAMIC/STATIC`）；静态 dirty 恒蕴涵动态 dirty，挂起静态失效恒同时挂起动态失效。页表项 bit26/bit27 分别为动态/静态 dirty，合法状态只有全缓存、仅动态脏、静+动均脏三种，且脏位恒蕴涵 WRITE。无效地址不写入。仅本级映射可写，回退须有实际粗页与重投影，未服务样本使发布失败。深度使用相机相对米制灯轴坐标的单调有序浮点编码，并按固定基准 `cacheOriginW` 缓存：Raster 写入 `depth + depthDeltaW`，Project 在 Point 与 SMRT 路径解码后减 `depthDeltaW` 还原到当前相机帧。沿灯轴 W 的平移在 `|currentEyeW - cacheOriginW| <= 4096 m` 内不使整池失效；锚点非有限、当前 eye 非有限或超阈值时由 Setup 置整池失效标志并重置锚点（对应 UE 的逐级深度中心保护）。相机近平面、视口与投影决定首级，超出可表示范围须拒绝或明确报告。深度比较采用几何平面偏移，点采样的需求与采样位置同源。页边不改覆盖，宽整数边方程及左上规则，镜像只修一次，遮罩按灯视角梯度在深度竞争前判定。

## 静态页缓存

契约与失效：

1. **内容修订**：Scene/Geometry/Texture 的 `ContentRevision` 只在真实内容写入时递增，`Snapshot` 仍是每帧显示号。Scene 在首次发布、会话变化、行增删或行内容实际改变（含变换、可见性、阴影标志、绑定集）时递增；Geometry 在 GPAG 页安装/驱逐时递增；Texture 在 TEX8 页安装/卸载时递增；每个 residency 会话持有互不相交的修订区间，重启不会与前任别名。无操作批次、仅采样帧与仅移动相机的帧不推进修订。
2. **缓存键**：FDirectLighting 的 CPU 缓存键包含 Scene Session、Scene/Geometry/Texture ContentRevision、Light Revision、视口宽高、FOV/Near/Far 位模式和 VSM 预算。键变化、缓存未建立、设备代次变化或上一提交未确认时，下一帧带 bit1 全失效。
3. **整页滚动与深度基准**：Setup 将每级上一帧 grid/scale 与当前值比较；scale 变化或整页偏移 ≥ 128 页（|grid 差| ≥ 4）时该级失效，否则把有符号页偏移交给 PageUpdate。PageUpdate 将已缓存物理页重定位到新 owner 地址，越界或失效级的页清 owner 并回收；仍被请求的页计入命中，未被请求但有效的页保留并进入下一帧候选。整页滚动不要求清空整级。灯轴 W 方向由 `cacheOriginW` 与 `depthDeltaW` 解耦：正常漫游只在 Raster/Project 间换算同一偏移，只有锚点非有限或 |currentEyeW − cacheOriginW| > 4096 m 才触发整池失效并重置锚点。
4. **静/动双页与合并**：物理池每个物理页有两套 128×128 深度切片：切片 0（偏移 `page × 16384`）是动态/最终合并深度，Project 只采样它；切片 1（偏移 `(容量 + page) × 16384`）是纯静态缓存，与 UE `StaticCachedArrayIndex = 1` 一致。Clear 对动态 dirty 页清切片 0、对静态 dirty 页清切片 1，并跳过全缓存页；Cull 对静态投射实例（`GS_DYNAMIC == 0`）只在 `Header[53] != 0` 且重叠静态 dirty 页时发任务，动态实例只在重叠动态 dirty 页时发任务；Raster 将静态实例写入切片 1、动态实例写入切片 0，每纹素 `atomicMax` 写入深度加 `depthDeltaW`；Merge 在所有动态 dirty 页上执行 `切片0 = max(切片0, 切片1)`，恰在 Raster 之后、Project 之前，并把 `Header[60]` 每页加一。静+动均脏、仅动态脏与全缓存三态分别对应静态重绘、动态重绘加合并与零开销。`Header[57] == 0` 时 Clear、Cull、Merge 直接退出，Seal 写 0 组间接命令。稳态全部请求命中时命中/保留页仍留在页表中供 Project 采样，`H[46]==H[52]==H[53]==H[57]==0`，不产生光栅工作。
5. **物理页回收**：容量满时，PageList 将未 pinned 的已缓存页和无效页按 `LastRequestedFrame` 升序排序（无效页 age 为 0 优先），Allocate 只对新请求按 V1 的祖先优先、精确其次、粗级优先规则取页；取到 valid 候选时清其旧页表映射、减 retained 计数并记一次淘汰，保证不会分配失败或溢出。命中页在 PageUpdate 中更新 LastRequestedFrame。新分配页必同时置静态与动态 dirty。
6. **提交确认**：只有 RHI 接受（Receipt.Epoch 非零）的提交才把本帧缓存键、PageMeta 锚点和外部缓冲状态推进为有效历史；被拒绝的帧未执行也不推进，Consume 校验失败或设备重置会把历史标为无效并在下一帧全失效。
7. **每 lane 池**：当前 FDirectLighting 每个视图一条 lane，各自持有 Depth（两套切片）/PageMeta 持久池（预算 `Pages`×128 KiB + 元数据）与持久 `Vsm.Invalidations` 缓冲；共享跨视图池需要提升到 GpuScene 服务层，保持后续整体演进边界。
8. **Per-Bounds 局部失效**：Scene 发布时，`FPublication::Prepare` 为每个真实变更的投射者按 UE `PreSceneUpdate`/`PostGPUSceneUpdate` 的顺序收集旧包围盒（`Removed` 槽与 `Update` 的旧行）和新包围盒（`New` 与 `Update` 的新行），记录其 GPAG 几何索引、变换与静态/动态标志；静↔动切换在两个包围盒上都同时标静态与动态。`FDirectLighting` 仅当上次接受的 `SceneContentRevision` 恰好加一、Scene 记录的 `ContentRevision` 与之相符、无强制全失效条目且其余缓存键未变时，才把这份列表经 Upload lane 上传到持久 `Vsm.Invalidations`（4 字头 + 每项 16 字：Geometry、Flags、保留 2 字、12 字行主序变换），并跳过整池失效；超过 `KVsmMaxInvalidations = 4096` 条或修订跳跃时退回整池失效。`Vsm.Invalidate` 在 PageUpdate 之后运行，每个工作组处理一个条目，32 个 lane 分别负责 32 个 clipmap 级，用与 `KVsmCullGlsl` 相同的 64-ULP 误差包络把旧/新包围盒投影到本帧页表，只处理当前驻留的物理页：本帧被请求的 pinned 页原地标脏（静态失效同时标两层并更新 `Header[53,57,59]`、层位集与页矩形），保留但未请求的页写入持久 `INV_DYNAMIC`/`INV_STATIC` 位并计数 `Header[59]`，待其将来再次被请求时由 PageUpdate 消费为当帧 dirty，因此屏外保留页不会留下幽灵阴影。计数通过 `atomicOr` 的旧值判别，同一物理页不会重复计数。稳态无局部条目时不上传，只在 Reset 中将计数头字填零，Invalidate 以一个早退工作组结束。

模式开关与检查：`FVsmBudget::StaticCache=false` 时每帧对 PageMeta 全失效并关闭缓存命中，保持与 V1 每帧全重绘逐像素等价，用于 A/B。检查模式读出 Meta、完整物理池 Depth 与 PageMeta；生产模式只异步读 64 字报告。


## 独立验收

V1 记录每帧各遍端点、页和任务计数、每像素请求、遮挡、受影和环境合成。检查时允许读出页表和物理深度，生产只异步读报告。用已知平面、边界、镜像、双面、屏外和遮罩对照独立参考，区分确定错误、纹素足迹内离散和深度误差。按原生产设置重跑三件、密集件和全岛 landscape，固定验证、分辨率、驻留预算和相机；按实际切面及映射区分可比样本。以首末设备端点和阴影区间并集报告成本，单列诊断传输、显存、拒交、过载。未覆盖情况保留为未验。
