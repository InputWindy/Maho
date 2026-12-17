# A7 场景修订与离屏几何读取

[渲染管线交付边界](RENDER_PIPELINE.md)中的 A7 把一次源选集转换为可独立打开的修订。依据见 [UE 5.6 场景索引](ue_distill/RenderSceneIndex.md)、[GPU 几何取数](ue_distill/GeometryGpuFetch.md)、[流送](ue_distill/RenderResidency.md)。[几何页](RENDER_GEOMETRY_PAGES.md)和[纹理](RENDER_DERIVATION.md)仍由各自的生产者定义。

## 从原生包到一个可搬运的目录

使用[输入验证](RENDER_ASSET_VALIDATION.md)的 `$player`、`$native` 和 `$ids`。源目录、离线缓存和交付目录各自独立。用新的缓存和交付目录复现冷建。之后只需带走交付目录，并记录 `sceneRevision`。命令将结构化结果写入标准输出，日志走标准错误。

```powershell
$cache = './Saved/RenderPipeline/cook'
$root = './Saved/RenderPipeline/deployed'
$pub = & $player --publish-render-scene "--content-dir=$native" "--instance-ids=$ids" "--derived-cache=$cache" "--scene-dir=$root" | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$pub.ok) { throw $pub.error }
$rev = $pub.sceneRevision
$open = & $player --inspect-render-scene "--scene-dir=$root" "--scene-revision=$rev" | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$open.ok) { throw $open.error }
$open.scene.instances
$open.scene.environment.benchmarkCameras
$open.resources | Select-Object resource, directoryHash, pageCount, ranges, pinned
```

- 项目层在 A0 的一次清单读取中取出环境和所选实例。保留相机次序、光源次序、单位与作者标志，索引保存世界给定的边界。按稳定 ID 排列实例、网格、材质和纹理。实例的 `entityId` 单独保存，`instanceId` 继续决定稳定 GUID。保留网格段序、实例的材质槽序，以及按段首次使用的绑定序。未用槽保留作者给出的字符串，只有实际引用进入资源闭包。段号、材质槽号和稳定材质 ID 分开。节段的源变换已经进入网格空间，实例变换只应用一次。
- `ProjectImporter/RenderSceneIndexFields.h` 定义 MSI1 v1 二进制字段顺序，同时用于诊断 JSON。小端 u32 标记和版本之后是场景记录。字符串按 UTF-8 字节数、动态数组按元素数写 u32 长度。固定数组没有长度字。浮点为有限 binary32，布尔和枚举用 u32，GUID 依次为高低两个 u64，摘要沿用 MVRS 的四个 u64。文件中没有源路径、构建批次下标、设备句柄或驻留状态。改字段顺序、宽度或含义须先决定版本兼容性。
- 资源表按生产者类型、版本和完整构建键去重，附带目录 SHA-256。每个网格引用一个 GPAG。每个材质的每条已用纹理角色都指向具体的 TEX8 变体。加载时核对段布局、辅助槽要求、实际图像来源摘要、颜色与遮罩解释、采样设置和资源闭包。材质标量、实例变换或视图变化通常只改变场景字节。改变覆盖阈值还会影响相应的派生纹理。
- `PublishRenderScene` 将资源从离线缓存独立复制，校验暂存文件及竞胜文件。核对部署位置的全部目录后，才以同卷硬链接创建 `scenes/<SHA-256>.mrsi`。修订即完整索引字节的 SHA-256。失败可以留下可复用资源。相同路径只能接受相同修订，发布者不能覆盖已有内容。目录由应用所有，发布期间不得被并发改名或替换。该协议提供原子可见性，断电持久性、签名认证与旧修订垃圾回收另行处理。
- `OpenRenderScene` 经 VFS 读取指定索引并核验摘要，逐一读取 MVRS 文件头和目录。校验后才按范围装入全部几何根、常驻纹理的各级和 VT 的完整常驻尾，纹理按从粗到细顺序读取。只有全部成功才交出 `FLoadedRenderScene`。调用者可以保留原活动修订。读者持有后端，后续读取细页仍需逐页校验。应先结束在途读取并释放场景，再卸载 VFS。已装入的字节仍属于主机，尚需设备安装和提交回执。
- `resources[].ranges` 记录发给范围来源的请求，`readBytes` 还包括索引。它们无法反映文件系统预读或磁盘物理流量。`pinnedBytes` 为解开存储压缩后的实际页字节，未计目录结构、槽尾空隙或设备分配。

## 单独检查 GPU 角属性

```powershell
$g = $open.scene.meshes[0].resource
$r = $open.resources | Where-Object buildKey -eq $g.buildKey
$dump = Join-Path './Saved/RenderPipeline' ([guid]::NewGuid().ToString() + '.bin')
$gpu = & $player --inspect-geometry-gpu "--content-dir=$root" "--resource=$($r.resource)" "--build-key=$($r.buildKey)" "--directory-hash=$($r.directoryHash)" "--gpu-dump=$dump" | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$gpu.ok) { throw $gpu.error }
$gpu.dispatches
```

这项诊断遍历一份 GPAG 的所有层。主机按有界窗口上传元数据、页映射、槽属主和原始 GPG1 页，槽顺序反向排列以检查间接寻址。GPU 扫描页内记录，原子分配任务。另一个计算通道从实际写入数量产生三个间接参数。消费通道用 `DispatchIndirect` 每组处理一个簇，核对修订对应的资源代次、映射快照、槽属主及代次，按列取出顶点和三角形，并按角索引再次读取位置。目录、映射、页池、任务、参数与结果均从设备复制回读。诊断宿主等待自己的提交完成后才核对字节。常规帧不会运行这个等待路径。

