# 从可见性记录重建材质输入

只读核对 UE 5.6 源码与着色器。UE 的 S 指 `Engine/Shaders/Private/`，N 指其下 `Nanite/`，R 指 `Engine/Source/Runtime/Renderer/Private/Nanite/`。Maho 插件路径相对 `Plugins/Rendering/`，P 指 `Projects/DefaultGame/Plugins/ProjectImporter/Public/ProjectImporter/`。行号对应基线 `37c8a71`。本文追踪普通三角形从[软硬光栅](RenderVisibilityRaster.md)获胜到材质函数入口的过程，未验收 Maho 像素重建或材质求值。UE 的置换、体素、替身、特殊变形路径各有额外数据约束，不应对普通 GPAG 面套用。

## 由哪张面、哪个实例、哪套绑定产生这个像素

| UE 位置 | 读取与输出 |
| --- | --- |
| N/NaniteVertexFactory.ush:989–1011，N/NaniteDataDecode.ush:813–847 | `GetMaterialPixelParameters` 校验视图矩形后按像素坐标读取 VisBuffer64。四元组中越界的线程取空记录。普通记录高字为深度位，低字的低七位是原簇内面号，其余位减一得到可见簇下标。背景对应无效下标。 |
| N/NaniteVertexFactory.ush:64–82、834–863 | 恢复获胜的设备深度，跳过无效下标。取可见簇、GPU Scene 实例和图元、当前视图中的实例动态数据，再按页和簇定位几何，解码原面三个局部顶点下标。 |
| N/NaniteVertexFactory.ush:304–332、390–445、484–540、912–960 | 按与光栅一致的可见簇标记和实例视图数据选择顶点处理，重取三个变换后顶点。普通三角形按像素中心和三角齐次坐标求透视重心及解析导数。全屏派发网格自身的重心没有源面含义。 |
| N/NaniteVertexFactory.ush:607–643、645–699 | 由原面三个 `xyw` 的混合积判定朝向，重建属性和切线空间。输出颜色、定制 UV、相机相对位置及导数。当前透视权重还用于上一帧对应顶点位置，再乘上一帧实例与视图变换。 |
| S/BasePassPixelShader.usf:847、874–891、2378–2381 | 顶点工厂给出像素参数后才进入材质函数。UE 部分 VT 反馈的初始化、追加和最终写入跨越了这一边界。Maho 的遮罩在可见性竞争前就需要写入有效的反馈。 |

获胜记录只在其所属的视图、[GPU Scene](RenderGpuScene.md)、可见簇列表、几何及纹理快照内可解码。主遍和[遮挡复测](RenderViewCulling.md)结束前不能覆盖仍被像素引用的工作下标。若用稳定次序重排以解决等深冲突，应保留反查关系。重取过程不能选择当前最新的 LOD、再做一次深度淘汰或用更新后的纹理重裁旧遮罩。缺失映射、越界原面、代次冲突和背景要有不同结果。前者需要暴露错误并阻止错误历史继续传播。

### 光栅分箱后还需按获胜像素组织工作

- N/NaniteAttributeDecode.ush:212、333–387、453–477 由簇内面解析相对材质、材质槽及独立的光栅箱和着色箱。N/NaniteDepthExport.usf:83–124、139–148、216 从获胜记录取深度，在还要合并其他场景深度的路径使用反向 Z 比较，按实际图元、通道和面取 `GetMaterialShadingBin`。N/NaniteExportGBuffer.usf:109–142 同样为未覆盖像素写入明确的无效标记。
- N/NaniteShadeBinning.usf:312–337、368–372、418–459、562–583、651–656 按 2×2 读取，判定视图内有效像素，按箱计数和散写。无硬件导数需求时可单独提交像素。有此需求时保留四元组和有效掩码。765–830 按箱预留连续范围，像素每项占一个字，四元组每项占两个字，后者按四个线程计算间接派发量，包含辅助线程。
- R/NaniteShading.cpp:1408–1451、1491、1594–1637、770 把计数、预留、散写与间接计算调度连接起来。光栅箱可共用遮罩或绕序状态，最终着色入口还需识别各自的材质与绑定。不能用箱号恢复材料槽。

