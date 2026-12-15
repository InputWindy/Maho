# 绘制消费的时间窗和资源寿命

## 模型与反例

显示帧 f 读取的世界步 s(f) 可以相等，也可以跨越多步。给定已确认世界 W 和视图 v，令 R 为同一读点的可绘制实体有序序列。实例记录由变换、可见性和资源参数决定。把绘制按实心和混合阶段划分为 R 的两个稳定子序列，不能按资源任意重排。写入命令缓冲的矩阵和绘制参数必须来自当前读点，镜头和环境也必须在该时间窗内选取。

- 若模拟在一次显示前跨越 k 步，只需要最终 s(f) 的提交。把矩阵提取放在逐模拟步任务中，会计算 k 份，其中 k−1 份无人消费。零步重绘则不能依赖某个新任务初始化读取状态。
- 已写入世界但发布失败时，不得取未确认状态，亦不得仅凭一个版本号继续读取已被覆盖的旧列。读点中禁止结构迁移、删除、切换注册表及冲突写入，包括相机指针与默认环境选择。
- 设 CPU 借用区间为 [a,b)，命令录制发生在其中，最后使用资源 r 的 GPU 提交完成时刻为 c(r)。列地址不得跨 b。资源释放必须晚于该资源所有在途提交的 c(r)。同步 CPU 归还不保证 GPU 已完成。反过来，当命令只持有复制的常量和由资源池维护的句柄时，不需要把 ECS 借用延长到 GPU 完成。
- 只在调用成功路径归还借用会污染后续帧。录制失败、窗口最小化、导入失败、正常退出和资源池切换都需要核对读点和回收顺序。

## UE 5.6.1 CL 44394996

以下路径相对 `Engine/Source/Runtime/`。UE 的渲染线程可与游戏线程重叠。本机引擎现有宿主在显示结束前汇合录制工作，因此可采用受限借用。若未来放开跨帧重叠，必须为读取的列和引用对象提供稳定版本或等效的同步机制。

- `Renderer/Private/SceneRendering.cpp:4945–4968` 的 BeginRenderingViewFamilies 在提交视图族之前要求世界完成帧末更新。5110–5123 将渲染和清理按顺序交给 SceneRenderBuilder 执行。视图族读取的代理必须属于这一次提交。
- `Renderer/Private/SceneVisibility.cpp:4016–4053` 的 GatherDynamicMeshElementsForPrimitive 取代理，按视图掩码收集批次并记录视图和原语索引。4739–4756 等待动态收集，再提交上下文并建立绘制阶段。4758–4771 等待相关任务全部完成后才清空视图包并批量释放。这支持按消费期组织可见行和局部绘制参数。
- `RenderCore/Private/RenderingThread.cpp:1066–1097,1314–1322` 的 FRenderCommandFence 依照同步深度和活动管线设置前置关系并等待完成任务。渲染命令执行结束、交换链翻转与 GPU 资源不再被命令引用属于不同条件。

## Vulkan 契约