[设备接口](RENDER_GEOMETRY_GPU.md)中的 `GeometryGpu/IGeometryGpu.h` 定义表头、资源、物理槽属主和页映射的布局，`KGeometryFetchGlsl.glsl` 是共享寻址和取数入口。诊断导出文件 v1 为连续的小端 u32 记录，按 GPU 预留顺序写出。每簇先写簇号、逻辑页号、页内簇号、物理槽号、顶点数、面数、实际顶点写入数、实际面写入数。随后按行写顶点每行 31 字、面每行 6 字，列定义见[可逆列](ue_distill/GeometryLossless.md)。核对时按资源与簇号归并，原始浮点位参与比较。任务顺序可以变化。仅诊断的流出缓冲按最坏簇大小预留，不能用其峰值估算正常渲染占用。

## 第五轮独立验收

三件样本的部署修订为 `f5c5acfc43ac2276f2e3f8e3d29c898c547dc589b4b7503ba91c3d2d9d58279b`。高密度单件使用 `inst_7f878bf46c5c51145f5076a2`，修订为 `f80a8fd15241e7debe70fd47c9e7931e3fb9de5725b1837863012c11679210b8`。单独启动只有播放器、MahoCore、MahoRuntime 和 VFS 的进程，从交付目录打开。对照 A6 实际文件和独立 MVRS 解析结果，逐个检查请求范围、根页号、解压长度与摘要。对照原始清单、A0 和生产者关联检查 90 台相机、方向光及单位、天光、实例与实体 ID、GUID、段、材质和纹理角色。按字段重新编码的索引与实际文件逐字节相同。

| 选集 | 交付文件总字节 | 索引字节 | 必需页 / 总页 | 范围次数 | 启动读取含索引 | 必需页解开后 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 三件 | 26,299,214 | 12,213 | 74 / 655 | 97 | 895,411 | 2,316,392 |
| 高密度单件 | 64,592,965 | 6,638 | 10 / 1,232 | 15 | 1,888,247 | 209,188 |

- 三件的 3 个 GPAG 读 10 根页，6 个常驻 TEX8 读 48 页，2 个 VT 读 16 尾页。其余 581 页未读。三件和高密度单件各另启 5 个进程，内部打开耗时中位 50.75、18.18 ms，进程总耗时中位 88.1、48.7 ms，观测峰值工作集中位 11,460,608、12,980,224 字节。每 4 ms 取样。三件冷建与反序热建单次进程总耗时 6.75、3.07 秒，观测峰值 91,541,504、61,181,952 字节。存在并发编译及测试，未清系统缓存。热建仍核对全部输入和输出。
- 反序选择和反序存放网格、纹理、材质与实例均得相同修订。分别改变两个槽的材质顺序、带镜像的非均匀变换与投射阴影开关、金属系数、窄视场与近远裁剪面、光强、天光，以及新增网格别名与实例，均只产生新的场景索引，17 份构建物均命中。改裁剪阈值只重建 1 份颜色纹理。让 ORM 图另供法线角色使用，只增加 1 份独立纹理。先发布叶片再扩展选集，命中 5 份、新建 12 份。旧修订仍可打开。双进程竞争同一目标，各发布 10 和 1 份资源，入口仅一个胜者。
- 错误范围、缺失修订、索引损坏、同键异目录、混换文件、坏常驻页、源与输出嵌套、缓存与发布重叠、越界修订参数均被拒绝或在请求时定位。部署遇到损坏的同名资源时保留该文件，不发布新入口。损坏几何和 VT 细页时仍能打开，另行请求该页失败。带有效新 SHA 的损坏索引另测 11 种编码或摘要错误与 17 种语义错误，均被拒绝。Windows 目录联接重定向仅检查了源码，未单独构造实测。
- RTX 5070 开启 Vulkan 验证，四份 GPAG 的 1,303 页经 23 次间接派发，20 次属于密集单件。逐簇核对页号、页内序号、逆序物理槽、写入数和 57,573,442 个原始 u32。全部 16,863 簇、1,459,162 顶点、2,056,570 面逐位一致，另行按三角形取角核对 6,169,710 个位置。独立解码按 37 列的最低位优先字节窗口抽取值，并用 A6 的逐簇摘要交叉验证。设备上传合计 116,056,392 字节，诊断回读 781,944,284 字节。零阻塞上传计数、零溢出、零验证错误及警告、退出存活与代清均为零。重新封装为原始页的叶片仍通过，重算容器摘要后的坏簇偏移及坏保护字均由 GPU 拒绝，树自环由目录解码拒绝。
- 三个 Runtime 预设实际重编，零告警。17 个缓存文件、12 个交付文件、离线着色器库分别逐文件相同。独立检查 24 份二进制依赖，无跨插件链接。Release 全量 154 项、Debug 和 Release 定向各 49 项通过，零跳过。另用 Debug 和 Shipping 真机复验叶片取数。Release 默认 48 立方体 640×360、30 帧，Vulkan 验证开启，错误、警告、退出存活与代清均为零。

本轮范围是原生静态实例选集和离屏几何全页诊断。外部材质文件明确拒绝，未装配骨骼实例与贴花。全岛未运行。按视图产生页请求、异步安装与退役、实际 VT 采样、GPU Scene、跨通道顶点工厂、剔除、软硬光栅、遮罩、可见性和着色入口仍需联调。光照、阴影和间接光在新路径均未验证消费。后续依据见[提交与同步](ue_distill/RenderSubmission.md)和[组依赖与切面](ue_distill/GeometryGpuInstall.md)。