对 Maho 可将紧凑的像素工作列表与共享设备函数作为材质入口。消费方实际派发，按需重建所需属性。完整逐像素结构可供离屏诊断导出，生产端无需为每个背景像素保留全量属性。每个非空像素恰有一个有效消费者，辅助线程不写结果、不计覆盖、不重复反馈。按视图裁剪奇数尺寸的尾块。空箱重置参数，范围、偏移和计数溢出须有可观测的失败。仅回读像素号不能证明入口已取到数据。

## 同一三角形上的透视权重和梯度

S/Barycentrics.ush:11–26、28–69 的 `FBarycentrics` 同时保存三权重及每屏幕像素的两个偏导。取三个齐次点，循环排列下标 `(i,j,k) = (0,1,2), (1,2,0), (2,0,1)`，令 `q` 为像素中心的归一化设备坐标。下式将该函数的分子、分母和商法则拆开，`a` 取 x 或 y。

```text
r_i = 1 / w_i
p_i = clip_i.xy * r_i
Cx_i = p_k.y - p_j.y
Cy_i = p_j.x - p_k.x
G_i = (Cx_i * (q.x - p_j.x) + Cy_i * (q.y - p_j.y)) * r_i
H = sum_i G_i
b_i = G_i / H

Ga_i = Ca_i * r_i
Ha = sum_i Ga_i
db_i / dpixel_a = (Ga_i * H - G_i * Ha) / (H * H) * dq_a / dpixel_a
```

UE 在 N/NaniteVertexFactory.ush:923 和 S/Barycentrics.ush:66–67 将屏幕 y 反向，导数倍率为 `(2/width, -2/height)`。Maho 在 `Plugins/Foundation/Math/Public/Math/IMath.h:465–547` 的投影里已经翻 y。对正高 Vulkan 视口，`q = 2 * (pixel + 0.5 - origin) / size - 1`，两轴导数倍率均为正。这里 pixel 是整像素索引，已有半像素中心的片元坐标不再加半。视口原点、抖动和变换必须与实际覆盖一致。

跨近面时，原三角形可能有 `w = 0` 的角。对上式的 G、Ga 同乘 `w0*w1*w2` 并展开，可得等价形式。令 `c_i = (clip_i.x, clip_i.y, w_i)`，用三行计算行列式。

```text
G*_i  = -det(c_j, c_k, (q.x, q.y, 1))
Gx*_i = -det(c_j, c_k, (1, 0, 0))
Gy*_i = -det(c_j, c_k, (0, 1, 0))
```

公共因子在权重和导数中约去，仍以新分子的总和作分母。在总和非零、可表示的域上，这一展开也给出原角 w 趋零的连续延拓。这是由 UE 常规公式推导的齐次形式。若改用裁剪后的子面，则交点携带到原三角形的源角系数，最终权重及两个导数均须还原到原角顺序。计算前检查有限性、退化和数值范围，记录不可恢复的异常。不要把小分母改成常数，或截断负权重来掩盖覆盖舍入误差。

- 对普通线性属性，`A = Σ b_i A_i`，`dA = db_1 (A_1 - A_0) + db_2 (A_2 - A_0)`。差值形式消去共同原点。相邻像素可能是背景、另一个实例或 UV 缝另一侧，不能从相邻获胜属性相减。对归一化向量 `n = v / |v|`，需要归一化后的梯度时按 `dn = (dv - n * dot(n,dv)) / |v|` 传播，并处理零向量。
- `z / w` 在屏幕上是仿射量。用透视权重核对重建深度时，应对 `Σ b_i clip_i` 的 z 和 w 再相除。禁止对三个角已透除的深度再次使用透视权重。保留原始获胜深度位，重建深度只供误差核对。
- 各通道如有换角，先恢复 GPAG 原角和对应属性。正反面由相同的绕序、实例镜像及视图约定确定。硬件裁剪与离散边沿舍入下，朝向应与实际光栅一致。弯曲顶点法线无法判定真实背面。双面符号、镜像符号和 UV 切线手性各自保留。

