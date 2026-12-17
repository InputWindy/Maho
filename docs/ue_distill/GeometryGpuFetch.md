# GPAG 的第一次 GPU 解码与回读

本机只读核对 UE 5.6.1 CL 44394996。UE 路径相对 `Engine/`，`N/` 代表 `Shaders/Private/Nanite/`。Maho 路径相对本仓库。下文给出可以直接验证的取数边界和基线接入条件，尚无这条路径的 GPU 实测。页的请求、调度、发布和退役见[运行时流送](RenderResidency.md)，位定义见[可逆几何簇列](GeometryLossless.md)。

## UE 实际怎样取一个角

| 本机文件与行 | 行为及适用范围 |
|---|---|
| `N/NaniteDataDecode.ush:463–529,587–646` | 物理页号经 GPUPageIndexToGPUOffset 定位。页头给簇数，GetCluster 从页头后按簇号定位一个 uint4，后续列的步长为簇数乘 16 字节。只读与可写页入口共用 UnpackCluster。物理定位、页内索引和簇字段解码分开。 |
| `N/NaniteDataDecode.ush:727–741,860–884`、`Shaders/Private/BitPacking.ush:135–157`、`Shaders/Private/BitStreamReaderImplementation.ush:25–74` | UE 的面存一个起始索引和两个 5 位差。位置按顶点号乘每顶点位置位数，从对齐字和字内低 5 位偏移跨字提取，再结合簇的整数偏移及尺度还原。提取满字要处理 32 位边界。GPAG 使用自己的独立角索引和列描述，不能套用 UE 的移位常量或量化比例。 |
| `N/NaniteAttributeDecode.ush:567–618,640–653,698–716`、`N/NaniteVertexFetch.ush:8–119` | GetRawAttributeDataN 同时服务单顶点和三角形入口。FNaniteLocalVertex 保留局部索引、位置和原始属性。只取位置、取完整顶点、取三角形的三个角都复用相同的基本操作。局部到实例的变换另做，UE 此处有缩放符号假设。 |
| `N/NaniteRasterizer.usf:405–416,442–454,2256–2276`、`N/NaniteVertexFactory.ush:838–864` | 光栅路径检查面号后取角，镜像绕序另行处理。可见性消费先检查空像素标记，解出可见簇与三角号，连同场景身份再次取同一簇。两端不各自维护一套属性解码。 |
| `Source/Runtime/Engine/Private/Rendering/NaniteResources.cpp:3402–3446,3477–3482` | FNaniteVertexFactory 在计算路径无需传统输入声明，通过编译条件和注册的 NaniteVertexFactory.ush 建立共同的材质接口。共享的核心是逻辑身份和取数语义，可先由一次计算写出验证。 |

最接近本轮后续试验的是 `N/NaniteStreamOut.usf:60–151,271–312,351–356,644–689`。输出按请求分配范围，顶点、索引和段的去向可分别检查。AllocateRangesCS 用实际簇数写派发参数。NaniteStreamOutCS 在 GPU 领取任务，超过实际簇数的 lane 退出，余下按 PageIndex 和 ClusterIndex 调用 GetCluster。`Source/Runtime/Renderer/Private/Nanite/NaniteStreamOut.cpp:449–504` 同一份间接缓冲先作为 UAV 写入，随后作为流出 pass 的间接参数。

## Maho 取数契约

以下头文件相对 `Plugins/Rendering/GeometryBuilder/Public/GeometryBuilder/`。离线验证器负责完整认证。GPU 对每个实际解引用的地址和身份另行设限，避免失效票据、损坏任务或跨页读取污染结果。

