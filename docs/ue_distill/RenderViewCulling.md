# 从相机与实例到可见簇和二阶段遮挡

本机只读核对 UE 5.6.1，CL 44394996。路径从 `Engine/` 起算，E 代表 `Source/Runtime/Engine/Private/`，R 代表 `Source/Runtime/Renderer/Private/`，S 代表 `Shaders/Private/`，N 代表 S 下的 `Nanite/`。以下区分 UE 的实际行为和 Maho 的接入约束。A9 的诊断组号与设备安装切面只能证明驻留路径。本文没有给出实际相机剔除、HZB 或光栅已运行的结论。

## 视图、原点与反向 Z

| 源码与入口 | 从调用关系得到的约束 |
| --- | --- |
| E/SceneView.cpp:648–689、1209–1228，`FViewMatrices::Init`、`UpdateViewMatrix` | UE 行向量先减相机原点再转入视空间。无旋转时世界 X、Y、Z 分别对应视空间 Z、X、Y。平移世界原点移到相机，随后用去平移的视图矩阵。两套变换不得混用。 |
| R/Nanite/NaniteShared.cpp:110–191、244–271，`CreatePackedView`、`CreatePackedViewFromViewInfo` | 每视图保存当前和上次视图、投影、预平移高低位、前向、近面、视口、光栅目标尺寸、反向剔除标志。当前视口与历史 HZB 测试矩形分别传入，两者可能不在同一坐标系。 |
| N/NaniteSceneCommon.ush:31–42，`CalculateInstanceDynamicData` | 当前和前帧的局部到世界矩阵分别配合各自的视图预平移。保留实例最后一次更新帧。仅移动相机也会改变相对坐标。 |
| `Source/Runtime/Core/Public/Math/PerspectiveMatrix.h:124–151`，`TReversedZPerspectiveMatrix` | UE 视空间前方深度为正。有限远时令近、远距离为 n、f，前方深度 d 对应设备深度 `n/(n-f) + fn/((f-n)d)`。无限远时为 `n/d`。两种公式在近面均为 1。 |
| E/SceneView.cpp:480–546，`CreateInvDeviceZToWorldZTransform`，S/Common.ush:1378–1382，`ConvertFromDeviceZ` | 从投影矩阵提取深度系数后解析反演。正交是仿射，透视是倒数关系。UE 此处对背景除零有专门的小量调整，不能据此改变遮挡或像素深度竞争的判据。 |

Maho 路径相对 `Plugins/`，项目头位于 `Projects/DefaultGame/Plugins/ProjectImporter/Public/ProjectImporter/`。项目的 `ProjectImporterTypes.h:570–580`、`RenderSceneIndexValidation.h:49–56` 给出相机 ID、位置、目标、垂直视角弧度和有限近远面。相机选择归项目。World/Components/Public/Components/StandardComponents.h:359–370 的上方向缺省为 +Y，World/SceneMirror/Private/SceneMirrorModule.cpp:39–56 读取主相机姿态。多视图要显式传递每个视图的相机和区域，不能重复使用一个主相机替代。

- Foundation/Math/Public/Math/IMath.h:349–364、465–547、550–585 的 `FMat4` 按列存储、左乘列向量。复用 `LookAt`、`Perspective` 和 `PerspectiveInfiniteReverseZ`，组合顺序为投影乘视图乘实例局部到世界。有限远相机保留原远面。前向为视空间负 Z，`d = -z_view = w_clip`。设 `A = P.At(2,2)`，`B = P.At(3,2)`，有 `deviceZ = B/d - A` 与 `d = B/(deviceZ + A)`。无穷远的背景零值不作有限位置重建。区分无覆盖和远面深度相等。反向 Z 清零、近处取大，遮挡使用原始设备深度。
- 投影内已翻转 Y。正高的 Vulkan 视口用 `origin + (ndc.xy + 1) * size/2`，不再复刻 UE 从上正到下正的二次翻转。光栅、HZB 和着色入口共用像素中心及同一实际投影，包括抖动和子视口原点。按视口宽高求比例。检查零视口、非有限值、极端视角及目标方向。现有 `Perspective` 对极端 FOV 有防御限制，项目验证的取值区间更宽，接入时应明确支持范围，避免静默改变相机。
- 当前显示状态、上一次成功提交的状态和历史有效性须一起记录。跨帧重投影分别使用匹配的实例与相机历史。大坐标的预平移应在精度丢失前完成。相机原点已计入局部到相对世界时，视图只保留旋转。按[GPU Scene 与顶点工厂](RenderGpuScene.md)处理首次出现、删除复用、静止重绘、未提交和多次模拟步。