## Maho 共用顶点工厂的输入边界

1. [几何取数](../RENDER_GEOMETRY_GPU.md)的 `GeometryGpu/Private/Shaders/KGeometryFetchGlsl.glsl:37–106,111–184` 已有资源、映射、槽与簇检查以及 `geoSection`、`geoPosition`、`geoVertex`、`geoTriangle`、`geoTrianglePositions`。按任务只解位置、遮罩所需属性或完整表面，三者共享同一定位与列解码。禁止为了表面重建额外常驻展开全部簇。
2. `GeometryBuilder/Public/GeometryBuilder/GeometryClusterCodec.h:66–93,178–195` 的顶点 31 字依次为段号、源顶点号、位置等价号、位置三分量、法线三分量、切线四分量、UV0 两分量及四组四分量辅助流。面 6 字为段号、源面号、三个簇内局部顶点号和退化位。位置等价号不能代替属性顶点。叶簇保存原段源编号，简化父簇的对应编号仅在该簇内有效，必须同时携带资源和稳定簇号。
3. 同目录 `GeometryPagesFormat.h:35–53`、`GeometryFormat.h:44–53`、`GeometryTypes.h:27–60,85–95` 定义每段 20 字。相对 +2 是原材质槽，+3 的来源位包含原始法线、切线、UV0、索引、显式材质槽及已因镜像处理的绕序。+6 的流掩码包含构建生成的法线、切线和 UV0。+7 起每个辅助槽三字为分量数、插值类型、变换类型。已处理的源绕序不能在实例变换时再应用一次。
4. P/RenderSceneIndexValidation.h:88–150、218–222、278–289 校验所有共享材质槽段的共同可用分量数，按实例和原槽号对应有序绑定与 GUID。P/ProjectImporterTypes.h:427–442 中 `VertexTintSlot = 255` 表示无顶点染色，携带颜色流不代表要乘入底色。显式 `TangentSlot = 255` 选择导数推导，省略声明而保留默认零槽并不承诺其存在。显式绑定、基础流已生成、未提供和推导来源必须可区分。
5. `Render/Public/Render/VertexFactory.h:174–215` 和 `Plugins/Foundation/StandardAssets/Public/StandardAssets/StandardAssets.h:119–145` 的插值枚举首先规定几何简化时的行为，变换枚举规定实例空间处理。材质入口须保留这两类元数据及有效分量，明确像素插值契约。线性数据可用上述透视插值。方向归一化，切线符号和离散标识不能混成小数。若像素采用主导角，需定义等权时的原角顺序，并核对与硬件路径一致。离散枚举本身没有定义片元阶段的主导角或固定角选择。

N/NaniteAttributeDecode.ush:648–721、742–786、793–837 解码显式切线及符号，插值并归一化法线，按 `cross(Z, X) * sign` 给出副切线。无显式切线时使用位置和 UV0 两组角差、法线与叉积求切向和手性，UV 无法提供方向时还有基于法线的正交基分支。UE 此处及 N/NaniteVertexFactory.ush:675–684 使用去轴缩放矩阵。Maho 应遵守自身的实例契约，非均匀缩放下用逆转置处理法线，用线性部分处理切线，再相对法线正交化，并将手性乘以变换行列式的符号。先服从显式材质声明，使用已有构建结果时保留来源。对缺少 UV、切线退化、奇异变换分别规定拒绝或可用的推导条件，不能把任意正交基标成真实的 UV 切线。

当前与上一显示的齐次位置要追溯同一局部表面点。使用上次成功入队的实例和视图历史及其原点，当前点的透视权重用于两次求值。世界切换、实例复用、首次出现、跳变和无有效对应时传递历史无效位，避免将无效上一位置当作真实运动。

## 采样、反馈与交付边界