[Khronos 对象寿命](https://docs.vulkan.org/spec/latest/chapters/fundamentals.html#fundamentals-objectmodel-lifetime) 区分命令调用使用的主机内存和录制后仍可被访问的对象。[vkDestroyBuffer](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroyBuffer.html) 的 00922 和 [vkDestroyImage](https://docs.vulkan.org/refpages/latest/refpages/source/vkDestroyImage.html) 的 01000 要求引用资源或相应视图的已提交命令全部执行完毕。[vkWaitForFences](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForFences.html) 规定成功等待的栅栏集合与状态。CPU 只读期不能取代这个证明。

## 本地基线核对

- `Projects/DefaultGame/App/MahoGamePlayer/Private/Main.cpp:2927–3016` 首个回调请求一步，后续实时回调可零步或多步，失败后不绘制。3025–3034 的 BuildFrame 在帧线程组装并异步录制，再等待最后提交。3097–3120 和 3464–3506 记录上次成功帧的可见数量，发生在脚本停止和保存重载之前。纯模拟模式按变换与网格组合计数，不需要图形模块。
- `Plugins/World/SceneMirror/Private/SceneMirrorModule.cpp:115–182` 旧路径按块、行顺序取可见网格，TRS 直接来自实体变换。相机优先第一个主相机，否则取第一个相机。`Plugins/Rendering/SceneRenderer/Private/SceneRendererModule.cpp:457–525,555–633` 旧路径在组图时取环境，在工作线程又取相机和原语。两趟绘制分别处理实心和混合，顺序不可改变。实际用到网格、底色、透明分类、反照纹理及变换，无需逐项复制整份材质。原 `SceneRendererInternal.h:89–120` 由混合模式和底色 alpha 判定，必须保留两个分支和阈值。
- `Plugins/Rendering/RenderKit/Private/RenderKitModule.cpp:2155–2193,2454–2469,2680–2711` 分别为天空、时域投影和备用 HDR 路径取相机。1655、1761、1996、2190、2342、2684、3036、3152 在不同位置读环境，涉及灯光、反射探针和贴花向量。环境必须与帧相机一致。初始化阶段也会调用 EnsurePostProcessInitialized，需区分帧外初始化与帧内读取。
- 以下路径相对 `Plugins/Rendering/`。`Render/Private/RDGBuilder.cpp:1078–1099,1134–1144` 让录制任务依赖槽准入，并声明对当前命令句柄的写入。`Render/Private/RenderModule.cpp:1412–1499,1516–1571` 的提交任务读取全部命令句柄。无可展示目标仍可提交。宿主应在任务完成后结束借用，不得在 BuildFrame 刚返回时就释放。`Engine/Core/Private/Task/TaskGraph.cpp:569–585` 等待无效句柄会立即返回，异常路径必须避免沿用上一提交句柄。
- `RHI/Private/VulkanCommandList.cpp:440–457` 将对象常量录入命令。`RHI/Private/VulkanRHIModule.cpp:1802–1830` 在复用槽前等待该槽栅栏再清理。`RHI/Private/VulkanResources.cpp:828–841,1484–1498,3038–3047,3114–3151` 把已失效的逻辑句柄对应资源放入活动槽的待删队列，随后经隔离队列推迟到再次安全回收。退出走既有设备关闭路径。不得在每帧增加全设备阻塞。
- `Projects/DefaultGame/Plugins/ProjectImporter/Private/WorldAssets.cpp:1884–1974` 在导入时按实例材质槽生成变换与网格组件。`WorldEnvironment.cpp:156,831` 发布场景环境。`ProjectImporterModule.cpp:323–390` 归还纹理、网格和实体。`Plugins/Rendering/Render/Private/RenderModule.cpp:1105–1143` 的网格编号可立即复用，底层缓冲延迟释放。导入、卸载和槽复用必须在借用区间之外串行进行，旧网格编号不得持久解析到新资源。

## 宿主和消费接口定案

宿主在图形路径的最后一次成功模拟后，用显示帧号构造唯一 `FRenderSceneRead`。零步重复读、跨步只读最后版本。帧在 Setup 前开启，在提交任务等待完成后归还。构图失败、缺少新提交或异常退出时先排空已派发工作再释放。CPU 专用模式不打开读取。退出时只对成功渲染的最后场景做一次只读组件计数，统计有变换的可见网格。

`ISceneMirror::GetActiveScene` 返回当前 `FRenderSceneView` 或空。RenderKit 在组图期间借用同一帧的环境和相机，帧外初始化仍允许按值获取环境。场景绘制把视图地址传入工作任务，按块遍历只读变换和网格列。保持原始两趟顺序与跨块绑定缓存，先测可见性和 `IsBlendedMesh`，再解析有效网格并用 `FMat4::MakeTRS` 填写推送常量。没有逐体镜像或持久绘制列表。每帧访问两遍候选网格，变换仅对可绘制行取用。N 个候选、D 次绘制、C 个块，遍历 O(C + N + D)，矩阵计算 D 次，绘制端除现有设备命令外只保留常量级临时值。帧视图的块描述符另计 O(C)。

不可让导入、脚本停止或世界保存重载跨过未完成的录制期。验证零步与多步、空帧、主相机移除、可见与混合分流、错误归还、导入以及渲染输出。GPU 时间和回收需看真实设备数据。

### 提交汇合复核

`Render/Private/RDGBuilder.cpp:1016–1051` 将命令列表句柄保存在连续且本帧地址不变的数组里，容量不足在任务注册前拒绝该 pass。`Engine/Core/Public/Core/Task/TaskBuilder.h:39–43` 为 ReadSpan 生成区间访问声明，`TaskSystem.h:171–187` 在提交时推导前置关系并登记写者。`Engine/Core/Private/Task/AccessLedger.cpp:167–173,230–244` 为严格读加入重叠范围中的点写者。因此即使不创建 Present pass，提交仍然汇合每个实际执行的场景读取者。构建入口将上轮提交句柄置空，避免早退时宿主误等已完成的旧任务。提交任务的存在只证明该汇合点已建立，GPU 验证和设备故障需由 RHI 独立报告。