## 从实例到组和簇

1. N/NaniteInstanceCulling.usf:221–233、257–267、289–341、361–438、461–501 的 `InstanceCull` 先核对实例与图元有效性，再按视图组的首下标、数量或活跃位逐视图读取。通过者将视图、实例、节点 0 和有效子掩码送入根队列。主遍被遮挡的实例通过 `WriteOccludedInstance` 连同视图号存入复测列表。用局部包围中心、半径向量、两帧局部变换做 `FBoxCull`。视锥和遮挡的结果在不同视图之间不能共享。
2. N/NaniteHZBCull.ush:414–442、444–540、543–557 的 `BoxCullFrustumOrtho`、`BoxCullFrustumPerspective` 分别使用投影后绝对轴向量的加和及透视盒八角测试。透视先取得一角和三条边，按角对计算正负 x、y 与 w 的平面距离及 w 区间，最后检查近远面。仅当所有角落在同一平面外时才整盒排除。跨过 w=0 的盒退回全屏矩形。N/NaniteCullingCommon.ush:371–384 的 `Frustum` 保留近、远裁剪需求。
3. 对 Maho 的 Vulkan 裁剪体，六个内侧非负距离为 `w+x, w-x, w+y, w-y, z, w-z`。直接用局部到裁剪的八角变换保留镜像和旋转非均匀缩放。先在齐次空间判断，绝不以负 w 透除后的角决定剔除。近面相交保留并送能裁剪的光栅路径，跨视点或透除不稳定时跳过 HZB。边界贴合及数值误差范围按保守侧处理。不要只测试包围盒中心或为包围球沿任一单轴缩放。变形需额外包围，见 N/NaniteClusterCulling.usf:95–224 的 `TransformNodeCullingBounds`。
4. S/SceneData.ush:1094–1118 的 `ComputeInstanceDerivedData` 取得轴长、最大轴长和行列式符号。N/NaniteRasterizer.usf:153–171 的 `ReverseWindingOrder` 将镜像、图元反向开关、视图反向标志异或。Maho 对正交旋转乘有符号对角缩放可用最大绝对缩放保守放大半径和长度。若允许剪切，最大轴长会低估最大伸长，需有证明的矩阵范数上界，法线用逆转置。绕序规则还须包含固定的投影与视口约定，硬件和软件按同一约定判正面，保留原角序供着色入口重取。双面材质不得被单面测试剔除。
5. N/NaniteClusterCulling.usf:392–471、484–546 的 `ShouldVisitChild`、`OnPostNodeVisit` 先测启用位、距离、误差及视锥与 HZB，再对可见的叶发页请求，已驻留也刷新热度。N/NaniteHierarchyTraversal.ush:82–93、116–154、182 只将可见且已装入的子引用送入下一级。N/NaniteClusterCulling.usf:663–710、739–784、853–876 的簇路径重新判断簇盒，缺页形成的流送叶仍可绘制，裁剪需求强制硬件路径。重测的簇携带已知软硬件判据。

### 投影误差和组一致性

R/Nanite/NaniteShared.cpp:81–88 的 `FPackedView::UpdateLODScales` 使用投影纵向系数乘视口高度的一半，分别除以细节与硬件阈值。Maho 对负的纵向系数取绝对值。N/NaniteClusterCulling.usf:240–286 的 `GetProjectedEdgeScales` 正交返回单位尺度。透视将保守球中心分解为前方深度和离轴距离，由球切线和截近面的圆求余弦范围，将深度上下界限制到近面之后，再分别相乘。若球完全在近面之前，先结束可见性判断。等价移植时需先处理眼点与球心重合、眼点在球内、球与近面相切、零半径和浮点舍入下的根号定义域。有不确定性时保留候选，避免无效数进入排序。

同文件 288–337 行 `ShouldVisitChildInternal` 在最小投影尺度小于等于父误差阈值时请求细化，`SmallEnoughToDraw` 以严格大于作为互补判据。第 304 行已停用按最小误差提前拒绝。当前 UE 的误差乘最小轴，球和硬件边长乘最大轴；误差使用最小轴属于其质量策略。若 Maho 要求任意非均匀变换下的保守误差界，须用最大伸长上界并核对同一像素预算。硬件判据独立于细化。UE 的优先级是阈值与最小尺度之比，零尺度边界要有显式最高优先级编码。