S/VirtualTextureCommon.ush:132–152、259–286、520–536 先在连续 UV 域求导并按纹理尺度估算足迹，再做寻址。781–852 按实际映射级缩放物理页坐标与导数，使用显式梯度采样并按级间小数混合。Maho 的 [TEX8](VirtualTextureGpu.md) 用独立的实际尺寸和手动过滤，复用其设备入口即可。

- P/RenderSceneIndexTexture.h:29–50 区分颜色、法线和数据。将材质的实际引用解析到资源号、代次、层、快照和寻址配置。UV 有缩放或其他坐标变换时，相应变换也须作用于导数，平移不改变导数。把未折回的 UV 和每像素二维偏导送到 `TextureGpu/Private/Shaders/KTextureSampleGlsl.glsl:127–182` 的 `vtSample`。59–114 逐级按实际大小查页，核验属主后在命中级重算位置与双线性权重。sRGB 的 RGB 分量在过滤前解码，Alpha 保持线性。
- `TextureGpu/Public/TextureGpu/ITextureGpu.h:60–94` 的 `FTexturePasses` 在发布与压实之间接收同图的表、池和反馈。光栅遮罩与获胜像素消费共用快照、梯度与绑定。遮罩先于竞争，按取样 Alpha 乘底色 Alpha 与材质门限比较。遮罩失败仍能请求页。后续表面采样必须遵守返回状态。反馈压实要等所有真实消费者完成，页面与绑定退役见[提交约束](RenderSubmission.md)。
- 最小材质前入口需可追溯视图、像素、原深度、朝向、实例及修订、几何和原面、段与绑定、材质参数及纹理引用。可按需提供位置与历史、法线、切线空间、UV 和梯度、辅助槽及元数据。以设备端消费者读取并写出可独立复核的结果。此边界尚未执行材质模型。光源列表、阴影与间接光各自提供实际生产和消费证据。

## 独立验收

- 对每个有效工作检查像素唯一性、有效掩码、箱范围和派发量，逆查实际获胜记录。按 A7 已验证部署独立解码 GPAG 的段、原角和实例绑定，逐字段比对设备 SSBO。空背景、远端零深度、同深冲突及主后遍重叠要分列。先三实例再密集单件，覆盖同几何不同绑定、多段、共享槽、父簇与叶簇、无原始切线和未绑定顶点染色。
- 用双精度反投影像素射线与原三角平面求交，可参考 S/Barycentrics.ush:72–86 的 Möller–Trumbore 形式。用该平面上的对称小步长差分并减半步长检查导数收敛，即使邻点跨出三角也延拓同一平面。独立核对三权重和为一、每组导数和为零、位置投影、UV、法线长度、切线正交性和手性。对极端 w、裁剪、镜像、非均匀缩放、退化 UV、接缝、子视口、历史中断及相机运动分别报告误差。
- 将实际像素的连续 UV 和导数交给独立 TEX8 参考，核对所求级、命中级、物理纹素、过滤及反馈。覆盖跨页、跨级、负坐标、奇数尺寸、仅尾回退和真实页到达。遮罩前后的门限、透出的后层身份与最终绑定分别核验。比较软件、硬件、混合路径的像素及输入差异。
- 在绑定变化、页槽同号复用、提交拒绝和多帧在途时检查旧快照完整性、错误统计与最终释放。记录生产派发和诊断导出的独立开销、常规上传与读回量、阻塞次数、验证和活句柄。48 立方体基准、取数探针和纹理样点单独通过均不足以证明获胜像素已进入此路径。

## Maho 生产路径（Compact → Geometry → Shade）与诊断路径

Maho 的 Surface 生产路径按上述 UE 分类思想实现，但保留自身的 8-binding RHI 约束：每次 dispatch 最多绑定 8 个 storage buffer（binding 12..19）。Inspect 路径继续使用完整的 128-word witness、FNV signature、全量 `srVerify` 和 `Surface.Samples`；生产路径（`Inspect == false`）不再分配或读取 `Surface.Scratch`。

生产路径每帧只有 4 个计算/传输 pass（外加读回捕获）：

