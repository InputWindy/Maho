# A0–A2 离线资产与页读取验证

与[渲染管线交付边界](RENDER_PIPELINE.md)配套。基础版本 `37c8a71`。以下测试使用 Studio 原生包的稳定实例 ID。规范化网格与图像为独立可回查的参考数据，尚未进行几何聚簇、LOD 简化、纹理 mip 生成或 GPU 转码。

## 路径与约束

- `IProjectImporter::LoadRenderAssetInputs` 读取清单并验证结构。明确选择实例后只读取实际引用的 GLB 与 PNG。结果按清单顺序输出，带文件摘要、每一段的源标志、逻辑实例与材质槽绑定。失效的全局清单仍会失败，未选物件的二进制存在性不在此次检查范围内。
- `BinaryData` 拥有唯一的 SHA-256、标量 LE 与 LSB 优先位流、Morton 和派生键。原 `Shader/ContentHash.h` 转发到共用实现。二进制身份覆盖实际源、配置、算法版本与平台，使用前要校验命名依赖。
- `FVirtualResourceBuild` 和 `FVirtualResourceReader` 共用 MVRS v1。目录包含生产者标识与私有描述、块、页、依赖、逻辑和存储摘要。独立读取仅访问头、目录和请求范围。逻辑页独立压缩，支持同块多页。超出 64 KiB 的页无需先切成固定 64 KiB 的压缩块。磁盘数据校验针对意外损坏，摘要本身不提供签名认证。
- `IVirtualFileSystem::OpenRangeSource` 固定后端及相对路径，`ReadExact` 校验长度。挂载替换不会重定向已经打开的来源。后端文件仍可变化，页读者要按已打开目录验证摘要。常规读取遇到已存在但读取失败的高优先级版本会返回失败，避免意外使用低优先级副本。
- `BuildDerivedRenderInputs` 产生 RMSH、RIMG 两种源数据。按段和属性流、按图像整行分段，目标每个参考页至多 1 MiB，单行超出时保留整行。每个资源由独立构建键寻址。热命中仍做 A0 读取解码与已缓存内容核验，跳过打包、压缩和发布。缓存用同卷硬链接原子创建，文件系统不支持时失败。损坏的同键产物不会被覆盖。多个资源逐个发布，整个场景的索引发布属于 A7。
- `MahoGamePlayer` 的检查命令独立于正常播放。资产检查只启动基础 CPU 插件，单页读取只启动 VFS。标准输出只有一条 JSON，日志使用标准错误。缺失输入、越界或冲突参数以非零退出。物理源目录和缓存目录须分开。

## 复验命令

从工作树根目录执行。将 `$native` 指向含 `Content` 的原生包根目录，首次冷建选择新的缓存目录。只检查输入时省略 `--derived-cache`。全场联调可用 `--all-instances` 代替显式选择。

```powershell
$player = './build/runtime/bin/Release/MahoGamePlayer.exe'
$native = './Native'
$cache = './Saved/RenderPipeline/inspect-cache'
$ids = 'inst_01954089170534cb07852c42,inst_bab98c1c0f4c10eb71d3ac7b,inst_26440d785c03f9a80b2042e6'
$report = & $player --inspect-render-inputs "--content-dir=$native" "--instance-ids=$ids" "--derived-cache=$cache" | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$report.ok) { throw $report.error }
$r = $report.resources[0]
$page = & $player --inspect-virtual-page "--content-dir=$cache" "--resource=$($r.resource)" "--producer-type=$($r.producerType)" "--producer-version=$($r.producerVersion)" "--build-key=$($r.buildKey)" "--page-id=$($r.example.pageId)" | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or !$page.ok -or $page.sha256 -cne $r.example.sha256) { throw 'page verification failed' }
ctest --preset runtime-release --output-on-failure --no-tests=error -R '^(BinaryData\.|VirtualResource\.|Log\.StartupOptions|Importer\.(RenderAssetInputs|DerivedRenderInputs)|GamePlayer\.RenderAssetCli)'
```

