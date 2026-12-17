# V0 / V1 方向光虚拟阴影

依据本树 docs/ue_distill/RenderVsm{Clipmap,Pages,Raster,Cache,Projection}.md、RenderVsmManualPcf_UE56_DISTILL.md 和 RenderShadow{Reception,Casters,Coverage,Rays}.md。本轮以固定切面的确定性硬影建立可测对照，并加入 UE 5.6 接收端 Normal Bias 与可选的 VSM-aware ManualPCF3x3。保留旧求交契约和检查用例，显式选择新后端，VSM 不调用求交，不使用相机候选缩减投射集合。单视图单投影方向光，每个方向光槽独立辨认，空请求合法，超出支持的投影集合须报错。V2 扩展灯与视图共享，V3 做持久缓存，本轮每次图录制重建有效页。

## 生产和消费

版本化 GpuScene 接口新增独立 VSM 预算、帧句柄和报告，存放于 GpuScene 的 VirtualShadowMap 模块。保持 RDG 内核与其依赖的 GPAG、顶点工厂、表面和光表同层，不在插件间互引私有定义。独立预算和帧快照为以后接入跨图缓存服务保留边界。播放器提供预算和检查，新增 --vsm-pages=N 选择该生产者，需 --shadow-visibility；--vsm-filter=point|pcf3x3 选择滤波，默认 pcf3x3；--vsm-normal-bias= 设置 UE 式法线偏置，0 关闭；--vsm-bias= 仍是投影分辨率偏置。旧生产者保留原语义。View.Tree 继续为全部允许投射的槽求同一切面，VSM 省去射线专用 View.Casters。直接光 Prepare 产出原始灯和接收者，Project 填原逐灯遮挡位，Apply、Consume、Indirect.Compose 继续使用原缓冲。按后端分别验证报告，不混用射线命中和片元计数。VT 在同图压实之前记录实际请求与命中。失败提交不发布，无同步等待。

## 逐像素可见度契约

每像素记录为 15 个字（位置 0–2、位置微分 3–10、标志 11、面向修正后的单位着色法线 12–14），随后是 `ShadowMaskWords(HighWater)` 个请求位图和 `ShadowFactorWords(HighWater) = (HighWater+1)/2` 个 16-bit 线性遮挡量（每槽 0 为可见、65535 为完全遮挡，两槽共用一个 DWORD）。Apply 以 `visibility = 1 - occlusion / 65535` 乘入逐灯项。射线后端仍只写 0 或 65535；VSM 的 Point 模式同样只写两端，ManualPCF3x3 写连续值。`ShadowHeader[17]` 精确统计完全遮挡（occlusion == 65535）的请求数，因此 `After[7] + H[17] == Before[7]`、`Contributions + H[17]` 与未遮挡贡献数守恒不变；部分遮挡保留正贡献，不改变计数。检查校验未请求槽为零、完全遮挡计数精确，以及射线后端的请求与命中数。

## Normal Bias 与 ManualPCF3x3

Normal Bias 按 UE 5.6 `VirtualShadowMapProjectionCommon.ush:139-145` 的米制公式 `max(0.0002, (NormalBias/1000) * d / cotHalfFovX)` 沿着色法线偏移接收点；法线由直接光 Prepare 按正面标志翻转并安全单位化，背景或无效法线写零。Mark 与 Project 使用同一个偏移后的世界点计算 Clipmap 级和投影坐标，避免命中未标记页。`vsBias` 保留接收平面斜率补偿，并在 `abs(z) == 0` 或斜率触及上限时安全钳位到 1 米。

`EVsmFilterType::Point` 采样单个接收纹素。`EVsmFilterType::ManualPcf3x3` 移植 `ShadowFilteringCommon.ush:97-119,244-261` 的 4×4 源足迹权重核：`w = [1-fx, 1, 1, fx] ⊗ [1-fy, 1, 1, fy]`，对 16 个 tap 独立解析基准级页表；`LODOffset > 0` 时用整数页父变换回退到粗级并重投影该 tap，空纹素视为可见，越界页和无效页剔除该 tap 权重后按有效权重和归一化。只有中心接收页无效或有效权重和为零时才记未服务故障。该滤波器是 Maho 在 UE 页/偏移数学之上的扩展层，不是 UE 方向光 VSM 的默认路径。

## 图与字布局

每遍使用原 LightWork 推送常量及 Vertex 的二维派发索引。三份额外瞬态缓冲分别为 vMeta、vDepth 和 vArgs。元数据前缀和页表由 RDG 填零，物理深度按实际分配页清零，空深度为 0。绑定序号从 0 计，除间接读取外均为 SSBO。

| Vsm 阶段 | 绑定 | 工作组数 |
| --- | --- | --- |
| Setup | 0 vMeta, 1 shBuffer, 2 vDepth | 1 |
| Mark | 0 vMeta, 1 shBuffer | ceil(像素数 / 64) |
| Allocate | 0 vMeta | 32 × 16384 / 64 |
| Propagate | 0 vMeta | 同 Allocate |
| Clear | 0 vMeta, 1 vDepth | 物理容量，每组核实际有效数 |
| Cull | 0–3 场景和几何, 4 vQueue, 5 vMeta | max(1, Scene.HighWater) |
| Seal | 0 vMeta, 1 vArgs | 1 |
| Raster 或 RasterTextures | 0–3 场景和几何, 4 vDepth, 5 vMeta, 6–7 纹理表与反馈，另带 Atlas | 由 vArgs 间接派发，每任务一组 |
| Project | 0 vMeta, 1 shBuffer, 2 vDepth | 同 Mark |

vMeta 前 64 字为报告。0 版本 1，1 故障，2 物理容量，3 簇任务容量，4 灯槽加一（无则零），5 有效层位集，6 去重请求页，7 已分配页，8 投射实例，9 任务，10 投射簇面数，11 深度写入片元，12 遮罩，13 拒绝，14 VT 采样，15 VT 请求层数，16 粗级采样，17 未服务，18–23 光栅保留，33 首级指数，34 投影分辨率偏置，36 额外分辨率偏置，37 NormalBias 浮点位模式，38 `EVsmFilterType`，其余保留。所有计数可检溢出。其后 32 × 16 字层记录，接 32 × 16384 字页表，随后每簇 5 字任务（槽、双字代次、簇、层掩码），从实际缓冲长度推导任务容量，按视图完整切面簇上界分配。vDepth 每物理页 128 × 128 个 uint。灯轴向光为正，深度使用相机相对米制灯轴坐标的单调有序浮点编码，统一各级 Z 基准，避免远面截断。无效地址不写入。仅本级映射可写，回退须有实际粗页与重投影，未服务样本使发布失败。相机近平面、视口与投影决定首级，超出可表示范围须拒绝或明确报告。深度比较采用几何平面偏移，点采样的需求与采样位置同源。页边不改覆盖，宽整数边方程及左上规则，镜像只修一次，遮罩按灯视角梯度在深度竞争前判定。

## 独立验收

V1 记录每帧各遍端点、页和任务计数、每像素请求、遮挡、受影和环境合成。检查时允许读出页表和物理深度，生产只异步读报告。用已知平面、边界、镜像、双面、屏外和遮罩对照独立参考，区分确定错误、纹素足迹内离散和深度误差。按原生产设置重跑三件、密集件和全岛 landscape，固定验证、分辨率、驻留预算和相机；按实际切面及映射区分可比样本。以首末设备端点和阴影区间并集报告成本，单列诊断传输、显存、拒交、过载。未覆盖情况保留为未验。