| pass | 绑定数 | 作用 |
| --- | ---: | --- |
| `Surface.Reset` | 0 | FillBuffer 清零 128B report、16B 间接参数和 64B 紧凑记录头（一个字是原子计数，其余为对齐保留）。 |
| `Surface.Compact` | 6/7 | 全屏读取 winner；有覆盖像素原子分配紧凑索引并写入记录头像素号，背景像素直接写 `Surface.Pixels` / `Surface.Differentials` 的零哨兵。组内用 shared 聚合计数和间接参数，消除 80% 背景的几何/纹理 dispatch。 |
| `Surface.Geometry` | 7/8 | 按间接参数只对覆盖像素解码 winner、task、cluster、face、section、raster、三顶点与解析梯度；写 16-word 紧凑生产记录（64 B/覆盖像素，恰好一个 GPU cache line，而不是 512 B）。顶点只按需解码实际消费的列：位置 3..5、法线 6..8、UV0 13..14，以及仅在可用法线和非 MISSING/DERIVATIVES 时才读的切线 4 列；Aux0..Aux3 的 16 列与 4 次 `vfAux`、`vfTransform` 的 world/previous、31 列 `VfVertex` 见证都不在生产线构造。 |
| `Surface.Shade` | 5/7 | 按同一间接参数只消费紧凑记录，采样存在的纹理角色（role mask）并写最终 8-word `Surface.Pixels`；不读 128-word 行、不做 FNV、不做全量 `srVerify`。发布校验在每个 workgroup 的 lane 0 做一次（shared 广播），逐像素路径不再重读 depth header 或 `srWinner(pixel)`。 |

紧凑记录布局：固定头 64 B（16 words，`KSurfaceRecordHeaderWords = 16`，`srHeader[0]` 是覆盖计数兼 Compact 的原子分配计数器），随后每条 record 64 B（16 words，`KSurfaceRecordWords = 16`，`uvec4` 四次向量读写）：Header = pixel、flags、material address、role mask 低 8 位 | (status << 16)；Position = 相机相对位置 xyz、normal.x；NormalUv = normal.yz、uv.xy；UvDerivatives = uvDx.xy、uvDy.xy。固定头本身占一个 64 B cache line，因此每条 record 都精确对齐并恰好占一个 cache line。

为什么生产路径仍是两个 Indirect dispatch：Geometry 必须同时绑定 scene table、geometry directory/table/pool、vertex tasks、depth source、record 与（阴影时）differentials，共 8 个；Shade 必须同时绑定 scene table、record、report、pixels、texture table、feedback 与 depth source，共 7 个。8-binding 约束下两者不能合并；合并会迫使 128-word 通用记录或纹理/几何描述符混绑，二者都已由侦察与蒸馏排除。Geometry 与 Shade 使用同一个动态间接参数（x/y 按 65535 组上限拆分，支持超过 65536 个 64-thread group 的分辨率），不再出现 `KSurfaceBatchPixels` 的串行切片。

- 未覆盖像素：Compact 在当帧直接写 8-word 零像素与 8-word 零差分，保持最终 ABI 与原实现一致；无需额外全屏清零。
- `Surface.Pixels` 的 word 7：Inspect 保留原 128-word witness FNV signature；生产路径写 0，因为现有 Direct/Indirect/Shadow 消费者都不读取该 word。这是生产与 Inspect 唯一有意不同的字，测试按 consumer 语义比较前 7 个 word 与差分缓冲。
- 诊断扩展：`Initialize(..., AllowOutputCapture)` 与 `Record(..., CaptureOutputs)` 允许测试在不启用 128-word witness 的情况下读回生产 `Surface.Pixels` / `Surface.Differentials`；生产管线不启用该选项，常规生产帧仍只读回 128 B report。
- 纹理角色：Geometry 从材质记录读取 8 个存在位生成 role mask；Shade 用 `findLSB` 只遍历实际存在的角色，未声明角色不会产生 4-word 纹理引用读取或采样。