`--inspect-virtual-page` 也可把 `--content-dir` 换成 `--pak`，资源路径相对于挂载根。页 ID 和块 ID 在 JSON 中用十进制字符串，跨进程时避免浮点整数精度损失。

## 原生选集

| 检查 | 独立依据 | 结果 |
| --- | --- | --- |
| 读取范围 | 对清单、3 个 GLB、8 个 PNG 逐个算 SHA-256 | 12 个文件均匹配，清单 1,017,316 B，负载 8,128,325 B |
| 结构与绑定 | 源 GLB 访问器、清单实例与材质引用 | 3 个实例、7 段、7 个材质、42,064 条属性顶点、17,824 个三角形。五段桥墩保留五个槽，双面叶片保留 Masked、阈值 0.5、未绑定顶点染色、金属因子 0 |
| 构建与复用 | 全选冷建、热命中、换序、另一个缓存从叶片扩大选集 | 冷建 11 份，复跑 11 命中。叶片独立生成 3 份，扩大后复用 3 份并新建 8 份，两套缓存的 11 个文件全量 SHA-256 相等 |
| 跨进程读取 | 每个源资源从末页到首页独立启动读取进程 | 43 个几何属性页和 30 个图像行页均通过。独立 PNG 解码核对全部 30 页，按源访问器范围核对 7 段的位置、UV0、索引共 21 页。其余 22 页由目录完整性和机制测试覆盖，未声称有逐页独立参考 |
| 单页读量 | 颜色图第 8 个源行页，文件 8,316,360 B | 头与目录 3,100 B，存储载荷 694,858 B，解码后 1,048,576 B。该口径为应用请求范围，未测文件系统实际设备读取量 |
| 损坏隔离 | 只破坏独立副本第 8 页的一个字节 | 第 8 页返回 `VirtualPageDataRejected` 和非零退出，第 7 页仍与独立源参考相符 |

11 个文件共 15,442,818 B，其中存储载荷 15,423,213 B，解码后 28,521,344 B。这个缓存显式保存 CPU 规范化数据，不用于推导运行时显存占用。4 GiB 以上偏移使用稀疏测试后端，64 KiB 边界另有真实文件测试。未用物理大文件测吞吐或读取峰值内存。

## 运行记录

在独立的 Release 目录只保留播放器、Core、Runtime、基础 CPU 插件与 VFS。目录中没有 RHI、Render、ECS、GameWorld 或着色器库。依次运行输入检查、写入新目录、复用同一目录。记录单次进程耗时和每 10 ms 取样的进程峰值工作集。系统文件缓存未清空，存在并行编译，数据不作性能承诺。

| 模式 | 进程耗时 | 读取与解码 | 派生构建或核验 | 观察到的峰值工作集 |
| --- | ---: | ---: | ---: | ---: |
| 仅输入 | 272 ms | 104 ms | 无 | 51,683,328 B |
| 空目录首次构建 | 956 ms | 108 ms | 787 ms | 60,071,936 B |
| 已有 11 份完整资源 | 445 ms | 106 ms | 280 ms | 60,149,760 B |

Release 全量 CTest 116 项通过，0 跳过，耗时 61.09 s。另在 Debug 运行本轮 11 项机制测试，全部通过。Release 默认 48 个立方体在 640×360 运行 30 帧，设备为 RTX 5070，Vulkan 验证已启用，错误与警告均为 0，退出仍存活资源与回收泄漏均为 0。此处 GPU 记录仅覆盖现有播放路径。原生选集本轮使用 CPU 入口单独验收，尚未执行新渲染链路的 GPU 验收。

三套 Runtime 构建的原生选集分别写到新缓存目录。逐个比较 Debug、Release、Shipping、独立 CPU 目录和从叶片扩大选集的缓存，11 份资源在五组目录下的路径和全文件 SHA-256 完全相同。三套配置中 VFS、Log、Asset、StandardAssets、ProjectImporter、ShaderProgram 共 18 份 DLL 的依赖表未出现跨插件导入。