1. `GeometryPagesTypes.h:1–68` 和 `GeometryPageInstall.h:13–91`。输入为资源身份与代次、资源内簇号、已发布映射及物理槽属主表。资源目录给逻辑页号和页内簇槽号，映射给物理槽号和该槽代次。两个槽号含义不同。页号 0 有效，只有读取 MVRS 时才加一。先验证表索引、资源代次、映射、槽属主、回指页号、槽代次及该快照就绪状态。两种 64 位代次可用两个 uint 精确比较。CPU 的 EvaluateInstall 仅作对照，不能用它产出的可见簇列表代替 GPU 工作。
2. `GeometryPagesFormat.h:29–80,160–206`、`GeometryPagesIndex.h:15–21`。目录的字节步长依次为头 112、段 80、簇 80、组 16、分片 16、节点 4×64。每物理槽 65536 字节，真正有效范围以目录 GpuBytes 为准。小端页头四个 uint 为 0x31475047、页号、簇数、有效字节数。簇数须在 1 至 128，和所属目录一致。每条 16 字节记录给簇号、相对页首字节偏移、跨度、保留零字，核对身份、目录跨度、16 字节对齐及不落入页头或记录表。不得读取上一代占用的尾部。
3. `GeometryClusterCodec.h:12–45,64–94`。簇头四个 uint 为 0x31434c47、顶点数、面数、有效载荷位数。顶点和面分别至多 256 和 128，非零且匹配目录。37 对描述包含最小键与打包字，后者高 8 位是宽度，低 24 位是相对簇首的位偏移。载荷从第 312 字节开始。总跨度为载荷按 4 字节取整，加头和一个保护零字，再按 16 字节取整。检查有效位数不超过当前行数所容纳的满宽总量，再计算跨度。
4. 取列先查列号与对应行数，再查宽度在 0 至 32，整列落入有效位区间。零宽直接返回最小键。其余取位地址为列起点加行号乘宽度。以标量 uint 取所在字和必要的后一字，两个相邻字不保证满足 uvec2 对齐。字内位移为零时不做高字左移，满宽不构造 1 左移 32 的掩码。差值加最小键前检查上溢。浮点键最高位为 1 时异或 0x80000000，否则按位反，先保留原字再按需 uintBitsToFloat。诊断回写原字可保留有符号零与非正规数。
5. 顶点列 0–2 为段、来源顶点、位置号，3–14 为位置、法线、四分量切线、UV0，15–30 为四个辅助槽。面列 31–36 为段、来源面、三个局部角索引和退化位。角索引须小于簇顶点数，顶点段与三角形段一致。叶保留来源身份，父用局部身份。按 `GeometryTypes.h:27–60` 的 StreamMask、SourceFlags 和辅助槽语义解释缺省值，不能由数值是否为零推断通道存在。位置入口和完整入口都复用同一标量解码，保留原始绕序与切线手性。
6. 对目录、页池、任务和输出分别用所绑定 SSBO 的实际字数限制寻址。先查 `offset <= size` 再查 `length <= size - offset`，乘步长前先用除法界定索引。分清字节、字和位。错误必须在读取目标字之前分支退出并报告阶段、任务、页、簇和字段。跨工作组同步放在 pass 边界，同组后续有 barrier 时无效 lane 仍须参与同步。

## 从有界任务到间接派发

`N/NaniteClusterCulling.usf:630–658,906–950` 将原子预留和实际容量分开，CalculateSafeRasterizerArgs 再扣除先前占用和两端重叠。`N/NaniteDataDecode.ush:1062–1106` 区分一线程一项与一组一簇。相应 CPU 录制见 `Source/Runtime/Renderer/Private/Nanite/NaniteCullRaster.cpp:3613,4429–4434,4479–4518`。UE 的具体波操作与线程布局不构成 Maho 设备的先决条件。

- 初次离屏试验可让 GPU 扫描当前预算窗口中的已发布页，生成带身份及快照的簇任务。记录尝试数、成功写入数、输出容量和溢出数。用事先有界的窗口排除原子计数回绕。若预留后可能失败，须保证成功列表无空洞或为每项验证有效位。全页解码证据与当前切面证据分列。
- 单独的计算 pass 从实际可读项数生成间接缓冲，按选择的每组粒度计算 X，Y 和 Z 为 1。零任务也覆盖上一轮的参数。溢出要显式失败或分批继续，不能把截断结果当成完整输出。每组负责一个簇时组内按实际线程数循环取顶点和面，尾部 lane 在访问前判界。
- 间接派发的着色器把任务身份、原始顶点各列和三角形各列写入有界的独立结果区，记录实际写入的行数。不要用 CPU 上传的展开顶点、索引、已算好的取数地址或派发参数作为解码证据。目录、认证后的原始页字节与资源范围可以由主机上传。

## 进入已有离线 ShaderProgram

基线 `37c8a71`。下列是接入顺序，不需要运行时 GLSL 编译器。