- Rendering/GeometryBuilder/Public/GeometryBuilder/GeometryPagesTree.h:64–107 的 `PartBounds` 对 part 聚合局部盒，同组共享父误差和球，根无父阈值。几何盒只覆盖该 part 的簇，不能用某一细 part 不可见证明所有同组粗簇不可见。视图切面按实例和组整体选取，沿[组依赖](GeometryGpuInstall.md)保留全部上游组。仅当该视图中全部父同时允许被替换、安装状态完整，才成组展开。最终再按单簇排除。缺页、缺上游、未达细节门槛均保持完整粗表示。实例盒须包围可绘制的所有层。
- Rendering/GeometryGpu/Public/GeometryGpu/IGeometryResidency.h:34–80 的 `FGeometryFrame` 只在当前图中借用目录、表、池、链接和状态。Rendering/GeometryGpu/Private/Shaders/KGeometryCutGlsl.glsl 的 `gcValid`、`gcPartLoaded`、`gcExpanded`、`gcLeaf` 连接资源与快照、物理槽代次和树槽。先验快照，再使用修补地址。旧任务不得对新快照重新解释。已安装的最细切面是上限，实际切面属于每个实例与视图。
- A9 `Record` 的显式组号只供诊断，`KGeometryDemandGlsl.glsl` 用 32 位掩码保留各个种子所属页。真实遍历须在设备生成组需要和优先级，将需求队列与计数接入闭包传播。超出单批位宽时分批保留归属、去重、报告容量与溢出。不能把 32 当成全场视图或组数上限。跨视图合并流送需求时保留最高优先级和热度。Rendering/GeometryGpu/Public/GeometryGpu/GeometryStream.h 的 `Select` 以完整新一代反馈替换上一代，不能按切片逐次覆盖。只有完成回读的同一代结果可交给流送拥有者。CPU 不参与逐实例判定或生成间接数量。

## HZB 构建和采样

- R/SceneTextureReductions.cpp:116–176、240–267、365–378 的 `BuildHZB` 与 `BuildHZBFurthest` 以每轴向上取二次幂再减半、最少 1 为首层物理尺寸。级数为长边首层尺寸以 2 为底对数的向下取整，至少 1，通常停在长边 2。远、近两种结果用独立纹理。S/HZB.usf:103–162、183–212、228–288 的 `Gather4VisZ`、`HZBBuildCS` 读取四个父深度。需要联合场景和可见性深度的变体先逐样本取大，随后远端取最小、近端取最大，组内共享存储进一步归约。遮挡测试消费远端。未覆盖像素的零深度应传播到所有覆盖它的远端块。任何被遮罩测试舍弃的像素均不能写入遮挡源。
- 初次核对可使用可精确存放深度的 R32 浮点链。每个有效父像素应进入覆盖它的子块。单轴只剩一格、奇数末行末列、非零视口原点和二次幂填充需要单独检查，严禁跨视图引入遮挡。若用截断精度，最远深度只能向远侧舍入。多级合并时确保组内屏障覆盖所有活跃 lane，跨工作组或跨派发用 RDG 生产消费依赖。跨帧读写必须满足[提交与退役](RenderSubmission.md)的最后使用条件。
- N/NaniteHZBCull.ush:40–107 的 `MipLevelForRect`、`GetScreenRect` 以最近角深度为对象上界，按单采样像素中心得到闭区间，先右移一位映射首层。对各轴的右端减左端取最高有效位，取两轴较大值，4×4 足迹再减一，最低为零。将两端分别右移后若任一轴跨度大于 3，须再升一级。忽略端点对齐会漏采。135–200 行 `GetMinDepthFromHZB`、`IsVisibleHZB` 取覆盖范围的最小深度，`objectNearest >= minDepth` 仍可见。等深不得判遮挡。多采样、保守光栅或受定点量化影响时须证明足迹包含所有可能命中样本。采样用点取值或整数地址，禁止双线性过滤制造遮挡。
- N/NaniteCullingCommon.ush:424–433 把单视图 HZB 测试原点置零，共享目标的多视图用各自矩形。R/Nanite/NaniteCullRaster.cpp:6242–6249 绑定历史纹理、物理尺寸、点采样和队列容量。共享图集在粗层若有跨区归约，应分层隔离或保证只能降低遮挡能力。历史 HZB 的区域、投影、抖动、实例变换与时间戳必须匹配；本树是否已采用这些布局要由实际纹理读回证明。

