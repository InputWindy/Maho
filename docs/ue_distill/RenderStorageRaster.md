# 无附件光栅与图形阶段存储写

以本机只读 UE 5.6.1 CL 44394996 为依据。N 指 `Engine/Shaders/Private/Nanite/`，R 指 `Engine/Source/Runtime/Renderer/Private/Nanite/`，V 指 `Engine/Source/Runtime/VulkanRHI/Private/`。下文记录与[可见光栅](RenderVisibilityRaster.md)配套的设备和管线契约。Maho 的路径从 `Plugins/Rendering/` 起算，行号按 A14a 工作树。此处只列依据与接线要求，真机证据另验。

## 从离线变体到提交

1. R/NaniteCullRaster.cpp:1806–1835、1939、2123–2154、2242 定义并登记 HWRasterizeVS 和 HWRasterizePS，编译期决定允许的阶段与组合。2479–2493 分别给两个阶段设置深度独占等维度。2578–2603 把可编程和固定路径的变体纳入着色器集合。2717–2746 在准备图形 PSO 时给出空顶点声明、深度和光栅状态以及各阶段身份。4984–4997 按变体从着色器映射取实际程序。硬件路径可以保留独立的深度输出变体。
2. 同文件 5686 把图形工作登记为 Raster 并跳过自动开始通道。3241–3258 在命令中显式使用只有 ResolveRect 的 FRHIRenderPassInfo，设置视口、空流、空顶点声明和三角列表，关闭深度写且总通过。3454–3465 走普通硬件时按箱偏移取非索引间接命令，完成后结束通道。V/VulkanRenderTarget.cpp:562–566、1092–1103 处理无颜色且无深度附件的通道，直接取矩形左上及各轴长度，要求有效区域。UE 此处使用 Vulkan 渲染通道与帧缓冲。Maho 已有 Vulkan 1.3 动态渲染，等价传递区域及空附件即可。
3. N/NaniteRasterizer.usf:2575–2623 用实例号找范围，顶点号除以三得局部面，余数为角。范围外的三个角得到同一个裁剪位置，不能形成覆盖。范围内按原面取三个索引，按镜像和反向规则交换后两个角。2796–2852 保留原角重心与正反面，求真实像素输入和遮罩，满足阈值才写。N/NaniteWritePixel.ush:11–35、79–95 将通过的非负设备深度按原位编码。深度独占模式对一个 32 位字做原子最大，统一可见模式将身份和深度组成一个 64 位值后原子最大。UE 的目标为存储图像。Maho 在单样本下可用每像素一项的 SSBO 和同一无符号竞争规则。深度零无法独自证明远平面是否有覆盖，验证覆盖需独立标志或统一身份。
4. V/VulkanCommands.cpp:650–660、707–717 分别从设备参数缓冲读取一条非索引或索引命令。Maho 的 RHI/Private/VulkanCommandList.cpp:1357–1402 已验证索引间接命令的地址、范围、用途和绘制数。可用一次创建的线性角号索引保持相同顶点号语义，命令的实例数由 GPU 写入。每批只有一条命令、首实例为零时不依赖多绘制或非零首实例功能。零工作也要在设备覆盖命令，不能复用前一帧的数量。

## 能力及图形状态

- V/VulkanDevice.cpp:195–224、309 经 vkGetPhysicalDeviceFeatures2 取得核心特性，应用平台限制后作为 pEnabledFeatures 传入创建。V/VulkanExtensions.cpp:281、317 分别处理 64 位缓冲和图像原子。Maho 在 RHI/Private/VulkanContext.cpp:265–278、318–333、685–702、733–751、859–860 分开查询和开启设备功能。Vulkan SDK 的 VkPhysicalDeviceFeatures 中，vertexPipelineStoresAndAtomics 保护顶点阶段存储写和原子，fragmentStoresAndAtomics 保护片元阶段存储写和原子。顶点仅写错误码也要启用前者。两者与存储目标的 64 位原子支持相互独立。设备缺少任一实际使用的能力时，在创建相应管线前拒绝该路径。
- 从同一物理设备的 VkPhysicalDeviceLimits 读取 framebufferNoAttachmentsSampleCounts 的单样本位和 subPixelPrecisionBits。在原点为零、视口正高的契约内，每轴尺寸须同时落在 maxFramebufferWidth 或 maxFramebufferHeight、maxViewportDimensions 与 viewportBoundsRange 里。像素总数、字节和偏移还受存储缓冲与索引范围限制。能力查询必须匹配实际设备和生存期，参照 Render/Public/Render/IRender.h:1199–1214 的版本化伴随服务，保留原跨模块类型及虚表。
- RHI/Private/VulkanResources.cpp:2307–2369、2397–2408、2433–2444、2474–2506、2534–2539、2679–2704 已能创建空顶点布局、共享 VS 和 PS 推送常量、使用零颜色附件和未定义深度格式，但入口拒绝两者同时为空。结合 VulkanCommandList.cpp:187–198、267–311 的显式区域，可把双 Unknown 解释为专用存储写形态。需要 VS、PS、合法非空存储组、无深度测试或写入或偏移、无混合、无多余颜色格式。原有纯深度允许无 PS 的情况保持。RHI/Public/RHI/IRHI.h:1373–1428、Render/Private/RenderModule.cpp:109–163 及 RHI/Private/VulkanPipelinePrewarm.cpp:42–63、94–118、139–153 已按格式、阶段、绑定及状态区分和复制，预热实际创建复用同一入口。无需假颜色目标。
- 仓库根 cmake/MahoOfflineShaderPack.py:326–383、429–437、699–723 通过程序名和阶段在两种目标上离线生成库。图形变体应复用同一 vertex_factory、生成的块布局及 texture_sample 片段，按需区分有无纹理。不要把计算阶段的本地组声明或内置变量带入图形阶段。Set 0 的 12–19 可分给场景、三份几何表、任务、存储目标和两份纹理表，4 为图集。RHI/Private/VulkanTypes.h:509–535 的存储读写覆盖顶点、片元和计算。间接命令和角号索引另用 IndirectRead 和 IndexInput。跨同步区要完整声明清空、绘制、后继归约与复制的先后，同图反馈在消费者之后压实。

验收需分别实测设备能力、PSO 创建和缓存复用、空工作、有效几何与遮罩、片元存储写和后继读取、拒绝与退役。关闭遮挡时绘制同帧完整集合以核对最终深度。离线编译成功或计算原子测试无法证明上述图形工作已生效。