1. 共享取数放在实际渲染插件的 `Private/Shaders/K….glsl`，保留一份页访问、一份列解码和基于它们的局部顶点入口。不同计算入口各自定义 main。`cmake/MahoShaderHeader.cmake:310–354` 的 maho_embed_shaders 挂在实际编译目标，不能挂在仅头文件的 GeometryBuilder。按 R22 保持源码首字节为 #version，生成的 .glsl.h 仅在构建目录出现。
2. `cmake/MahoUboLayout.cmake:220–253,815–831` 由 maho_generate_ubo_layout 从 .block 生成声明和 C++ 参数。页池用 std430 buffer，最后一个成员为 uint 运行时数组。固定头的 BlockBytes 不含该数组。pushconstant 使用生成的大小和偏移。参照 `Plugins/WorldFX/PostProcess/Private/Shaders/Blocks/HistogramBuffer.block`。用 `cmake/MahoUboVerify.cmake` 核对编译器布局，遵守 `cmake/MahoLayoutInvariants.cmake:489–533,616–640` 的布局和编译路径限制。
3. `cmake/MahoOfflineShaderPack.py:120–164,206–219,376–392` 在 build_program_list 显式登记计算程序。glsl 读源码，blk 从构建目录取生成的 BlockGlsl，splice_blocks 按顺序替换 `//@MAHO_UBO_BLOCK@`。沿用前缀与主体组合机制，每个需要取数的程序引入同一共享片段。已有示例会直接加版本行，组合带版本行的新片段时须校验各段首行版本一致，合成后仅在首字节保留一份，不能重复追加。
4. 根 `CMakeLists.txt:45–88` 已收集插件 .glsl 与 .block，但生成头依赖列举了具体目标，新目标若生成布局需加入依赖。`cmake/MahoShaderRevision.cmake:367–400` 将片段、布局和组包脚本纳入修订。编辑后重新配置并重建库及使用相同修订的二进制。组包脚本第 79–96、165–197、580–607 行覆盖 Vulkan 1.1 与 1.2，核对程序标识、阶段、平台、空定义集和组合源码的键。
5. `Projects/DefaultGame/App/MahoGamePlayer/Private/Main.cpp:1977–1985` 加载对应 KShaderRevision 的库。设备安装后按 `Plugins/Rendering/ShaderProgram/Public/Shader/IShaderProgramLibrary.h:314–335` 用 FProgramId、计算阶段、空定义集调用 AcquireProgramForDevice，记下键及失败诊断。参见 `Plugins/WorldFX/PostProcess/Private/PostProcessModule.cpp:1230–1257,1919–1932`，由 Render 的 GetOrCreateComputePipeline 获取管线。
6. 相对 `Plugins/Rendering/` 的 `RHI/Public/RHI/IRHI.h:581–613,731–762,887–930` 约定 Set 0 的 SSBO 从绑定 12 连续至 19。录制索引由生成的 Binding 减 KStorageBufferBindingBase 得出。绑定计算管线、缓冲和常量后执行 DispatchIndirect。参数是三个 uint，偏移按 4 字节对齐。`RHI/Private/VulkanCommandList.cpp:789–812` 检查句柄和范围，无法验证 GPU 写入的组数。`IRHI.h:98–157` 尚未提供完整的最大 SSBO 范围和组数，需要约束批次或补齐设备能力。
7. `RHI/Private/VulkanTypes.h:488–527` 和 `Render/Private/RDGBuilder.cpp:154–172,1118–1134` 给出屏障依据。页池上传从 TransferDst 转 ShaderRead，任务写后转读，参数单独从 StorageReadWrite 转 IndirectRead，结果从计算写转 TransferSrc 后复制到 GpuToCpu。参数与着色器仍需读的元数据分离。按[提交与退役](RenderResidency.md)等待真实提交代次，再读回。

## 验收边界

取实际提交的页池、映射及槽属主、任务、间接三字、结果及错误记录。按资源代次、簇号和行号归并核对，独立解析 GPAG 原字并与构建时的叶和父数据逐位比对。检查各项恰好一次，三角形原角序和位置入口与完整入口一致。覆盖单簇、真实三件、分页的大资源、零任务、常量列、满宽跨字、末字保护、旧代次、坏角号、越界任务、结果容量不足和重复使用槽。保留设备、库修订、管线键、实际派发与复制量、验证和对象生命周期证据。这些数据只证明该取数和写出路径，其他 GPU 阶段仍需各自的消费证据。