## 先预测，再用本帧可见性复测

1. R/SceneVisibility.cpp:5269、5315–5335、5344–5356 处理视图历史重置。R/DeferredShadingRenderer.cpp:1388–1398 根据早期深度完成情况传入上一帧 Nanite 或场景 HZB。R/Nanite/NaniteCullRaster.cpp:3821–3825 在无有效历史时关闭双遍。Maho 的相机切换、历史丢失、变换跳变和不兼容的尺寸或修订应以无历史路径启动，保留当前视锥可见候选。
2. N/NaniteCullingCommon.ush:447–491 的 `FBoxCull::HZB` 在主遍以旧变换投影，旧盒跨近面时跳过。历史只能形成暂缓集合。实例记完整身份，节点记被挡的子掩码，簇记具体任务，见 N/NaniteInstanceCulling.usf:221–226、436–438 和 N/NaniteClusterCulling.usf:462–464、492–511、858–876。每次只在最先被挡处暂缓，避免把同一子树多次加入。
3. R/Nanite/NaniteCullRaster.cpp:6439–6515 先主遍剔除和光栅，再用本帧已通过竞争的可见性和深度调用 `BuildHZBFurthest`。第 6460 行注释提到近端，普通几何分支 6487–6500 行实际生成并绑定远端。后遍以当前视图和当前 HZB 复测暂缓项，跨近面保留。恢复的簇参与同一目标的深度竞争。完成后从最终覆盖结果准备下一帧历史。仅使用旧帧遮挡结果直接丢弃会导致相机移动或遮挡物移开时出现空洞。

## 间接工作和验收

R/Nanite/NaniteCullRaster.cpp:4117–4135、4256–4303 的 `AddPass_InitNodeCullArgs` 和 `AddPass_NodeAndClusterCull` 提供按层间接路径。主机仅按真实最大深度录制，层间交替两份参数，末尾由候选簇数生成簇派发。N/NaniteClusterCulling.usf:1029–1071 的 `InitNodeCullArgs`、`InitClusterCullArgs` 清空未用层并写入派发三字。N/NaniteHierarchyTraversal.ush:95–105、365–390 的 `NodeCull` 按实际长度确定本层末尾，推进下一层起点和组数。N/NaniteClusterCulling.usf:627–658、906–950 的 `EmitVisibleCluster` 与 `CalculateSafeRasterizerArgs` 协调软硬件两端增长的可见列表。安全限制能防越界，不能证明完整覆盖。

Maho 的 Rendering/RHI/Public/RHI/IRHI.h:371–376、774–782、944–945 支持 `StorageReadWrite`、`IndirectRead` 与 `DispatchIndirect`。把间接三字和核内仍需读的计数分开，空视图也要覆盖旧参数。设备列表逐类记录尝试数、容量、有效数和溢出，保证计数不回绕。超过派发或存储上限须拆分，无法完成时报告失败并保留有效帧。跨层、主遍与后遍以及两个生产者之间显式建立读写依赖，不依靠工作组之间的自旋。跨队列消费时另取同步凭证。

- 独立用双精度重算每视图八角裁剪、近远深度、像素范围、误差条件和完整组切面。先核对筛选前的粗细覆盖，再对照实际剔除与软硬任务。覆盖等值、零尺寸盒、眼点在盒内、近面相交、极端宽高比、镜像和非均匀变换、多段和多实例共享、视图分区及不同细节门槛。
- 从真实胜出深度逐格复算 HZB 每一级。测单像素孔、透明遮罩孔、边缘和跨层对齐、奇数尺寸、1×N、同深平面、快速移动、遮挡物消失、视图切换、实例删后复用。主遍暂缓和后遍恢复分别对照。与禁用遮挡的同帧几何参考比对最终覆盖、深度和胜出身份，定位任何误杀。
- 导出实际输入与消费的实例代次、资源快照、视图、节点、组、簇、物理页、请求、间接命令和历史有效性。核对零工作、极限容量、超预算与提交拒绝。分别记录有效工作量、峰值容量、实际 GPU 耗时、阻塞计数、验证和退役结果。光源候选、阴影与间接光必须各自给出独立接线证据。
