# Maho × Unreal Engine 5.6 全模块算法对标自查报告

> **文档性质**：只读源码级对标审计（静态判定，未运行引擎，不含实测帧时间）
> **审计对象**：Maho 当前最新源码（含 Wave 0–4 / Stage 4 合并之后的状态）对标本机 UE 5.6 源码树（`Engine/Source`、`Engine/Plugins`、`Engine/Shaders`）
> **证据来源**：4 组独立侦察员分领域实读提取，所有结论均绑定 `文件:行号`
> **脱敏规则**：全文不含盘符绝对路径、用户名、主机名与内部仓库标识；Maho 侧统一写作 `Plugins/...` / `Projects/...` / `Engine/...`，UE 侧统一写作 `Engine/Source/...` / `Engine/Plugins/...` / `Engine/Shaders/...`
> **命名约定**：本报告提出的新类型/枚举一律以 `Type` 结尾

---

## 阅读索引

| 章节 | 内容 | 读者 |
|---|---|---|
| 第 1 章 | 92 个模块的红黑榜与代差计数矩阵（一页总览） | 决策者 / 制作人 |
| 第 2 章 | 10 项"算法天花板差距"的深度剖析与低成本跃迁路径 | 架构师 / 主程 |
| 第 3 章 | 四大领域逐模块证据账本（精确 `文件:行号`） | 主程 / 审核 |
| 第 4 章 | 85 项 UE 5.6 可复用算法移植清单（三级分类） | 执行工程师 |
| 第 5 章 | Maho 的结构性反向优势（哪些绝不能学 UE） | 架构师 / 技术负责人 |
| 第 6 章 | 分波次追赶路线图（ROI × 底座复用度排序） | 项目管理 / 架构师 |

**评级口径（全报告统一）**

| 评级 | 定义 |
|---|---|
| **代差 2 代+** | Maho 缺少**机制级**能力（算法与数据结构整体缺失），不是参数差异；补齐需要新增子系统或改造数据模型 |
| **明显落后** | 双方都有该机制，但 Maho 的实现维度显著更少（策略数、通道数、分层数、并发度），画面/玩法上限被压住 |
| **局部落后** | 骨架同代、关键环节缺一到两块（去噪、缓存、压缩、策略变体），改造成本可控 |
| **基本对齐** | 算法同源同阶，差异只在参数、分辨率或工程完整度，不影响观感与玩法 |
| **架构反超** | Maho 在确定性、可测性、所有权模型等轴线上优于 UE，属于必须固化的资产 |

**优先级口径**

| 级别 | 定义 |
|---|---|
| **P0** | 阻断"可玩/可用"或造成"一眼假"，或属于后期极难 retrofit 的数据模型缺陷 |
| **P1** | 决定体验上限与内容产能，有明确复用路径 |
| **P2** | 打磨与规模化，可在核心闭环之后补 |
| **P3** | 对齐即可，或明确判定"不应学 UE" |

---

# 执行摘要

**一句话结论：Maho 不是"渲染器落后两代"，而是"底座已到工业级、装配线断了四处、数据模型有两处不可逆欠账"。**

本次共审计 **92 个模块**，判定 **代差 2 代+ 37 项、明显落后 27 项、局部落后 19 项、基本对齐 8 项、架构反超 1 项**；其中 **P0 17 项、P1 41 项、P2 24 项、P3 10 项**。汇总 **85 项 UE 5.6 可复用算法**（direct-port 23、adapt-interface 39、reference-only 22、already-ported 1）。

**七条冷酷结论：**

1. **阴影是整个引擎最刺眼的一处。** 方向光是 2010 年代的 4 级 PSSM + 固定半径 9-tap PCF；**局域光完全不投影**——点光/聚光灯穿墙，这是当前画面"一眼假"的第一来源（M01、M02）。UE 的 VSM 是 17 级 clipmap + 16k² 虚拟页表 + receiver mask + SMRT 软阴影 + 静态页缓存，这五项机制 Maho 一项都没有。
2. **GI 与反射是"零件齐全、装配缺失"的典型。** SurfaceCache 已经移植了 UE 的卡片长宽比偏置、OBB 变换、SqrtAlbedo 捕获、1-bounce 半球 gather、L2 天光 SH + CosThetaAO 锥；VoxelSDF 已有 4–6 级 clipmap 与 mesh SDF mip 链。**但默认游戏从未调用 `GetSurfaceCache()` / `GetVoxelSDF()`**，主视图间接光仍是三色半球常量（M10、M11）。
3. **抗锯齿停在纯空间 FXAA 3.11**，无 jitter、无速度缓冲、无历史、无重投影。这意味着**细几何持续爬行、高光逐帧闪烁、且没有任何升采样省性能的路径**（M12）。这是唯一一个"所有画面的所有像素"都受益的模块，因此是 P0。
4. **四类"写完了没接线"是最高性价比的修复**：已建好的 Clustered Light Grid 每帧在跑但着色端明确不绑定（M05）；NanoMesh v3 页面载荷离线压缩完整但运行时仍按 v2 裸索引读盘（M20）；SurfaceCache 未接视图（M10）；脚本绑定只发布 6 个模块，Ability/Camera/Sequencer/Navigation/AI/WorldPartition 等 11 个机制栈对策划完全不可达（M91）。
5. **两处"现在不改、以后改不动"的数据模型欠账**：导航是**每格单高度**的 2.5D 高度场（桥下/多层室内永久不可达），不是多边形 NavMesh（M69）；资产是**单文件 + 单 IO 线程 + 零压缩**（M88）。这两项与"算法好不好"无关，是结构与容量上限。
6. **两条红线级功能缺口**：地形**零碰撞**（Terrain 目录内无任何 Collision/Physics/Trace，Physics 插件亦无 heightfield），角色没有可站立几何（M33）；音频**无设备、无线程**，mixer 由调用方持锁拉取，当前根本不出声（M56）。
7. **反向优势必须写进架构宪法。** 全链路确定性（物理是 `(State,Input,Config)` 纯函数且断言两次 120 步 memcmp==0）、零 UObject/零 GC/零反射、插件导入表只有核心库 + CRT + 系统库、派生量而非增量计数、声明式内存访问自动推导任务前驱、ECS 列级变更过滤、定步骨架三元组可复现。**为了"像 UE"而引入 UObject、反射、跨插件静态库，会直接摧毁这些能力**（第 5 章）。

**投入顺序的正确直觉**：先做"接线"（Wave 0，零新算法），再做"数据模型"（导航多 span、资产容器化），然后才是"算法追赶"（VSM 七步、TAA、Lumen 装配、Niagara GPU）。反过来做，会把预算烧在无法验收的画面上。

---

# 第 1 章 全局算法代差红黑榜

## 1.0 代差计数矩阵（一页总览）

| 领域 | 模块数 | 代差2代+ | 明显落后 | 局部落后 | 基本对齐 | 架构反超 | P0 | P1 | P2 | P3 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 领域一 阴影 / 光照 / GI / 反射 / 后处理 | 18 | 10 | 4 | 1 | 3 | 0 | 6 | 5 | 4 | 3 |
| 领域二 虚拟几何 / GPU-Driven / VT / 自然系统 | 19 | 2 | 8 | 8 | 1 | 0 | 2 | 11 | 5 | 1 |
| 领域三 物理 / 动画 / VFX / 音频 / UI | 26 | 16 | 7 | 2 | 1 | 0 | 6 | 15 | 4 | 1 |
| 领域四 大世界 / 导航AI / 玩法栈 / 核心底座 | 29 | 9 | 8 | 8 | 3 | 1 | 3 | 10 | 11 | 5 |
| **合计** | **92** | **37** | **27** | **19** | **8** | **1** | **17** | **41** | **24** | **10** |

**读法**：代差最密集的是领域三（26 项里 16 项两代以上），因为它同时缺"真实设备/GPU 管线/保留树 UI"三类基础设施；领域二的两代项只有 2 项，但都是"虚拟几何只能表达不透明静态硬表面"这种结构性问题，影响面极大。

---

## 1.1 领域一：阴影 / 光照 / 材质 / GI / 反射 / 抗锯齿与后处理（M01–M18）

| 编号 | 模块 | Maho 现行算法 | UE 5.6 标杆算法 | 代差评级 | 视觉/玩法核心影响 | 优先级 |
|---|---|---|---|---|---|---|
| M01 | 方向光阴影（级联主体） | 4 级 PSSM（log-linear 分割 λ=0.72）+ 光空间整纹素吸附 + 法线偏移 + 9-tap Poisson 单级 PCF；2×2 图集 1024²×4、D32_SFloat（`AtmosphereMath.h:329-425`；`IAtmosphere.h:213-225,844-955`；`IRenderKit.h:77-86`） | VSM：128×128 虚拟页 + 128×128 页表（16k² 虚拟分辨率）+ 方向光 clipmap 17 级（6..22）+ 逐级 ReversedZOrtho + 整级 texel 对齐（`VirtualShadowMapArray.h:66-73`；`VirtualShadowMapClipmap.cpp:44-58,306,325-377,440-447`） | 代差2代+ | 阴影边缘恒为单 texel 常量模糊，无接触硬化、无半影随距离变化；远景级联 texel 达 35cm 出现块状与锯齿；每帧固定重画 4×1024²，成本与可见集无关 | P0 |
| M02 | 局域光阴影 | **无**。光源记录发布 `CastShadow` 位（`MeshFeatureModule.cpp:1614-1616`），主视图只做半径/背面/锥体剔除，从不采样阴影掩码（`GPUDrivenShaders.h:2071-2105`） | 局域光同样走 VSM：页表 + 逐光源 Mip（`GetMipLevelLocal`）+ receiver mask 决定 mip（`VirtualShadowMapProjectionCommon.ush:57-66,452-497`） | 代差2代+ | **所有点光/聚光灯穿墙、无接触阴影**，室内与夜间立体感直接失真；当前最大"一眼假"来源 | P0 |
| M03 | 阴影页缓存与失效 | 无缓存概念：每帧为 4 个级联各提交一次深度视图（`MeshFeatureModule.cpp:1692-1760`），Atmosphere 每帧重采样同一图集 | 静态/动态页缓存：页年龄 + `FramesStaticThreshold` 提升 static；移动图元经 GPU 失效队列只失效相交页；static 页合并（`VirtualShadowMapCacheManager.cpp:82-108,1594-1666,1671-1805`；`VirtualShadowMapArray.cpp:1376-1406`） | 代差2代+ | 静态大场景阴影开销恒定满额，做不到"静止画面零阴影成本"；VSM 收益一半来自这里 | P1 |
| M04 | 软阴影与过滤 | 单级 9-tap Poisson 圆盘，半径写死 `1.5/Resolution`（`IAtmosphere.h:924-935`）；GPUDriven 侧另一套 9-tap + 常量深度偏置 8e-4（`GPUDrivenShaders.h:1359-1439`） | SMRT：阴影图内 Pow2 指数锥步 + 深度历史斜率外推 + 相对容差防萤火虫（`VirtualShadowMapSMRTTemplate.ush:26-137`），并用屏幕射线先跳过已确定遮挡段（`VirtualShadowMapScreenRayTrace.ush:12-61`） | 代差2代+ | 无软阴影、无接触硬化、无自遮挡消除；SMRT 是 VSM 的"质量另一半" | P0 |
| M05 | 直接光多光源裁剪 | 16×9×24 froxel + 每格 32 槽位 + 原子头已建（`ClusteredLightGrid.h:45-68`；`GPUDrivenShaders.h:3778-3888`），但着色端**明确不绑定该网格**，退化为全局表 96 次上限线性循环 + 半径快剔除（`GPUDrivenShaders.h:1621-1644,2071-2105`） | 64px 像素 tile × 32 深度 froxel + 链表式裁剪 + 二段（Parent）粗网格 + HZB 裁剪 + rect light 裁剪平面 + 16bit 光数据打包（`LightGridInjection.cpp:67,75,119,127-133,154-174,539,619-651,1547-1555`） | 明显落后 | 每像素 O(96) 而非 O(该格光源数)，室内密灯像素成本高一个数量级；第 97 个光源静默消失。基础设施已在，属"接通即收益"最高性价比 | P0 |
| M06 | 海量光源（MegaLights 级） | 无；硬上限 96 个局域光（`GPUDrivenShaders.h:1634-1644`） | MegaLights：随机采样 + 可见光源哈希 + VSM 追踪 + 时空去噪（`MegaLights.cpp`；`MegaLightsVisibleLightHash.usf`） | 代差2代+ | 千灯场景（工厂、夜市、法术战场）无法表达；3A 体量室内关卡的硬门槛 | P2 |
| M07 | 材质 BRDF 与能量守恒 | 主视图：GGX D + Schlick-GGX Smith + F_Schlick + 固定 Lambert/π，`kD=(1-F)(1-Metalness)`，无多散射补偿（`GPUDrivenShaders.h:1477-1522,2002-2043,2102`）。另有一套更完整 BRDF（多散射 `W=1+F0(1-E.x)/E.x`、清漆 Beer-Lambert、Fuzz）只存在于 Material GLSL 发射器（`MaterialShadersCommon.h:198-220,477-534`） | `BRDF.ush` 全套：Diffuse_Burley(:183)/Diffuse_Chan(:234-266)/Vis_SmithJointApprox(:346-353)/D_GGX(:284-288)/F_Schlick(:376-389)/SimpleClearCoatTransmittance(:706)，并由 Substrate slab 树统一合成 | 局部落后 | 粗糙金属与多层材质缺能量补偿，掠射角偏暗/偏亮；两套 BRDF 并存导致同一材质在不同 pass 读数不一致 | P1 |
| M08 | 着色模型与分层 | 两套枚举并存：GPUDriven 内联 5 模型（DefaultLit/StylizedToon/SubsurfaceFoliage/Unlit/WaterOptical，`MeshFeatureModule.cpp:1419-1426` 静态断言）与 Material 7 模型（`MaterialTypes.h:106-112,257-268`），后者未进入主视图光栅路径 | Substrate：slab/operator 树 + 每 closure 独立 BSDF，支持任意层叠与闭包数自适应（`Engine/Shaders/Private/Substrate/`） | 明显落后 | 加一层清漆或布料需改两处枚举与两套 GLSL；无法表达"车漆+灰尘+水膜"多层材质 | P2 |
| M09 | 贴花（Decal） | 无 Deferred Decal 机制（全仓无 Decal pass / DBuffer） | DeferredDecal pass（DBuffer + 逐贴花投影与混合模式） | 明显落后 | 弹孔、血迹、湿痕、地面贴花只能烘进材质或额外 draw | P3 |
| M10 | GI / 间接漫反射 | SurfaceCache 完整（6 向卡片 + buddy atlas + SqrtAlbedo + 8×8 tile relight + 余弦半球 1-bounce + L2 天光 SH + CosThetaAO + 二阶矩时域），但默认游戏从未调用；主视图间接光是 3 色半球常量（`ISurfaceCache.h:105-175,2173-2210,2475-2493`；`SurfaceCacheShaders.h:502-587,672-696`；`GPUDrivenShaders.h:1467-1475,1897`） | Lumen：SPG（16px 降采样 + 8×8 八面体探针 + 自适应分配）+ Radiance Cache（4 clipmap、48³、32²、2500m）+ 四级追踪阶梯（Screen→MeshSDF→Heightfield→GlobalSDF）+ Radiosity 多跳（`LumenScreenProbeGather.cpp:68-96,217-234,562-605`；`LumenSoftwareRayTracing.ush:828-895`；`LumenRadianceCacheInterpolation.ush:96-212`；`LumenRadiosity.cpp:27-41,510-542`） | 代差2代+ | 默认场景没有真正间接光/色彩渗透，暗部靠环境常量，室内外过渡断层；全部 SurfaceCache 资产无法变现 | P0 |
| M11 | 反射 / 镜面间接 | 仅水面：20 步世界空间 SSR + 置信度淡出 + 天空立方体回退（`WaterShaders.h:146-213,299-307`）。不透明表面对环境只有解析半球项，无 SSR、无去噪 | Lumen Reflections：roughness-adaptive 追踪（粗糙度决定追踪距离与辐射缓存权重）+ 8×8 tile 分类 + 时域/空域去噪 + SurfaceCache 回退 + 远场（`LumenReflections.cpp:64-95,107-179,461,912-1090,1227-1269`） | 代差2代+ | 湿地面、玻璃、金属无可信反射，金属感整体塌陷；积水/抛光材质只能靠假 cubemap | P1 |
| M12 | 抗锯齿 / 时序升采样 | FXAA 3.11 Quality 纯空间、原生分辨率（`IPostProcess.h:628-735`；RenderKit 内另一版简化 FXAA，`RenderKitModule.cpp:328-352`）。无 TAA/TSR、无 jitter、无速度缓冲、无历史、无重投影、无 disocclusion | TSR：DecimateHistory→RejectShading→SpatialAntiAliasing→UpdateHistory→ResolveHistory 五 pass（`TemporalSuperResolution.cpp:1396-1400`），16 帧历史 + 速度加权钳制 + 着色拒绝/闪烁检测/薄几何检测 + 重投影场 + 卷积网络 | 代差2代+ | 无法 1080p 内部渲染升采样到 4K；细几何（栏杆、植被、电线）持续爬行，高光逐帧闪烁 | P0 |
| M13 | 运动模糊 / 景深 / 局部曝光 | 三者均无（PostProcess 参数块 192B 内只有泛光/曝光/色调/调色/暗角/FXAA，`IPostProcess.h:217-243`） | Motion Blur 重建滤波 + Diaphragm DOF（散景 scatter-as-gather）+ Local Exposure 双边网格（`PostProcessLocalExposure.cpp:31-105`；`DiaphragmDOF.cpp`；`PostProcessMotionBlur.cpp`） | 代差2代+ | 高速运动无方向模糊、无电影感焦点、高动态场景暗部与高光同时丢 | P2 |
| M14 | 后处理参数空间混合 | 单一 `FPostProcessParams` 结构体全网唯一（`IPostProcess.h:87-162`），无体积、无优先级、无空间混合、无覆盖位 | PostProcessVolume：BlendRadius 线性衰减 + 逐属性 `bOverride` 与 Lerp + 优先级 + WeightedBlendables（`World.cpp:10702-10734,10757-10768`；`SceneView.cpp:1602,1607,1961-1990`） | 明显落后 | 无法做"室外冷/室内暖"分区调色、洞穴/水下/毒气局部后处理；美术只能全局一刀切 | P2 |
| M15 | 色调映射 / 泛光 / 自动曝光 | AgX（真实 inset/outset 矩阵 + 6 次单调多项式 + 单调肩部）、ACES Hill 拟合、扩展 Reinhard；5 级 13-tap 下采样 + 9-tap tent 上采样 + Karis 平均 + 软膝；64 bin log2 直方图 + 百分位裁剪 + 眼适应（`IPostProcess.h:54-64,89-123,409-583`） | ACES + 显式 film 曲线参数 + Local Exposure + FFT Bloom 与 SOG Bloom 双路径 | 基本对齐 | 已是工业级：三套曲线可选且 GPU 全闭环自动曝光；仅缺局部曝光与 FFT 泛光 | P3 |
| M16 | 底座 HZB 与虚拟页表 | HZB：Reverse-Z 保守 MIN 归约 + 16bit 定点量化方向契约 + 奇偶尺寸 clamp-to-edge + 自适应级选择（`Hzb.h:9-32,80-100,148-211,278-298`）；VT：位压缩页表（PhysTileX:12/PhysTileY:12/ResidentMip:7/Valid:1）+ 多 mip + LRU 迟滞 + GPU 页表光栅化 + 1/256 反馈抽稀（`IVirtualTexture.h:236-332,725-796,1393-1602`） | 同源：HZB 页矩形测试 + 页表 mip 链 + 页池 LRU（`VirtualShadowMapPageOverlap.ush:200-240`；`VirtualShadowMapArray.cpp:1282-1300,1928-1935`） | 基本对齐 | Maho 最有价值的既有资产：VSM 所需四件套已有三件，缺口只在"用于阴影"而非"再造一套" | P1 |
| M17 | 大气 / 天空 | Bruneton/Hillaire 三 LUT（Transmittance 256×64、MultiScattering 32×32、SkyView 192×108）+ 臭氧 tent 吸收 + HG 相函数 + 解析高度雾（含 `abs(k·dy)<1e-4` 泰勒分支）+ 80×45×64 Froxel 体积雾读 CSM（`IAtmosphere.h:57-138,586-805`；`AtmosphereMath.h`） | SkyAtmosphere LUT 体系 + AerialPerspective 相机 3D 体积 + 太阳盘/临边 + VolumetricFog（含 LightFunction 与局部体积） | 基本对齐 | 天空与雾已达工业级，Froxel 雾已消费阴影图；主要差距是缺 AerialPerspective 与局部体积/光源函数 | P3 |
| M18 | 体积雾（Froxel） | 单趟前向列积分：指数切片 + HG + CSM 阴影采样；无时间重投影、无空间滤波、无局域光注入（`IAtmosphere.h:28,325-329`；`AtmosphereMath.h:191-199`） | Froxel + 时间重投影 + 逐体素阴影的局域光注入 + 3D 分离模糊 + 材质体素（`VolumetricFog.usf:382,365,456-470,123-133`） | 代差2代+ | 火把/魔法光在雾里不发光（夜景几乎不可用）；不加时间重投影则要么噪点要么步数极少；切片边界可见 | P1 |

---

## 1.2 领域二：虚拟几何 / GPU-Driven / 虚拟纹理 / 地形 / 水体 / 植被 / PCG / 体积云（M19–M37）

| 编号 | 模块 | Maho 现行算法 | UE 5.6 标杆算法 | 代差评级 | 视觉/玩法核心影响 | 优先级 |
|---|---|---|---|---|---|---|
| M19 | NanoMesh 离线 DAG 构建 | Morton 分块→LOD0 cluster（≤128 tri）→共享顶点图 + Kernighan-Lin 分组（8..32）→边界锁定属性 QEM + 无损指数归一→误差单调保证 cut 是划分（`INanoMesh.h:79-91,896-920`；`NanoMeshBuilder.h:1102-1175,1340-1412,1659,1720-1785,2049`） | NaniteEncode：Meshlet 构建 + 组简化 + BVH_SortNodes/BuildHierarchyTopDown 等深 4-wide 层次 + FFluid16 误差打包 + 21-bit 量化（`NaniteEncode.cpp:941-1002,3386-3520`） | 局部落后 | 简化质量同级；差在 cluster 无材质量程（一个资产只能一种材质）、无 assembly/实例复用、无 skinning/foliage 属性通道 | P2 |
| M20 | NanoMesh v3 页面载荷 ↔ 运行时消费 | v3 载荷完整（page-local 顶点去重 + 16-bit 引用 + 3×21-bit 量化 + UV 尾数，`NanoMeshCodec.h:64-117,1704-1760,3125-3144`）；但 GPUDriven 流式仍按 v2 语义用 `Page.ByteSize/FileOffset` 直接 `ReadFileRange` 当裸 u32 索引块（`GPUDrivenModule.cpp:7428-7429,6969-6986,7309-7312`）；全插件检索 `DiskBytes\|DecodeSinglePageV3\|GpuBytes` 零命中 | Nanite page = 页内自包含 cluster 数据，运行时按页解码（`NaniteDataDecode.ush:687-722`），页格式/页表/流式请求同一套 | 明显落后 | 离线压缩收益完全未兑现：读盘与上传字节约为设计目标 2–4 倍；v3 与运行时两套语义并存，属一致性隐患 | P1 |
| M21 | NanoMesh 4-wide 节点层 | 128B `alignas(16)` 节点、BFS 扁平化使下钻=一次加法、CPU 遍历孪生共用 `Self<=T<Parent` 规则、根页永驻（`NanoMeshHierarchy.h:22-36,470-521,611-680,747-922`） | 4-wide（`NANITE_MAX_BVH_NODE_FANOUT_BITS=2`，`NaniteDefinitions.h:100-102`）+ 每-child LOD 球/binary16 误差 + 页表 + 常驻 root page（`NaniteDataDecode.ush:687-722`） | 基本对齐 | 层次本体同级（BFS vs DFS preorder），差异仅在节点布局与 UE 额外页表字段，不影响画面 | P3 |
| M22 | GPU-Driven 剔除（视锥/LOD/HZB/两相） | 1 lane/instance 扁平剔除 + TLAS 门控 + 节点层候选掩码复检 + 单分母 Cluster-LOD + 法线锥 + 5-tap HZB + 上一帧 HZB Phase1 + 当帧 Phase2 二次剔除与二次绘制（`GPUDrivenShaders.h:780-861,871-1080,2762-3097`；`GPUDrivenModule.cpp:6108-6304`；`IGPUDriven.h:254-296`） | Persistent threads 的 node+cluster 队列 + cluster batch 合并 + 主/后两趟 occlusion + 精确球投影/HZB + VSM 页表剔除 + per-view LODScale（`NaniteHierarchyTraversal.ush:210-260`；`NaniteClusterCulling.usf:603-660,773`） | 局部落后 | 两段式等价正确但多付一次 range fetch/投影/掩码读写；缺 cluster batch（远场成本曲线的关键）；无 VSM 路径；线程数仍随实例数线性 | P1 |
| M23 | SW 光栅 + VisBuffer64 | 4.8 定点/256 子像素、Top-Left 填充、Rect 扫描、单次 `atomicMax` on `(depth<<32\|visId32)`、12-bit instance id（`GPUDrivenShaders.h:3116-3300`；`SwRaster.h:13-49`） | Rect/Scanline/RectSingle 多策略 + 8×8 分块 + `InterlockedMax` VisBuffer64 + 早深度测试 + SW 深度回写 + tessellation patch SW（`NaniteRasterizer.ush:5,28-130,133-200,183`；`NaniteWritePixel.ush:27-31,48-59`） | 局部落后 | 位级算法已对齐；只有 Rect 且每线程一个 cluster，微三角形多时线程数爆炸；无 SW 深度回写，SW 像素无法参与后续硬件 z-test | P1 |
| M24 | 材质 Shading Bin | 32 材质 bin × 8 log2 深度桶、8×8 tile、2×2 quad 同 bin 复用、per-bin dispatch、Bayer 4×4 dither（默认关）（`MaterialTileBinning.h:45-54,97-109,155-254,256-290`；`GPUDrivenModule.cpp:8464`） | 四趟 COUNT/RESERVE/SCATTER/VALIDATE + tile 32\|8 + VRS 半 tile 合并 + `SubTileMatch` + per-bin material flags + gather4（`NaniteShadeBinning.usf:22-39,55-63,194-220`） | 明显落后 | 能突破 32 材质上限，但无 VRS/半 tile、bin 内材质靠 CPU 取模折叠；>200 材质场景 bin 抖动 + 空 dispatch | P1 |
| M25 | Programmable Raster / Masked / WPO / Spline / Tessellation / Assembly / Impostor | **无**。VisBuffer pass 是 identity index + 四路 storage buffer 顶点拉取，不跑材质 VS/PS（`IGPUDriven.h:711-735`）；遮罩只在传统前向 pass（`GPUDrivenShaders.h:1820-1914`）；检索无 `WPO\|Spline\|Tessellation\|Assembly\|Impostor` 语义 | `r.Nanite.ProgrammableRaster` + RasterMaterial 三路 proxy + NaniteVertexDeformation(WPO/Spline) + Tessellation/PatchSplit + Impostor atlas + Assembly 变换索引（`NaniteCullRaster.cpp:90-91,5102-5145,5725-5779`；`NaniteVertexDeformation.ush:12-40`；`NaniteImposter.ush:14-30`） | 代差2代+ | **虚拟几何只能表达"不透明、无动画、无遮罩"的静态硬表面**；树叶/草/栅栏、角色蒙皮、风场、样条道路、位移地形全部退回传统 pass，收益被结构性腰斩 | P0 |
| M26 | 虚拟几何流式（页池/反馈） | 固定字节预算页池 + 每视图 **256 词**反馈环 + `FTaskSystem` 异步读 + 批量 install/uninstall + O(1) Cluster→Page + root 永驻 + 预算驱逐（`GPUDrivenShaders.h:2576-2581,2616-2659`；`GPUDrivenModule.cpp:7250-7312`；`IGPUDriven.h:1100-1108`） | Nanite streaming request list（GPU 反馈→排序去重→页池）+ 与 VSM 页表共享 residency + 页优先级排序（`NaniteStreamOut.cpp:48-88`；`NaniteStreaming.usf:93-99`） | 局部落后 | 反馈环 256 太小，一次切镜即溢出（有计数但请求丢失，粗层兜底=可见"糊一帧"）；无请求排序，读盘近似随机 | P1 |
| M27 | VT 页表 / 反馈 / 流式 / LRU | 128+4 border、4096 反馈环 + 1/256 抖动抽取、epoch 门控非阻塞回读、二分堆 LRU + 迟滞 + 锁定 + 根页钉住、单层/多层页表（UE 15-bit 布局）、异步预取（`IVirtualTexture.h:18-28,59-72,103-120,216-335,1570-1736`；`VirtualTextureModule.cpp:197-200,3018-3024,3286-3324`） | Adaptive page table + GPU 反馈 compaction + PageTableUpdate 以 VS/PS 光栅绘制页表 + 多格式物理池 + 请求列表（`VirtualTextureFeedbackResource.cpp:6,77-80`；`PageTableUpdate.usf:21-105`；`UniqueRequestList.h`） | 明显落后 | 反馈去重与页表写入都在 CPU（memcpy + CopyBufferToTexture），4096/帧上限 + CPU 去重成本成为大世界瓶颈；观感为"贴图收敛慢、成块刷出" | P1 |
| M28 | VT 物理池格式与压缩 | 物理池统一 R8G8B8A8_UNorm（136×136×4/layer）；BC1/BC5/YCoCg-BC3 完整实现但**只用于 cook**，加载时展开 RGBA8（`VirtualTextureCodec.h:118-124,471-545,713-760,802`；`VirtualTextureModule.cpp:64-65`） | 物理池按层直接持 BC1/BC5/BC7/ASTC，GPU 直接采样压缩页（`VirtualTextureCommon.ush:964-970`；`VirtualTextureCompress.usf`） | 明显落后 | 同视觉下 VT 显存与采样带宽约 4–8 倍；可驻留页数下降，放大收敛问题 | P1 |
| M29 | VT 各向异性过滤 | 只移植 MipLevelAniso2D 做 mip 级选择 + 手写两级 trilinear；采样本体是单次 `texture()` 双线性（`IVirtualTexture.h:407-424,484-503,1674`） | `VIRTUAL_TEXTURE_ANISOTROPIC_FILTERING` 下多 tap `TextureVirtualSampleAniso`（`VirtualTextureCommon.ush:815-860,862-872`） | 局部落后 | 掠射角地面/道路贴图明显糊化与拉丝（mip 选对但采样只双线） | P1 |
| M30 | Adaptive VT | 无。每虚拟纹理一张固定分辨率页表、全纹理统一 mip | `AdaptiveVirtualTexture` + 页表间接层（查表取 XOffset/YOffset/MaxLevel/AdaptiveLevelBias，低 mip 才用自适应网格）（`VirtualTextureCommon.ush:294-330`；`AdaptiveVirtualTexture.cpp`） | 明显落后 | 细节分布极不均的超大贴图（地形 splat、城市地砖）页表内存差一个量级 | P2 |
| M31 | RVT 集成（地形/Decal/Grass） | Terrain 原生 `IVirtualTextureBakeProvider`（compute 逐页 + 4px border + 三条预算通道 + `MarkRegionDirty` 局部重烘）（`TerrainModule.cpp:184-233`；`TerrainShaders.h:363-430`；`IVirtualTexture.h:1377-1379,1498-1507`） | RVT 与 Landscape/Decal/Grass 全链路集成：RVT 体积、decal 写回、landscape 直采、grass 输出 | 局部落后 | 地形自身闭环已具备；但贴花/植被无法读写 RVT，动态痕迹（脚印/车辙）无法持久化 | P2 |
| M32 | 地形渲染（CDLOD/混合） | CPU CDLOD 四叉树 + 顶点连续 morph（父格点收敛，无裂缝）+ 8 层 Height-Lerp + 陡坡 triplanar + tile min/max 金字塔 + 部分上传 + 原生 RVT 烘焙（`TerrainCdlod.h:138-293,821-982`；`TerrainShaders.h:12-22,76-83,273-355`） | Landscape：Nanite Landscape（`bNaniteActive`/`NanitePositionPrecision`/skirts）+ VirtualHeightfieldMesh + 可配层数（默认 8）+ RVT（`LandscapeComponent.h:519`；`Landscape.h:542-545`；`LandscapeSettings.h:86`） | 局部落后 | 视觉基本对齐（LOD 无裂缝、混合成熟）；缺 Nanite 地形，超高密度地形下 draw/tri 高于 UE；heightfield 单值域无洞穴/悬崖体 | P2 |
| M33 | 地形碰撞 | **零碰撞**。Terrain 全目录检索 `Collision\|Physics\|Raycast\|Trace` 零命中；Physics 插件检索 `Heightfield\|Terrain` 零命中 | `ULandscapeHeightfieldCollisionComponent` + 逐组件 heightfield 查询（quad 两三角 + 高度插值，不生成三角网格）（`LandscapeComponent.h:512,1287`） | 代差2代+ | **角色/植被/水/载具没有可站立几何**——这不是观感问题，是可玩性阻断；且属于若不立即修就再也修不回的地基 | P0 |
| M34 | 水体 | 8 波 Gerstner + Jacobian 和钳制 + Vlachos 双相 flowmap + Beer-Lambert 逐通道吸收 + 屏幕空间折射 + Voronoi 焦散 + 岸线 SDF 泡沫 + 世界空间反射 ray march；**单块固定 96×96（上限 512）网格**（`IWater.h:67,115-149,566-611`；`WaterMath.h:89-111,136-144`；`WaterShaders.h:95-102,188-293`） | Water 插件：Gerstner + WaterZone/WaterQuadTree 屏幕空间四叉树自适应网格 + WaterInfoTexture（深度/岸线/流速持久化）+ SingleLayerWater 完整光学 + 水下后处理 + BuoyancyComponent（`GerstnerWaterWaves.cpp:62`；`WaterInfoFinalize.usf`；`WaterQuadTree*.usf`；`BuoyancyComponent.cpp`） | 明显落后 | 着色不弱（吸收/焦散/泡沫都有），但几何与系统层落后：近处浪形不足、远处浪费；岸线/深度/流速不能被植被/角色/贴花复用；无水下后处理；无浮力刚体 | P1 |
| M35 | 植被（Foliage） | compute 放置（3 个距离环层）+ DrawIndexedIndirect + 多频滚动风（bend·h²）+ 128² 交互压弯向量场（弹性恢复 + 整 texel 重投影）+ 地面接缝 + 逆光次表面（`IFoliage.h:9-42,72-83,723-763,1089-1215`；`FoliageShaders.h:231-287,344-354`） | Foliage/ISM GPU instancing + 每实例 LOD + Pivot Painter/WPO 骨骼风 + Billboard/Impostor + 每类型 CullDistance/PerInstanceFade + HLOD + Nanite Foliage（`FoliageType.h:292-296,606-609`；`NaniteImposter.ush:14-30`） | 明显落后 | **零 LOD、零 Impostor**：所有距离同一株几何，远景要么空要么爆；无 pivot-painter 层级风（树只能整体摆）；大地图植被规模上限明显低于 UE | P1 |
| M36 | PCG 散布 | Bridson Poisson-disk 分层散布 + 层间 dominant 抑制 + understory boost + 高度/坡度/离水距离硬过滤 + 排除样条 + 确定性全序输出；离线烘 NanoMesh DAG + MeshSDF + `.masset`（`IPCGScatter.h:24-39`；`ScatterEngine.h`） | PCG 框架：图（PCGGraph/Component）+ 表面/样条采样器 + GPU compute 图（PCGComputeGraph/Kernel/DataForGPU）+ 运行时生成与 HLOD/分区集成（`PCGComponent.cpp`；`PCGComputeGraph.cpp`） | 明显落后 | 散布质量达标，但它是"一个固定生态模型"而非可编排框架：美术无法用节点图组合规则、无 GPU compute 图、无运行时生成——**内容产能差距大于画面差距** | P2 |
| M37 | 体积云 | 64³ Perlin-Worley + 32³ Worley-FBM 自烘焙；Schneider Beer-Powder + Wrenninge 三阶多散射 + 双瓣 HG；4×4 Bayer 时间抖动 + PrevViewProj 重投影 + 3×3 邻域 clamp + 去遮挡重算；256² CloudShadowMap；空域跳过 1.6×（`IVolumetricCloud.h:8-33,61-130`；`VolumetricCloudShaders.h:383-423,605-694`） | 材质图驱动云 + 独立 EMPTY_SPACE_SKIPPING CS + ADVANCED_PHASE + 多阶多散射 + half/quarter-res tracing + checkerboard + 双边升采样 + CloudShadowMap + VSM/天空光遮蔽 + AP 融合（`VolumetricCloud.usf:34-36,278-320`） | 局部落后 | 骨架同级甚至噪声更可控；差距在卷积质量与性能（无 checkerboard/双边升采样，同预算步数更少），且云不参与 AerialPerspective、不接受 VSM 遮蔽 | P1 |

---

## 1.3 领域三：物理 / 角色运动 / 骨骼动画 / VFX / 音频 / UI（M38–M63）

| 编号 | 模块 | Maho 现行算法 | UE 5.6 标杆算法 | 代差评级 | 视觉/玩法核心影响 | 优先级 |
|---|---|---|---|---|---|---|
| M38 | 物理窄相形状与 GJK/EPA | 仅 AABB 静态盒 + 静态三角网 BVH2（nth_element 中位切分，叶 ≤4 三角）+ 解析胶囊-盒 / 线段-三角最近距离（Ericson）（`IPhysics.h:212,286`；`PhysicsModule.cpp:94,100,289,353,464,507,558,597,650,747,855-928`） | SIMD GJK 支撑函数迭代（≤32 次）→ EPA 扩张多面体求穿透，凸特征裁剪生成接触流形，支持 Convex/Capsule/Heightfield/TriMesh/Union（`GJK.h:147,176-194,1874`；`EPA.h:377-443`；`ConvexContactPoint.h:10,62`） | 代差2代+ | 无凸包/高度场/一般凸-凸接触；任意凸体（武器、载具、破碎块）无法参与碰撞；单点最深穿透导致接触抖动与穿插 | P0 |
| M39 | 物理 Swept Collision / CCD | 离散推进 + 子步上限 8（单子步 ≤0.5×半径），无扫掠查询、无 TOI（`PhysicsModule.cpp:2551,2610,2620`；常量 `:106`） | `FSimSweepParticleHit/HitTOI` 真扫掠（Sweep→TOI 排序）+ `GenerateCollisionCCD` + `GJKRaycast2Impl`（`SimSweep.h:17,57,102,199`；`ParticlePairMidPhase.h:104,371,407`；`GJK.h:1874`） | 代差2代+ | 无 TOI 就没有"子弹打薄墙"的正确答案；单帧位移 >4×半径（R=0.38m 时约 45m/s @30fps）仍会穿墙；加子步只是线性放大查询次数 | P0 |
| M40 | 碰撞通道响应矩阵 / Overlap / Trigger | 单一 `LayerMask` 与运算（`IPhysics.h:94,128,179,230,234`；`PhysicsModule.cpp:2193,2214`），无 Block/Overlap/Ignore 三态、无重叠查询、无触发体、无接触事件回调 | CollisionFilter/通道响应容器三态矩阵 + Overlap/Block/Ignore + 命中通知（`CollisionFilter.h`；`CollisionFilterBits.h`；`CollisionConstraintFlags.h`；`CollisionVisitor.h`） | 明显落后 | 无法做"子弹穿玻璃但不穿金属""触发器区域""伤害体积"；所有 gameplay 命中判定必须外挂折线查询 | P1 |
| M41 | 刚体动力学 / 约束 / Ragdoll | **完全没有**。`IPhysicsService` 是 `const` 纯查询，世界无质量/惯量/冲量/约束/积分状态（`IPhysics.h:233,240,269,334`） | PBDRigidsEvolution + XPBD 约束族（corotated/spring/bending/volume，λ/μ 由 E/ν 预计算）+ 关节约束 + 摩擦锚点流形复用 + `AnimNode_RigidBody` 布娃娃（`XPBDCorotatedConstraints.h:34-49`；`PBDJointConstraints.h`；`PBDCollisionConstraint.cpp:35-37,44,1148-1195`；`AnimNode_RigidBody.cpp`） | 代差2代+ | 掉落物、可推箱、破碎、布娃娃死亡全部缺失；3A 物理反馈（击飞、堆叠、Ragdoll）无法实现 | P0 |
| M42 | 物理材质（摩擦/弹性） | 仅 `ESurfaceType` 7 值枚举（`IPhysics.h:73-82`）用于音效路由；无摩擦/弹性系数、无材质合并规则 | Chaos 材质 Friction/Restitution + 合并模式；接触流形按 `FrictionExact/NearPositionTolerance` 复用摩擦锚点（`PBDCollisionConstraint.cpp:35-37,479`） | 明显落后 | 冰面、泥地、橡胶地面无差异化手感；滑动/反弹写死在控制器里 | P1 |
| M43 | 角色运动 · 地形适配 | `StepCharacterMovement` 纯函数：重力→起跳→水平推进（贴可行走面攀爬/陡面滑墙）→+MaxStepHeight 重试→竖直穿透沿真实法线消解→6 次残差去穿→0.25m 地面吸附（`PhysicsModule.cpp:2283,2383,2429-2549,2606-2630`） | `PhysWalking` 迭代循环 + `CalcVelocity`（摩擦/刹车）+ `MoveAlongFloor` + `StepUp`（ScopedCapsuleMovement 可回滚）+ `AdjustFloorHeight` + `ComputePerchResult` + `GetLedgeMove` + `FloorSweepTest` 线/扫掠双路（`CharacterMovementComponent.cpp:5369,5529-5614,6121,6876,7152,7307,7377-7455`） | 明显落后 | 缺加速度/摩擦/刹车模型、缺栖边与主动掉落、缺 floor dist 滞回带与步高修正；上坡加速/下坡滑落手感缺失，台阶边缘会整块掉下去 | P1 |
| M44 | 运动模式 / 基座 / 网络预测 | 3 种模式（Walking/Falling/Flying）；无游泳、无蹲伏、无移动基座、无根运动消费、无网络预测/回滚（`IPhysics.h:133-138`） | `PhysSwimming/StartSwimming/Swim/CheckWaterJump`、`PhysFlying`、`PhysFalling+LimitAirControl`、`Crouch/UnCrouch`、`MovementBase`、`ApplyRootMotionToVelocity`、`FSavedMove/ServerMove/SmoothCorrection`、异步物理（`CharacterMovementComponent.cpp:2349,2447,4327,4503,4623,4659,4779,5144,6652,7994,9870,13262`） | 代差2代+ | 水下、蹲行、站在移动平台、蒙太奇根运动驱动位移全部缺失；游泳关/载具/电梯无法承载 | P2 |
| M45 | 骨骼压缩与误差度量 | 固定位宽量化：smallest-three 10/10/10 与 Fixed32NoW 11/11/10，逐轨道线性/slerp（`AnimationTypes.h:146-152,200,242,281,307,636-725`），无误差度量、无变比特分配、无数据库压缩 | ACL：`transform_error_metrics` + `track_error` 驱动的率失真压缩、CompressionLevel 自动档、ACLDatabase 跨片段共享、曲线独立 codec（`AnimBoneCompressionCodec_ACLBase.cpp:21-33,65`） | 明显落后 | 无"按误差预算压到目标 KB"的能力；同视觉质量下体积约为 ACL 的 2–4 倍（固定 10bit 对静止/慢速轨道纯浪费） | P1 |
| M46 | GPU 蒙皮 + 上一帧 Skin Cache | 仅 CPU LBS：`SkinMeshCpu` 单遍双骨骼矩阵同时输出当前帧与上一帧位置（`AnimationTypes.h:1727-1823`）；VertexFactory 只预留 `BoneIndices/BoneWeights` 语义（`VertexFactory.h:59-60`），RenderKit 检索零消费者 | `GpuSkinVertexFactory.ush`：BoneMatrices/PreviousBoneMatrices 双缓冲（:526/:552/:555）、`SkinPreviousPosition`(:593)、`bIsPreviousFrame`(:321)、`PrevFrameLocalToWorld`(:343)、无限骨骼影响（`GpuSkinCommon.ush:38`）+ `GpuSkinCacheComputeShader.usf` | 代差2代+ | 10 万顶点角色每帧 CPU 跑 4 影响 LBS，主线程必爆；上一帧蒙皮位置只能整骨近似，快速肢体运动出现拖影/鬼影；CPU/GPU 差 1–2 个数量级 | P0 |
| M47 | Inertialization / Dead Blending | 五次多项式惯性化：抗过冲时长钳制 `-5·x0/v0`、抗振铃加速度钳制、逐骨骼位置/缩放/轴角残差、四元数用旋转向量残差（`AnimationTypes.h:1026-1080,1112-1152,1197-1258`） | `CalcInertialFloat` 同族五次曲线（含 `IgnoreVelocity` 开关）+ DeadBlending 历史帧环形缓冲 + 平移/旋转/缩放/曲线外插（`AnimNode_Inertialization.cpp:26,109`；`AnimNode_DeadBlending.cpp:148,166,184,202,284`） | 局部落后 | 无 Dead Blending（无历史帧外插），极端速度突变收尾仍"拉丝"；急停/急转质量略逊，但更省内存 | P2 |
| M48 | Control Rig / Full-Body IK / Foot Locking | TwoBoneIK（余弦定理 + 极向量）+ FABRIK；图 IR 仅 6 种节点（`AnimationTypes.h:1338,1501`；`AnimGraphIR.h:40-48`；`AnimationModule.cpp:1218,1331`） | PBIK 全身求解器（骨骼/约束/effector/拉伸）+ ControlRig/RigVM + MotionWarping（`PBIKSolver.cpp`；`RigUnit_PBIK.cpp`） | 代差2代+ | 脚部贴地锁定、双手持枪对齐、爬墙手部对齐全部缺失；斜坡/台阶上脚悬空或陷地，是 3A 观感最容易被抓的点 | P1 |
| M49 | PoseSearch / Motion Matching | 加权 KNN 暴力扫描 O(N×D)：MAD 归一化 + 偏差下限 0.1 + 逐维权重 + CostAddend + 确定性有序插入（`AnimationTypes.h:58,1868,1932-2098`） | Schema 特征通道（Trajectory/Pose/Curve…）+ KD-Tree/VP-Tree 索引 + `FPoseSearchCost` 多维代价（含 ContinuingPose/Interaction addend）+ 轨迹预测采样（`KDTree.h:311-322`；`VPTree.h:174-201,310-331`；`PoseSearchCost.h:24-31`；`PoseSearchFeatureChannel_Trajectory.cpp:22-40`） | 明显落后 | 库上万帧时无法实时（每帧 O(N) 全扫）；无轨迹通道与"继续当前姿势"惩罚，转向/起步选择会"抢帧" | P1 |
| M50 | Montage / Root Motion / Sync / BlendSpace | 序列采样 + Notify（点事件与带 Duration 状态）+ 根运动增量 + 一维混合空间；**无 Montage 运行时**（`AnimGraphIR.h:305` 只有 `MontageSlotIndex` 字段）、无同步标记、无二维混合空间（`AnimationTypes.h:509-518,786`） | AnimMontage（Section/Slot/BlendIn-Out）+ RootMotionSourceGroup + SyncMarker + BlendSpace1D/2D + NotifyState + 分支点 | 明显落后 | 无法拼连招、无上半身覆盖、无法对齐两段动画脚步相位；攻击连段与转身启停明显滑步 | P1 |
| M51 | 双四元数蒙皮（抗糖果纸） | LBS，无 DQS（`AnimationTypes.h:1727`） | UE 有 `TDualQuat` 数学类型（`DualQuat.h:18`），但 GPU 蒙皮路径同为 LBS（`GpuSkinVertexFactory.ush:526-566`），本版本未启用 DQS 蒙皮 | 基本对齐 | **此项不构成代差，不应作为补齐目标**；糖果纸应由骨骼影响数、权重质量与 PBIK 修正解决 | P3 |
| M52 | VFX · GPU 粒子全管线 | CPU 逐粒子循环：Spawn→Integrate→导出两个顶点数组；无 GPU 模拟、无压缩、无排序、无间接绘制参数；上限 16384 粒子/发射器、32 发射器、256 实例（`VFXModule.cpp:505-576,578,622-661,692-833`；`IVFX.h:38-42`） | Niagara GPU Compute：Spawn/Update CS + GPUInstanceCounterManager 计数压缩 + GPUSortManager 排序（5 种模式）+ 间接参数生成 + 剔除后实例计数（`NiagaraGpuComputeDispatch.cpp:182-217`；`NiagaraSortKeyGen.usf:10-38`；`NiagaraDrawIndirectArgsGen.usf:10-43`；`GPUSortManager.cpp`） | 代差2代+ | 粒子规模被 CPU 卡在万级；无法做烟尘/火焰/魔法的高密度层次与正确半透明排序；10 万粒子主线程不可承受，GPU 可到百万级 | P0 |
| M53 | VFX · 碰撞 | 单个 C 函数指针 SDF 采样 + 球体推出 + 法向反弹（切向保留），每粒子每帧一次采样（`IVFX.h:174`；`VFXModule.cpp:548-567`） | AsyncGpuTrace（射线/网格/Global SDF 三路）+ CollisionQuery DI + NeighborGrid3D + 深度缓冲碰撞（`NiagaraAsyncGpuTraceHelper.cpp:292`；`NiagaraDataInterfaceCollisionQuery.cpp`；`NiagaraDataInterfaceNeighborGrid3D.cpp`） | 代差2代+ | 只能对解析 SDF 碰撞，无法对场景网格/深度缓冲碰撞；粒子穿墙、贴地不正确；每粒子一次 CPU 回调无法并行 | P1 |
| M54 | VFX · 渲染器 / 材质 / 软粒子 | 仅 Sprite 与 Ribbon 顶点对；材质只有 64 位 GUID 占位无绑定；Ribbon 的 U 用发射序数而非弧长；无 Mesh/Volume/Decal 渲染器、无软粒子（`IVFX.h:81-86,125-126`；`VFXModule.cpp:715,762-797`） | Sprite/Mesh/Ribbon/Volume/Decal/Light 多渲染器 + 材质绑定 + 软粒子深度淡出 + Ribbon GPU 聚合/排序/顶点精简（`NiagaraRibbonAggregationApply.usf`；`NiagaraRibbonVertexReduction*.usf`） | 明显落后 | 无网格粒子（碎片、落叶）、无贴花、无体积照明接入；拖尾 UV 随粒子数拉伸（速度变化时贴图被拉长） | P1 |
| M55 | VFX · Grid2D/Grid3D 流体与邻居网格 | **完全无** | Grid2D/Grid3DCollection DI + NeighborGrid3D + NiagaraFluids 插件（`NiagaraDataInterfaceGrid2DCollection.ush`；`NiagaraDataInterfaceGrid3DCollection.ush`；`NiagaraFluids`） | 代差2代+ | 无流体、无体积烟雾、无基于网格的邻居查询（鸟群/群集）；缺 3A 常见流体化特效层 | P2 |
| M56 | 音频 · 设备后端与线程模型 | **无设备、无线程**。`MixBlock` 由调用方在 `unique_lock` 下拉取，API 明确"mixer 持锁时回调不得重入"（`AudioModule.cpp:13,964-972`；`IAudio.h:241-246`） | 平台后端（XAudio2/CoreAudio/WASAPI）+ 音频渲染线程亲和 + 缓冲泵回调 + 输出环形缓冲 + 无锁命令队列（`AudioMixerPlatformXAudio2.cpp:57,105-111,163-183,261-265`） | 代差2代+ | **当前无法出声**，只能离线断言 RMS/声像/遮挡损失；持锁混音 + 主线程拉取会在卡顿时爆音/断流 | P0 |
| M57 | 音频 · 空间化（HRTF/Ambisonics） | 恒功率双声道声像：`Pan = dot(方向, Right)` 的 cos/sin 四分之一转 + 反距离衰减乘线性 taper（`AudioModule.cpp:66,704-725,1092-1097`；`IAudio.h` 相关配置） | ITD 空间化（延迟 + ILD，含声速/头宽 CVar）+ ResonanceAudio 双耳 HRTF/Ambisonics（SADIE 数据库、ambisonic_binaural_decoder）（`ITDSpatializer.cpp:14-52`） | 代差2代+ | 无耳间时间差/电平差、无仰角线索、无 ambisonics 总线；声源绕头只在左右摆动，听不出头顶还是身后 | P1 |
| M58 | 音频 · 遮挡与混响 | 遮挡值→一阶低通（20k→500Hz 指数插值）+ 增益乘 0.65；各总线直接求和，**无效果插入点**（`AudioModule.cpp:59-60,1107-1119,1224-1230`） | Submix 效果链 + 分区 FFT 卷积混响 + AudioModulation + 早期反射/声学插件（`ConvolutionReverb.h:142,163-170,224-226`；`MetasoundOperatorBuilder.h`） | 代差2代+ | 无早期反射、无卷积混响、无总线效果链；室内外听感无差别，枪声没有空间尾巴 | P1 |
| M59 | 音频 · 流式与解压缩 | 整段 float PCM 常驻（`KMaxClipFrames = 48000*1200`，1 小时 ≈1.3GB float），两点线性重采样；无解码、无流式、无变速不变调（`AudioModule.cpp:55,344,1130-1131,1181-1206`） | 流式 + 解码任务图 + Opus/Vorbis/ADPCM/Bink/Rad 解码器 + 源缓冲预取（`AudioMixerSourceDecode.h:50,125`；各 Decoder 模块） | 代差2代+ | 内存占用与时长线性相关；无压缩格式意味着包体与 IO 双输 | P1 |
| M60 | 音频 · 并发 / 虚拟化 / 动态范围 | 每总线 `MaxVoices` + 三种抢占（StopOldest/StopQuietest/RejectNew）+ 侧链闪避；动态处理只有削波计数（`IAudio.h:91-96,107-114`；`AudioModule.cpp:739,1017-1036,1238-1241`） | 并发组（限额/音量衰减/闪避）+ 声源虚拟化 + 优先级 + Submix 压缩器/Limiter | 局部落后 | 无虚拟化（超限声源降级为逻辑播放而非停止）→ 远处声音"突然消失"；无压缩器 → 峰值只能硬削 | P2 |
| M61 | UI · 布局（Retained 两趟） | ImGui 立即模式：UIFeature 私有编译 ImGui 1.91.9，每帧 NewFrame→按值树重放→FlattenDrawData；无 DesiredSize/ArrangeChildren 两趟、无失效缓存（`UIFeatureModule.cpp:6-9,997-1059,1146`） | Slate 保留树两趟：SlatePrepass→CacheDesiredSize→ArrangeChildren + InvalidationPanel 缓存判定 + RetainerBox 渲染到 RT（`SWidget.cpp:669,674,946,1762,1778`；`SInvalidationPanel.cpp:113-115`；`SRetainerWidget.cpp`） | 代差2代+ | 无失效缓存/HUD 脏区优化/静态面板 RT；复杂 HUD 每帧全量重建布局与顶点，万级控件时 CPU 明显 | P1 |
| M62 | UI · 字体与文本整形 | ImGui 位图图集：`GetTexDataAsRGBA32` 上传单张 RGBA8；无整形、无 BiDi、无回退链、无 MSDF、无 CJK 断行（`UIRenderer.cpp:88,252-311`） | FreeType 字形 + HarfBuzz 整形 + BiDi 分段 + 字素簇断行；字体回退链；msdfgen 支持（`SlateTextShaper.cpp:98,109-122`；`SlateFontRenderer.cpp:198,221,240-247`；`FontCacheHarfBuzz.cpp`；`msdfgen.h`） | 代差2代+ | 阿拉伯语/天城文等连写语言无法正确显示，CJK 无回退即豆腐块；缩放时位图字形发虚；单图集尺寸受限 | P1 |
| M63 | UI · 输入焦点 / 手柄导航 / 数据绑定 | 只有 `WantCaptureMouse/WantCaptureKeyboard`；ImGui 键盘导航未启用手柄；无焦点路由、无控件组导航；数据靠每帧重推值树（`IUI.h:377,421-422`） | Slate 焦点/导航系统 + CommonUI ActionRouter 与 ActivatableWidget 栈 + MVVM 编译期绑定（`CommonUIActionRouterBase.cpp`；`MVVMCompiledBindingLibrary.cpp`） | 代差2代+ | 手柄/键盘玩家无法在菜单间导航 → 主机 SKU 不可用；无焦点高亮与一致返回语义；每帧全量重建代替绑定增量更新 | P1 |

---

## 1.4 领域四：大世界 / 导航与 AI / 玩法机制栈 / 核心底座（M64–M92）

| 编号 | 模块 | Maho 现行算法 | UE 5.6 标杆算法 | 代差评级 | 视觉/玩法核心影响 | 优先级 |
|---|---|---|---|---|---|---|
| M64 | WorldPartition 空间划分与流送决策 | 2D 分层规则网格 + `std::map` 键序范围扫描；源形状球/扇 + XY 距离 + 迟滞带；按 `(距离, 网格优先级, cell 优先级, FCellKey)` 全序排序后逐类预算截断（`SpatialHash.cpp:104-168`；`StreamingStateMachine.cpp:83-179,253-384`） | RuntimeSpatialHash 2D 网格 + Z 剔除 + per-source 排序优先级 = 距离比 × cos(方向角)（含速度贡献）+ Loaded/Activated 双集合分流 + 每帧时间预算（`WorldPartitionRuntimeSpatialHash.cpp:381-429`；`WorldPartitionRuntimeCellData.cpp:59-102`；`WorldPartitionSubsystem.cpp:214-218`） | 局部落后 | 决策数学已对齐（确定性全序 + 迟滞），但缺 Z 剔除与速度预取、缺时间预算；一次大范围 DataLayer 切换会把帧顶穿 | P1 |
| M65 | WorldPartition · HLOD | **无**。WorldPartition 全量检索 `HLOD` 零命中；cell 只有 `InstanceCount` 计数（`WorldPartitionTypes.h:527`） | HLODLayer 层级链（CellSize/LoadingRange/ParentLayer/Type）+ HLODRuntimeSubsystem 建 cell→HLOD 映射并切层 + HLODBuilder/Modifier 聚合（`HLODLayer.h:30,52,59-64`；`HLODRuntimeSubsystem.cpp:112,212-223`） | 代差2代+ | 远景无廉价表达，只能原网格 + 剔除；视距一推远就撞 draw call/顶点墙，且无"代理→真身"切换路径 | P1 |
| M66 | WorldPartition · LevelInstance / 实例化聚合 | **无**。`LevelInstance` 全仓零命中；cell 激活时逐实例 `CreateEntity`，销毁时逐实体销毁，无 ISM/HISM 批处理（`WorldStreamingBridge.cpp:334-387`） | LevelInstanceActorDesc 容器化 + PackedLevelActorBuilder 按 cluster 合并为 InstancedStaticMesh（`LevelInstanceActorDesc.cpp`；`PackedLevelActorBuilder.cpp:42`） | 代差2代+ | 一个 500 块石头的废墟 = 500 实体 + 500 次提交；密集城区实体数与提交数线性膨胀 | P2 |
| M67 | WorldPartition · LWC 与原点重定 | 单一转换点：double 域减原点后收窄一次 f32；超阈值吸附到 256m 整数倍；tile 16384m 固定（`WorldPartitionTypes.h:29-33,562-584`；`WorldOriginTracker.cpp:16-23,49-72`） | `FVector` 全 double + 渲染侧相对化 + `SetNewWorldOrigin(FIntVector)` 以整数 cm 重定（`World.cpp:8263`） | 基本对齐 | 核心不变量（只有一个转换点）Maho 做对了且比 UE 散点 double 更有纪律；差在重定未广播给物理/导航/AI，跨系统一致性未闭合 | P2 |
| M68 | WorldPartition · DataLayer | 父链 min 组合 + EffectiveState 重算 + Epoch 失效；cell 用 32 位 LayerMask 关联层（`DataLayerEvaluator.cpp:34-84,118,143-181`；`WorldPartitionTypes.h:526,551`） | DataLayerManager 三态（Unloaded/Loaded/Activated）+ SetDataLayerInstanceRuntimeState + 服务器转发 + cell 有效状态双集合（`DataLayerManager.cpp:99,110-137`） | 局部落后 | 语义已对齐，但 `LayerBit` 允许 0..63 而掩码只有 32 位，bit≥32 的层被**静默丢弃**（配置级陷阱） | P2 |
| M69 | 导航 · NavMesh 构建 | **规则高度场，非多边形 NavMesh**：逐三角形按 cell 中心采样、每 XZ 格只保留最高面 `if (Height > ...)`；随后坡度/台阶/动态障碍/半径腐蚀四遍过滤（`NavigationModule.cpp:88-93,355-435,426-432,437-589`） | Recast 全流水线：体素化→多 span 紧凑高度场→距离场→分水岭区域→轮廓→凸多边形→细节网格；运行时走 tile-cache 变体（`RecastRasterization.cpp:1177,1199`；`Recast.cpp:445`；`RecastRegion.cpp:956,1466`；`RecastContour.cpp:606`；`RecastMesh.cpp:904`；`RecastMeshDetail.cpp:955`；`DetourTileCacheBuilder.cpp:863,2201,2847`） | 代差2代+ | **桥下隧道、多层室内、悬崖挑檐在上层永久不可达**（下层被最高面覆盖）——数据模型级缺陷；无凸多边形则无 portal、无 funnel、无区域代价，后两者无法在现有模型上补救 | P0 |
| M70 | 导航 · 查询/路径/代价 | 全局格坐标 A*（8 邻域、禁切角、统一步长代价）+ 视线采样贪心拉直 + 端点 2m 吸附；`GScore/CameFrom/Closed` 全是红黑树（`NavigationModule.cpp:56,85,120-141,775-811,839-910,912-1127,1062`） | Detour `findPath` 凸多边形图 A* + `findStraightPath` 精确 funnel 过 portal + area cost 过滤 + OffMeshLink 分类落盘（`DetourNavMeshQuery.cpp:70-80,1575,2535`；`DetourNavMeshBuilder.cpp:242,279`） | 代差2代+ | 无 NavArea 代价 → 表达不了"沼泽慢、道路快、危险区高代价"；无 off-mesh link → 跳跃/攀爬/传送不可寻路；贪心拉直在凹陷处贴墙 | P0 |
| M71 | 导航 · 动态避障与群体 | 采样式 ORCA：候选扇（偏好 + 32 角 × 2 速度 + 停止）按最近接近时间窗打分，可行解优先（`NavigationModule.cpp:1131-1206,1208-1295`） | dtCrowd 八步流水（路径/邻近/下一目标/转向/避障/移动/走廊/OffMesh 动画）+ `dtObstacleAvoidanceQuery` 采样 RVO（含障碍线段预处理与 penalty 积分）（`DetourCrowd.cpp:1219-1231,1235,1316,1432,1533,1587,1666,1691`；`DetourObstacleAvoidance.cpp:282,323`） | 明显落后 | 只考虑 agent 间圆-圆，不含墙体/边界段约束 → 贴墙群体易抖、穿角；无 corridor 复用/局部重规划/off-mesh 相位；O(N²) 全对全 vs 邻居网格 | P1 |
| M72 | AI · StateTree | 扁平 state 数组 + 单链转移；4 种触发（OnTick/Completed/Failed/Event）、优先级 + 授权序、per-transition 延迟；**无层级、无 GlobalTask、无 Evaluator/Consideration、无 sleep tick**（`IAI.h:271-281,343-368`；`AIModule.cpp:629-737`） | 层级状态帧栈 + 全局任务与 Evaluator + 任务/转移分阶段 tick + 可调度睡眠 tick（`StateTreeExecutionContext.cpp:199-272,1394,1412,1429,2556,2797,3181,3847,4314,5088`；`StateTree.cpp:213-220,734-758`） | 代差2代+ | 无层级 → 无法表达"战斗/巡逻共用子状态与退出恢复"；无 Evaluator → 无平滑加权决策；每帧无条件全量 tick → 上百 AI 时 CPU 线性上涨，且每 tick 一次 stable_sort + vector 分配 | P1 |
| M73 | AI · BehaviorTree | 扁平节点数组递归（Selector/Sequence/Parallel/Inverter/Cooldown/BlackboardCheck/Task）+ 节点预算 + 深度上限（`IAI.h:384-400`；`AIModule.cpp:76-79,849-985`） | BTCompositeNode 中止策略（LowerPriority/Self/Both）+ `UBTDecorator::ConditionalFlowAbort` + BTService 周期服务（`BTCompositeNode.cpp:235-308,690`；`BTDecorator.cpp:12-15,88-106`） | 明显落后 | 缺 ObserverAborts → "正在追 A 时看见 B 立刻中断"只能轮询重评估根节点，延迟与 CPU 都不可接受；缺 Service → 周期感知/黑板刷新无处安放 | P1 |
| M74 | AI · 感知系统 | 单全局配置 + 逐候选线性扫描 + 可选遮挡回调；记忆按 entity key 有序 + 线性衰减（`IAI.h:446-453`；`AIModule.cpp:1013-1050,1052-1115,1117-1153`） | 多感官可配（Sight/Hearing/Damage/Prediction/Team/Touch）+ 每 listener 独立配置 + 查询重要性排序与时间切片 + 阵营归属（`AISense_Sight.cpp:145-147,160-172`） | 明显落后 | 无团队/阵营 → 友军免伤免警无法表达；无 damage/prediction 感官 → 受击后无法进入警觉；全同步 trace → N×M 射线同帧爆开 | P2 |
| M75 | AI · EQS | 单一硬编码方形网格生成器 + 固定两项加权（0.6 距离 + 0.4 邻近），候选上限 4096（`IAI.h:489-505`；`AIModule.cpp:82-85,1205-1212`） | Generator/Test/Context 可组合 + 多 Test 归一化加权 + 异步时间切片（`EnvQueryInstance.cpp:289,314,587`；`EnvQueryManager.cpp:182-183,434-446`） | 代差2代+ | 只能问"方形网格里哪点离目标合适"；无法表达"掩体后 + 可见敌人 + 不在队友火线"，AI 走位表现上限被 API 形状锁死 | P2 |
| M76 | Ability · 属性聚合与 ExecutionCalculation | Override 短路 + Add 求和 + Multiply 逐项 `(1+m)` 连乘再 Clamp；两层 Base/Current；无标签资格、无 Execution 公式、无 Snapshot（`AbilityModule.cpp:84-91,694-777,740-747,764-767`） | 六通道聚合 `((Base+Additive)*Multiplicitive/Division*CompoundMultiply)+AddFinal` + Override 短路 + per-mod 标签资格 + Execution 捕获属性快照（`GameplayEffectAggregator.cpp:62-98`；`GameplayEffectExecutionCalculation.cpp:16-41,107`） | 明显落后 | 缺 Division/AddFinal/MultiplyCompound 与标签资格 → "同一 buff 对不同阵营/状态生效不同"表达不了；缺 Execution → 伤害公式只能外挂，预测与 Reconcile 无从谈起 | P1 |
| M77 | Ability · 预测与回滚 | **无**。全模块无 prediction key / 客户端权威 / 回滚；`TryActivate` 直接改 `BaseValue`（`AbilityModule.cpp:1049-1130`） | FPredictionKey 环形缓冲 + 服务器 ack + 过期 key 行为策略（CaughtUp/Reject/Drop）+ 依赖链行为 + AbilityTask 异步链 + TargetActor 确认（`GameplayPrediction.cpp:20-32`） | 代差2代+ | 当前只能单机/权威服务器；一旦联机，Ability 全程重写（预测窗口、属性回滚、cue 本地先行）——**最贵的一次性架构债** | P1 |
| M78 | Input · EnhancedInput 对标 | 上下文优先级重算 + 每键消费 rank + 5 种触发器 + 修饰器链 + 逐分量取绝对值较大者折叠（`InputModule.cpp:15-17,163-216,244-392,570-607,703-715,789-799`） | Chorded Action + Combo 序列触发器 + mapping 级 `bConsumeInput` + 每轴死区/曲线 + 逐 action 独立优先级（`InputTriggers.cpp:338-350,440`；`InputAction.h:96`；`EnhancedPlayerInput.cpp:654`） | 局部落后 | 缺 Chord/Combo → "Shift+左键""三段连招"只能写进宿主；消费粒度是"整个 context"而非"单个 mapping"；W+S 同按归零而非轴向合成 | P2 |
| M79 | Camera 对标 GameplayCameras | rig 权重栈累进 + 3 条缓动曲线 + 非对称弹簧臂（命中即缩、线性回伸）+ 整数哈希值噪声抖动（`CameraModule.cpp:111-137,140-185,381-440,563-605`） | Camera Rig 节点图 + BlendStack + CollisionPush 用 IIR/CriticalDamper/AccelDecel 分别阻尼 push 与 pull + 异步 trace（`CollisionPushCameraNode.cpp:62-63,113-118,287,413,443-470`；`CriticalDamperValueInterpolator.h`；`IIRValueInterpolator.h`） | 明显落后 | 线性回伸在拐角是可见的"弹回"，UE 用临界阻尼让回弹速度连续可调；无节点图 → 复合运镜只能宿主手工串 | P2 |
| M80 | Sequencer 对标 MovieScene | 绝对时间单时钟 + 每轨二分求段 + Catmull-Rom/Step/Linear + 四元数 slerp 半球修正 + 半开窗事件窗口与 loop 双窗 + CameraCut"最后一次切镜"（`SequencerModule.cpp:13-16,61-83,139-231,655-704,876-899`） | 编译期预编译 Evaluation Template + 层级分段树 + Blending Accumulator 令牌栈 + SubSequence 嵌套与 TimeWarp + CameraCut 绑定解析（`MovieSceneCompiledDataManager.cpp:859,920,949-961,1006,1209,1646`；`MovieSceneBlendingAccumulator.cpp:13-41`；`MovieSceneSubSection.cpp:181-204,260`） | 明显落后 | 无预编译 → 长序列（数百轨）每帧成本随轨数线性上涨；无 blend 令牌栈 → 多播放器只能"后槽覆盖"，做不了权重混合过渡；无嵌套子序列 → 过场无法复用 | P2 |
| M81 | GameplayRuntime（定步/消息/定时器） | 固定步累加器 + 每帧步数上限 256 + 帧 Delta 上限 0.25s + 单步顺序 timers→pump→behaviors + 双缓冲消息 + 三代际槽表 + 显式 attach order + 循环定时器 fold-forward 保相位（`GameplayRuntimeModule.cpp:25-27,56-66,409-522,636-679,762-776,811-845`） | 对标物为 GameplayMessageSubsystem + TimerManager；UE 侧无"确定性固定步 + 双缓冲 + 显式注册序"的统一骨架 | 基本对齐 | Maho 少见的"设计上更严"模块：可复现性由 `(fixed step, step count, call sequence)` 三元组保证；差在无复制/无网络权威、无 tag 层级通道路由 | P3 |
| M82 | GameplayTags | FNV-1a 64 位路径哈希即身份 + 有序去重容器 + 父链 walk 匹配（≤64 深）+ 3 种扁平查询表达式（`IGameplayTags.h:11-13,68-85,91-150,156-171`） | 注册表分配 + 重定向/失效标签表 + `FGameplayTagQuery` 完整布尔表达式树（Any/All/None 可嵌套）+ 标签计数 | 局部落后 | 哈希即身份优雅（跨进程一致、无需序列化表），但**改名即断档**且无 redirect；复杂条件需调用方多次调用组合 | P3 |
| M83 | DataTable / 曲线 | 类型化行表 + 名字有序 map + Constant/Linear/CubicHermite + Clamp/Cycle/Linear 外插；JSON 在 DLL 内实现，导出字节确定（`IDataTable.h:19-21,57-67`） | UDataTable + FRealCurve/RichCurve（逐键切线 Auto/Break/User/Smart、加权切线、CompositeCurve）+ CSV/JSON 导入 + 行结构反射校验 + 异步加载 | 局部落后 | Hermite 只用统一切线，做不出"进缓出急"的镜头/伤害曲线；无 schema 校验 → 列错配运行时才暴露 | P3 |
| M84 | GameplaySave | 自实现 SHA-256 + canonical 字节序 + 显式迁移边链（升序取最小 ToVersion）+ 全程 bounds-check 读 + 锁外重放（`GameplaySaveModule.cpp:91-248,437-452,518-612,614-715,723-791,886-978,964-970`） | USaveGame 的 UObject 图序列化 + FArchive CustomVersion + 异步 SaveGameToSlot | 基本对齐 | 完整性校验与"迁移在锁外重放"强于 UE 默认方案；差在无反射式增量序列化、无异步写盘 | P3 |
| M85 | ECS · Archetype 存储 | 16KB 定长 chunk + 精确布局求解 + swap-and-pop 行迁移 + archetype 迁移边缓存 + 查询缓存增量命中 + 列级 `LastWriteFrames` 变更过滤（`ArchetypeStorage.h:41,54-55`；`ArchetypeStorage.cpp:27-28,160-233,596-616,683-720,731-732,871-889,934-949`；`EntityQuery.h:311-317`） | MassEntity 可配置 chunk（1KB..512KB）+ 每 archetype fragment 位集与偏移表 + 查询缓存 + 结构变更走 CommandBuffer（`MassArchetypeData.cpp:18-27`；`MassEntityQuery.cpp:119`） | 局部落后 | 存储层质量相当，`WithChanged<T>` 列级过滤是 Mass 没有的能力；差在 chunk 写死 16KB（大 fragment 场景容量骤降）与无 fragment 位集/archetype 组切分 | P1 |
| M86 | ECS · Observer 与 Processor 依赖编排 | **无**。仅 Archetype 存储 + 查询 + ECB；无 observer、无 processor 阶段、无依赖求解 | FMassObserverManager 增删组件事件派发 + FMassProcessorDependencySolver 依赖图求解与环检测 + 处理阶段（`MassObserverManager.cpp:241,381,398,541`；`MassProcessorDependencySolver.cpp:47-60`） | 代差2代+ | 没有 observer → "加了 FHealth 自动挂血条"只能宿主轮询；没有依赖求解 → 系统执行序靠人工 hardcode，规模化后必踩顺序 bug | P2 |
| M87 | TaskSystem / TaskGraph | per-worker `std::deque` + `std::mutex` + `condition_variable` + 随机受害者窃取；前置/后继完成计数图；`AccessLedger` 按字节区间自动推导前驱（`WorkerPool.cpp:35-46,91-160`；`TaskGraph.cpp:100,342-378`；`AccessLedger.h:2-9,34-40`） | FStallingTaskQueue 无锁队列 ×2 优先级 + 每线程 stall event + 任意线程池 + 具名线程/Pipe + 自动追踪（`TaskGraph.cpp:933-991`；`LockFreeList.h:688`；`TaskGraphInterfaces.h:92`；`Pipe.h`） | 局部落后 | Maho 有 UE 没有的反向能力（声明式访问区间自动推导依赖）；差在窃取路径带互斥锁与条件变量唤醒，>16 worker/亚毫秒任务时窃取侧成串行点，且无优先级分级 | P2 |
| M88 | Asset / 资产容器与异步 IO | 资产=单文件 `.masset`（头含 magic + GUID + 类型 + 依赖边），`ScanContentRoot` 只读头建索引；解码跑在单一 `FThreadedServer("AssetIO")` 线程，经 mailbox 发布；全模块 `LZ4/Zstd/Compress/Chunk/mmap` 零命中（`IAsset.h:23-25,37-41,45-48`；`AssetModule.cpp:18-23,351,367,386,415,441`） | IoStore 容器 + 分块压缩（每块方法/大小 + 逐块偏移表）+ 批量/散射请求与多解压 worker + 加密（`IoChunkEncoding.cpp:21-73`；`IoStore.cpp:230,510,653-681`；`IoDispatcher.cpp:104,185,311,355,371-372`） | 代差2代+ | 单文件 + 单 IO 线程是结构性上限：数千资产=数千次 open/seek，冷启动与流送毛刺无法靠调参消除；无压缩=包体与带宽双输；无批量=随机读放大 | P0 |
| M89 | RHI · PSO 缓存 / 异步队列 / Breadcrumb | `vkCreateGraphicsPipelines` 传 `VK_NULL_HANDLE` 缓存句柄；`VkPipelineCache/AsyncCompute/ComputeQueue/Breadcrumb` 全模块零命中；仅单图形队列（`VulkanResources.cpp:2002`；`VulkanContext.h:183`） | 分块 PSO 缓存 + 预缓存 + 压缩 + 异步计算队列 + RHI Breadcrumb/GPU Crash 数据 + descriptor buffer（`VulkanPipeline.cpp:118-152`；`VulkanChunkedPipelineCache.cpp:771,1024,1181`；`VulkanDevice.h:283-301`；`VulkanDevice.cpp:24-25,435`；`VulkanRHI.cpp:1215,1286,1342`） | 明显落后 | 无 PSO 缓存 → 每次进场景首帧编译尖峰（数十到数百 ms 硬卡顿）；无异步计算 → 后处理/粒子/SSAO 无法与图形并行；无 breadcrumb → GPU hang 只能猜 | P1 |
| M90 | RHI · 显存子分配与碎片治理 | 直接交给 VMA 默认配置（仅加 buffer device address 位），无堆预算、无逐出、无整理（`VulkanContext.cpp:691-701,924`） | FVulkanResourceHeap + FVulkanSubresourceAllocator + FRange + FVulkanEvictable + 主堆占用驱动逐出 + defrag 与尺寸因子 CVar（`VulkanMemory.h:90-107,422,528`；`VulkanMemory.cpp:116-157`） | 局部落后 | VMA 是工业级子分配器，"不崩"没问题；差在无逐出/无整理 → 长时间流送后碎片化与峰值显存不可控，8GB 卡上难稳定跑大世界 | P2 |
| M91 | 接线缺口（脚本绑定） | ScriptBindings 只发布 6 个模块：`KBoundModules = {"World","Input","Physics","UI","Log","Time"}`；Ability/Camera/Sequencer/GameplayTags/GameplaySave/DataTable/Navigation/AI/WorldPartition/GameplayRuntime/Asset 全部未绑定（`ScriptBindingsModule.cpp:66,350-359`） | 蓝图/反射自动暴露全部 UCLASS/UFUNCTION，GAS/EnhancedInput/Cameras/Sequencer 均有编辑器与调试可视化一等公民支持 | 明显落后 | 这些机制只能 C++ 侧驱动，策划/TA 无法用脚本编排战斗与过场 → **机制做完了也"用不起来"**；内容生产成本极高 | P1 |
| M92 | 跨模块 · 确定性与可重放 | 全链路确定性：物理是 `(State,Input,Config)` 纯函数且断言两次 120 步 memcmp==0；VFX 用 SplitMix32 按 seed 逐粒子可复现；动画采样是 `(keys,time)` 纯函数；定步骨架三元组可重现（`IPhysics.h:304`；`VFXModule.cpp`；`AnimationTypes.h:636-725`；`GameplayRuntimeModule.cpp:25-27`） | Chaos/CMC 面向网络预测与并行求解，浮点结果不保证跨平台位一致；Niagara GPU 模拟非位确定 | 架构反超 | 为回归测试、录像回放、锁步校验提供 UE 拿不到的能力；但这是"可测性优势"而非"画面/性能优势"，不能抵消上面的能力缺口 | P3 |

---

## 1.5 红黑榜解读：五张必须背下来的清单

### 清单 A — 17 项 P0（不做就无法验收）

| 类别 | 编号 | 一句话 |
|---|---|---|
| 阴影/GI/AA 主线 | M01 M02 M04 M05 M10 M12 | 局域光完全不投影；多光源网格建了不接；GI/反射零件未接线；抗锯齿无时序 |
| 虚拟几何 | M25 | 只能表达不透明静态硬表面 |
| 自然系统 | M33 | 地形零碰撞（可玩性阻断） |
| 物理 | M38 M39 M41 | 无 GJK/EPA、无 TOI、无刚体 |
| 动画/VFX/音频 | M46 M52 M56 | 无 GPU 蒙皮、全 CPU 粒子、无音频设备 |
| 导航 | M69 M70 | 单高度数据模型、无凸多边形与代价 |
| 资产 | M88 | 单文件 + 单线程 + 零压缩 |

### 清单 B — "零件齐全、装配缺失"（零新算法即可拿收益）

| 编号 | 已有零件 | 缺的那一步 | 预期收益 |
|---|---|---|---|
| M05 | 16×9×24 froxel + 32 槽位 + 原子头（每帧在跑） | 把 binding 接进着色器，96 次循环换成"读本格 header 遍历本格 count" | 室内像素着色成本降约一个数量级；96 静默丢失消失 |
| M10 | SurfaceCache 全套（卡片/atlas/SH/1-bounce/时域） | 在 MeshFeature 里调用 `GetSurfaceCache()` 并替换半球常量 | 色彩渗透、角落变暗、天花板反光——"次世代感"主体 |
| M11 | 水面 20 步 SSR + 天空 cube 回退 | 抽成公共 SSR，加粗糙度淡出与屏幕边界置信度 | 湿地面/玻璃/金属首次有可信反射 |
| M20 | v3 页载荷 + `DecodeSinglePageV3` + BC 编解码 | 流式路径改读 `DiskBytes` 并存 `GpuBytes` 预算 | 读盘/VRAM 立即回到设计目标（省 2–4 倍） |
| M29 | `MipLevelAniso2D` + 手写两级 trilinear | 每个 mip 上补多 tap | 掠射角地面不再糊化 |
| M91 | 11 个机制模块（Ability/Camera/Sequencer/Nav/AI/WP…） | 扩充 `KBoundModules` 并补绑定 | 机制投入终于能被内容侧消费 |

### 清单 C — 不可 retrofit（现在不改，以后改不动）

| 编号 | 结构性缺陷 | 为什么不可逆 |
|---|---|---|
| M69/M70 | 每格单高度（2.5D） | 一旦有桥/多层室内/挑檐内容产出，"下层不可达"就写进了烘焙数据；改多 span 需要重烘全部 tile 并重做查询与过滤 |
| M88 | 单文件 + 单 IO 线程 + 零压缩 | 内容量一上来就是 open/seek 次数与带宽的死路；容器格式一旦被工具链与热更依赖，迁移成本指数上升 |
| M77 | Ability 无预测/回滚缝 | 联机化会重写属性求值核心路径，届时所有 effect/ability 资产都要重新验证 |
| M46 | 无上一帧蒙皮缓存契约 | TSR/MotionVector 一旦按"整骨近似"调好，后续换真蒙皮要重调全部时序参数 |
| M33 | 地形无碰撞表示 | 角色/植被/载具/水全部建立在地形查询之上，越晚补，越多系统要改接口 |

### 清单 D — 明确"不要学 UE"（详见第 5 章）

UObject/GC、反射驱动的资产与脚本暴露、跨插件静态库依赖、把确定性让位给并行求解、把 UI 改成必须带编辑器的保留树、把 TaskGraph 依赖交给人手写。

### 清单 E — 已落地、禁止误报为缺失（防止返工单写错）

单分母 Cluster-LOD cut 的划分性证明（`IGPUDriven.h:254-296`）；4-wide 节点层 + GPU/CPU 双遍历；64-bit atomicMax SW 光栅 + VisBuffer64 + EmitDepthTargets；两相 HZB；材质 tile binning + 2×2 quad 复用；v3 压缩载荷与 BC1/BC5/YCoCg 编解码；多层页表（UE 15-bit 布局）+ 4096 反馈环 + epoch 门控 + 二分堆 LRU + 根页钉住；RVT 原生烘焙与三条预算通道；三 LUT 大气（含臭氧）+ 解析高度雾 + Froxel；Beer-Powder + 三阶多散射 + 4×4 Bayer 重投影 + CloudShadowMap；CDLOD 无裂缝 morph + 8 层 Height-Lerp + triplanar + tile min/max 金字塔；Gerstner Jacobian 钳制 + Vlachos flow + Beer-Lambert + 焦散 + 岸线 SDF 泡沫；GPU 放置 + 弹性交互压弯场 + VisBuffer 路由；Bridson 分层散布 + 离线资产烘焙；Landscape 默认层数本来就是 8（与 Maho 同级）。

---

# 第 2 章 最突出的 10 项"算法天花板差距"深度剖析

> 本章只讲"为什么画面/手感不一样"与"怎么用 Maho 已有底座低成本跃迁"。所有证据行号见第 3 章账本。
> **共同结论先行**：这 10 项里，**7 项的差距不是"没有零件"，而是"零件没装"或"只装了一半"**。真正需要从零造轮子的只有：VSM 的 page marking / receiver mask、TSR、Lumen 的屏幕探针与辐射缓存、Recast 的区域划分与凸多边形、Niagara 的 GPU 管线、音频设备后端、UI 的文本整形。

---

## 2.1 CSM → Virtual Shadow Maps：从"四张固定贴图"到"虚拟地址空间 + 按需页"

### 2.1.1 Maho 现行：一套写得很严谨的 2010 年代方案

Maho 的级联阴影其实是**三份独立实现**，公式相同、代码各写一遍：

1. `Plugins/GameEngine/WorldFX/Atmosphere/Private/AtmosphereMath.h:288-429`（`ComputeCsmCascades`）——权威实现，含 log-linear 分割与光空间整纹素吸附；
2. `Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp:331-585`（`BuildCascadeMatrix` / `ComputeSunCascades`）——默认游戏实际使用的版本，注释自述"这些是同一套公式的重写，因为本特性不能链接 Atmosphere.Interfaces"（`:333-339`）；
3. `Plugins/GPUDriven/Private/GPUDrivenShaders.h:1359-1439`（`GDShadowFactor`）——着色端采样，第三份 Poisson 盘。

**分割与吸附（这部分质量不低）**

- 静态上限 4 级：`KCsMaxCascades = 4`（`IAtmosphere.h:75`），`FCsmConfig::CascadeCount = 4`（`:216`）。
- log-linear 分割：`Splits[i] = λ·(Near·(Max/Near)^(i/N)) + (1-λ)·(Near + (Max-Near)·i/N)`，λ 默认 **0.72**（`AtmosphereMath.h:329-341`；`IAtmosphere.h:219-220`）。
- 每级包围球半径构造正交投影：`Radius = max(|Corner - Center|)`，`MakeOrtho(Radius, Radius, 0.05, EyeDistance+Radius+1)`（`AtmosphereMath.h:371-409`）。
- **整纹素吸附**：`WorldTexelSize = 2R/Resolution`，`SnappedX = floor(CenterLight.X / WorldTexelSize + 0.5) * WorldTexelSize`（`:387-402`）。这一段比多数商业引擎严谨：先用量测用的纯旋转矩阵取光空间中心，再用转置（正交矩阵的逆）把吸附后的 `(x,y)` 变换回世界空间，而不是直接量测矩阵的平移分量。

**过滤（这是最弱的一环）**

- 固定 9-tap Poisson 盘，半径**硬编码** `1.5 / Resolution`（`IAtmosphere.h:924-925`），采样偏移 `KATMOSPHERE_POISSON_9[Tap] * Radius`（`:929`）。
- 深度比较是**二值**：`Sum += (Ndc.z <= Stored + 1.0e-4) ? 1.0 : 0.0`（`:933`），再 `/9.0`。
- 后果：**滤波核宽度恒等于 1.5 个阴影 texel，与距离、与半影角无关**。cascade 0 的 texel ≈3cm，cascade 3 的 texel ≈35cm，同一根柱子的阴影在级联切换处宽度突变 10 倍；而物理正确的半影宽度应随"遮挡物到接收面距离"增长——这里完全没有这个自由度。
- 法线偏移形式是对的：`Slope = 1 + 2(1-|N·L|)`，`WorldPos + N·Texel·Slope`（`:901-906`）。但 GPUDriven 侧是常量式 `NormalOffset = 0.04 + 0.06*cascade`（米）+ `8.0e-4` 归一化深度偏置（`GPUDrivenShaders.h:1401,1437`）——**两套偏移策略不一致，同一遮挡物在不同 pass 上的接触点会错开**。

**图集与成本模型**

- 生产路径：`KCsmAtlasFormat = D32_SFloat`，`KCsmCascadeResolution = 1024`，4 级，图集 2048²（`IRenderKit.h:77-86`；描述符 `RenderKitModule.cpp:165-180`；每帧清图集 `:1992-2020`）。
- 潜在隐患：Atmosphere 自建 fallback 图集声明为 `ERHIFormat::R8_UNorm` + `DepthStencilAttachment`（`AtmosphereModule.cpp:582-592`）。默认路径不走它，但**任何只装 Atmosphere 的宿主会拿到一张 8-bit 深度图**（256 个深度层，cascade 3 上直接出现深度阶梯）。
- 每帧无条件为每个级联提交深度视图（`MeshFeatureModule.cpp:1692-1760`）：**没有可见性裁剪、没有缓存、没有老化**。4×1024² D32 = 16MB 深度写入/帧，与场景是否静止、可见集多大完全无关。

### 2.1.2 UE 5.6：VSM 的六件套

**(a) 虚拟地址空间与页表**

`VirtualShadowMapArray.h:66-73`：`PageSize = 128`、`Level0DimPagesXY = 128`（→ 16k×16k 虚拟分辨率）、`NumHZBLevels = Log2PageSize`（7）。页表是带 mip 链的 `R32_UINT` 纹理，行列压缩由 `PageTableRowShift/Mask` 描述（`VirtualShadowMapArray.cpp:1928-1935`），分配在 `BuildPageAllocations`（`:1804-2020`），实际创建 `PageTableRDG` / `PageFlagsRDG` / `PageReceiverMasksRDG` 三张表（`:2006-2016,2328-2333`）。

**(b) 方向光 clipmap：17 级，而不是 4 级**

`VirtualShadowMapClipmap.cpp:43-58`：`FirstLevel = 6`、`LastLevel = 22` → `LevelCount = 17`（`:306`）。每级一次 `Allocate(false, LevelCount)`（`:312`），每级独立 `FReversedZOrthoMatrix(HalfLevelDim, HalfLevelDim, ZScale, ZOffset)`（`:440-447`），中心按**每级自己的页尺寸**对齐（`:350-377`）。

> 最直观的代差数字：**17 级 vs 4 级**；16k² 虚拟分辨率按需分配物理页 vs 4×1024² 全额常驻。

**(c) Page Marking：从可见像素反投影标记虚拟页**

`VirtualShadowMapPageMarking.usf:87-142`（`MarkPage`）：世界→阴影 UV（`:96-97`）→ 精确锥体裁剪后再 XY 包含测试（`:99-107`）→ `VirtualAddress = ShadowUVz.xy * CalcLevelDimsTexels(MipLevel)`，`PageAddress = VirtualAddress >> VSM_LOG2_PAGE_SIZE`（`:111-114`）→ 标记 `VSM_FLAG_ALLOCATED | VSM_FLAG_DETAIL_GEOMETRY`（`:109`）→ **page dilation** 向 ±offset 各再标一次防边缘漏页（`:125-141`）。

`MarkPageClipmap`（`:144-158`）用 `GetBiasedClipmapLevel` 从**距离的 log2** 选级，而不是从深度平面选——这是 clipmap 语义的核心。

**(d) Receiver Mask：2×2 个 8×8 位掩码**

`MarkPageReceiverMask`（`:76-84`）对每页维护 `OutPageReceiverMasks[addr*2 + MaskQuadrant]`，`InterlockedOr(..., 1u << (y*4+x))`。查询侧 `GatherReceiverMask`（`PageOverlap.ush:69-72`）按 HZB 级 gather 16 位；`OverlapsAnyValidPage`（`:146-196`）先按页矩形判断有效页（`:153`），再在 `bEnableReceiverMasks` 时把屏幕矩形右移 `VSM_LOG2_PAGE_SIZE-1` 得掩码矩形（`:174,184`），取 8×8 掩码 `IntersectMask8x8`（`:188-189`）——**只有当这一页真的被本屏幕矩形覆盖时才算"重叠"**。

`VirtualShadowMapProjectionCommon.ush:57-66` 的 `VirtualShadowMapGetMipLevelLocalFromReceiver` 正是消费此掩码决定局域光采样哪一级 mip——**没有 receiver mask，VSM 在局域光上就无法正确降 mip**，等于没有虚拟化。

**(e) SMRT：软阴影的算法本体**

`VirtualShadowMapSMRTTemplate.ush:26-137`：
- 指数步：`SampleTime = Pow2(TimeScale*i + TimeBias)`，`TimeScale = -1/NumSteps`（`:41-55`）→ 近端密、远端疏的锥形步进；
- 维护 `DepthHistory/DepthHistoryTime/DepthSlope`（`:36-39`），首次命中做常规深度比较（`:68-79`），之后用**斜率外推**预测参考深度：`DepthForComparison = DepthSlope*ΔTime + DepthHistory`（`:97-102`）；
- 相对容差防萤火虫：`CompareTolerance = |ΔReferenceDepth| * 1.05`，命中判据 `|DepthDiff + 0.5*Tol| < 0.5*Tol`（`:85-120`）；斜率被 clamp 到 `±Sample.ExtrapolateSlope`（`:108-110`）。
- 配套 `VirtualShadowMapScreenRayTrace.ush:12-61`：先用屏幕深度做 4 步短射线（`SCREEN_RAY_SAMPLES=4`），找到"已进入遮挡体"的位置就返回 `RayLength * max(0, SampleTime - 1.5*Step)` 作为 SMRT 起点（`:52`），把昂贵的锥步缩到最短。

**(f) 页缓存：static/dynamic 双池**

`VirtualShadowMapCacheManager.cpp`：`GVSMMaxPageAgeSinceLastRequest = 1000`（`:82-88`）、`CVarFramesStaticThreshold`（`:97-108`）；`UpdateCachePrimitiveAsDynamic`（`:1589-1666`）在图元失效后计龄，`InvalidationAge > FramesStaticThreshold` 就翻成 static（`:1632-1633`），并以 `VSM_INVALIDATION_PAYLOAD_FLAG_FORCE_STATIC` 回写（`:1646-1650`）；失效分 Added/Updated/Removed 三类（`:528-548`）；GPU 侧只失效相交页（`ProcessInvalidations` `:1671-1805`）。页池 LRU 与 static 页合并见 `VirtualShadowMapArray.cpp:1282-1300,1376-1406`。

### 2.1.3 差距的算法本质：三个"不是分辨率"的问题

**判定：代差 2 代+。** 理由不是"分辨率低"，而是三项机制缺失，每项单独构成一代：

1. **没有虚拟化**：Maho 是"固定 4 张 1024² 常驻"，UE 是"16k² 虚拟地址按需映射到物理页"。前者成本与内容无关，后者成本与**可见内容**成正比——这是 VSM 存在的全部理由。
2. **没有接收者信息（receiver mask）**：PCF 只知道"往哪个 texel 采"，不知道"这一页有没有被当前像素覆盖"，因此既无法安全降 mip，也无法做局域光阴影。
3. **没有射线式查询（SMRT）**：Maho 是"取 9 个深度值做二值比较"，UE 是"沿光线做带深度历史的锥步"。前者只能出硬边，后者才可能出半影。

**画面上的直接后果**：柱脚/栏杆/树叶的阴影是"投影贴纸"而非"逐渐变软的光照过渡"；级联接缝处阴影宽度跳变 10 倍（3cm→35cm texel），移动镜头时能看到阴影"变胖/变瘦"；所有点光/聚光灯完全不投影；远景阴影在 400m 处截断（`FCsmConfig::MaxShadowDistance = 400`，`IAtmosphere.h:222`），远山/城堡无阴影。

**性能上的双向后果**：阴影成本恒定满额（16MB 深度写/帧），即使画面完全静止；被遮挡物体也在画阴影。反过来，**局域光完全不投影反而省下大量成本**——所以补 M02 时会先看到性能下降，必须与页缓存一起做，否则得不偿失。

### 2.1.4 低成本跃迁：7 步，其中 3 步有现成底座

Maho 已有三块底座：VT 页表、VoxelSDF clipmap、VisBuffer/NanoMesh GPUDriven。逐项对账：

| 步骤 | UE 依据 | Maho 现状 | 复用策略 | 工程量 | 依赖 |
|---|---|---|---|---|---|
| **S1 阴影虚拟页表** | 128 页 × 128 texel、页表带 mip 链（`VirtualShadowMapArray.h:66-73`；`VirtualShadowMapArray.cpp:1928-1935`） | VT 已有位压缩页表 `PhysTileX:12/PhysTileY:12/ResidentMip:7/Valid:1`、mip 链、GLSL 解码、LRU 迟滞、GPU 页表光栅化（`IVirtualTexture.h:236-332,761-774,1393-1612,725-796`） | **复制页表管理器，换页分配策略**（材质页按 LRU，阴影页按"页年龄 + static 提升"）；新增 `FShadowPageTableType` 而不改原页表语义 | 中 | 无 |
| **S2 方向光 clipmap** | 17 级、log2(距离) 选级、每级 ReversedZOrtho、按级 texel 对齐（`VirtualShadowMapClipmap.cpp:43-58,306,325-377,440-447`） | VoxelSDF 已有 4（可配 6）级 clipmap，半径 16/64/256/1024m，wrap anchor + 双重 fract 环形滚动，区分 scroll vs full recapture（`IVoxelSDF.h:1865,1962-1978,2196-2380`） | 借用**级数/半径/滚动/环形寻址/index 级失效**的调度骨架；重写"每级一个正交矩阵 + 按 log2 距离选级"（2D 页空间，非 3D 世界环） | 中 | S1 |
| **S3 Page Marking** | 反投影 + 页地址 + dilation（`PageMarking.usf:87-158`） | VisBuffer resolve 已能重建世界位置（`GPUDrivenShaders.h:2283-2660`） | **纯着色器新增**；数据源现成 | 小 | S1 S2 |
| **S4 HZB 页剔除** | `SetupPageHZBRect` 把整页对齐 4×4 块做一次比较（`PageOverlap.ush:200-240`） | `Hzb.h` 已是保守 MIN + 16bit 量化方向契约 + 奇偶 clamp-to-edge + 自适应选级（`Hzb.h:9-32,80-100,148-211,278-298`），且 `IsOccluded` 在实例级已工作（`:223-272`） | **把"实例级矩形"降到"页级矩形"**，HZB 级选对齐 4×4 块；工程量最小、收益最大 | 小 | S1 S2 |
| **S5 Receiver Mask** | 每页 4 个 uint（2×2 × 8×8 bit）+ `IntersectMask8x8`（`PageMarking.usf:76-84`；`PageOverlap.ush:69-72,146-196`） | 无 | 纯新增；**这是局域光阴影的前置条件** | 小 | S3 |
| **S6 静态/动态页缓存** | 页年龄 + 阈值提升 + GPU 失效队列 + static 页合并（`CacheManager.cpp:82-108,1589-1666,1671-1805`） | 无（每帧全量重画） | 先做简版：页年龄 + 阈值提升 + CPU 侧按图元包围盒收集失效；GPU 队列二期 | 中大 | S1 S3 |
| **S7 SMRT 软阴影** | 锥步 + 深度历史斜率外推 + 屏幕射线预判（`SMRTTemplate.ush:26-137`；`ScreenRayTrace.ush:12-61`） | 有 256 步球体步进 SDF 追踪与 9 锥 AO，但只用于 AO（`IVoxelSDF.h:332,3430-3460,374-392`） | 算法本体是**纯着色器逻辑**；Maho 无 HLSL 模板机制，展开为 GLSL 函数或三次内联 | 中 | S5 |
| （可选）VSM 页表剔除 | `NaniteClusterCulling` 用 VSM 页表剔除 cluster | 无 | 在 SW 剔除里加"该 cluster 覆盖的阴影页是否驻留"判据，避免为不可见阴影画几何 | 中 | S1 S2 |

**推荐落地顺序与里程碑**：

- **里程碑 V1（S1+S2+S3+S4）**：方向光阴影从"4 级固定"变成"按需页 + HZB 页剔除"。验收：静止画面下阴影页分配数 < 常驻上限的 30%；相机平移时页复用率 > 80%；视觉上远景阴影不再 400m 截断。
- **里程碑 V2（S5）**：局域光首次投影。验收：室内 64 灯场景，点光/聚光灯均有接触阴影；shadow map 采样 mip 随距离正确下降；无 receiver mask 泄露（页边缘无 1px 亮边）。
- **里程碑 V3（S6）**：静止画面阴影成本趋零。验收：相机静止 60 帧后，阴影 pass GPU 时间下降 > 70%；移动物体只触发相交页失效。
- **里程碑 V4（S7）**：软阴影。验收：柱脚半影宽度随遮挡距离单调增长；无萤火虫（连续 300 帧无单像素闪烁）；级联/clipmap 切换处阴影宽度无跳变。

**必须警惕的两个坑**：

1. **只做页表不做缓存，等于只拿到 VSM 一半收益**。页表解决"分辨率按需"，缓存解决"时间上不重复"。两者缺一，帧率仍会被静态场景吃满。
2. **receiver mask 与 SMRT 的耦合**。若先做 SMRT 后做 receiver mask，mip 选择仍是错的，软阴影会在页边界出现"半影被截断"。顺序不能颠倒。

---

## 2.2 FXAA → TSR/TAA：从"抹平锯齿"到"时间维度重建"

### 2.2.1 Maho 现状：一个忠于原版、但天花板很低的 FXAA

`IPostProcess.h:628-735`：
- 亮度从 alpha 通道取（`texture(Source, Uv).a`，`:644`），tone map pass 预先写入——省一次亮度计算，是个聪明设计；
- 3×3 邻域 + 二阶导数定向（`:677-682`）；
- 切向端点搜索 12 步（`KPP_FXAA_SEARCH_STEPS = 12`，`:640`，循环 `:700-718`）；
- 亚像素项 `Subpixel = clamp(|LumaAvg-LumaM|/Range)` 平方后 ×0.75 ×0.5（`:725-732`）；
- 绝对 + 相对双阈值（`:666-670`）。

实现质量在 FXAA 里属上乘。但 FXAA 的上限就在那里：**它不知道时间，也不产生新信息**。

**完全缺失的时序能力**：无 TAA/TSR（全仓无相关符号）；无 jitter、无速度缓冲、无历史、无重投影、无 disocclusion。`RDGBuilder.h:47` 是唯一提到 TAA 的地方，且是"一个加 SSAO history 或 TAA ping-pong 的 feature 会静默丢失"这样的假设语气。

**默认游戏走的还是更弱的一条路**：`RenderKitModule.cpp:250-440`——12-tap 双环泛光 + 软膝（`:320-321`），**不是** 5 级金字塔；一个简化 FXAA（`:328-352`），注释明确说"why not the full FXAA 3.11 text: that implementation reads luma out of ALPHA"（`:328`）——因为 RenderKit 的 HDR 目标 alpha 被占用，所以退回自实现一版；色调映射复用 `KPostProcessMathGlsl` 文本（`:404,1350-1355`）保证曲线一致。

也就是说：**PostProcess 插件写得很好，但默认游戏用的是它的子集 + 一段重复实现的 FXAA。** 又一处"零件齐全但装配不到位"。

### 2.2.2 UE 5.6：TSR 是一条五 pass 流水线 + 一个小型卷积网络

`TemporalSuperResolution.cpp:1396-1400`：`DecimateHistory → RejectShading → SpatialAntiAliasing → UpdateHistory → ResolveHistory`。

- 历史 16 帧（`r.TSR.History.SampleCount = 16.0`，`:43-47`），历史可用 R11G11B10 省带宽（`:62-69`）；
- **速度加权钳制**（抗拖影核心）：`WeightClampingSampleCount = 4.0`（`:285-292`）+ `WeightClampingPixelSpeed = 1.0`（`:300-303`），`InputToHistoryFactor` / `InvWeightClampingPixelSpeed` 传入 UpdateHistory（`:1191-1194`）；
- **着色拒绝三件套**：`ShadingRejection.SampleCount = 2`（`:121-128`）、Flickering 检测（`:130-160`，Period 2 帧、`MaxParallaxVelocity` 10px、`TileOverscan` 3）、`RejectionAntiAliasingQuality = 3`（`:209-213`）；
- **重投影场**（reprojection field）处理细薄几何：`:265-283`，`AntiAliasPixelSpeed = 0.125`；
- **薄几何检测**：`TSRDetectThinGeometryCS`（`:979-1050`）+ `TSRMeasureThinGeometryCoverage`（`:1588-1600`）+ 覆盖率边缘重投影（`:316-320`）；
- **卷积网络**：`FTSRConvolutionNetworkShader`（`:583-680`）+ `TSRConvolutionNetwork.ush`（45KB）——TSR 比 TAA 清晰的根因；
- 深度速度分析：`TSRDepthVelocityAnalysis.ush`（20KB）做 disocclusion；
- 可选异步计算分流（`:1676-1686`）。

### 2.2.3 为什么这是 P0：它是唯一"所有像素都受益"的模块

FXAA 的上限是"把锯齿抹平一点"，代价是细节丢失 + 高光闪烁无法解决；TSR 的上限是"1080p 内部渲染 → 4K 输出，同时比原生 4K 更少闪烁"。当前没有 TAA 的情况下：

- 植被、栏杆、电线在镜头平移时持续爬行；
- 高光（水波、金属边缘）逐帧闪烁，泛光会把这个闪烁放大成"呼吸"；
- 想做升采样省性能也没有路径（FXAA 不产生信息）。

### 2.2.4 低成本跃迁：先做正确的 TAA，别一上来复刻 TSR

**明确不建议**：直接复刻 TSR 的卷积网络。那是"最后 10% 清晰度"的投入，而 Maho 现在连"前 90%"都没有。

| 阶段 | 内容 | 参考 | 前置条件 |
|---|---|---|---|
| **T1 速度缓冲** | VisResolve 同时输出 motion vector（当前 resolve 是单 pass，无 prev-view-proj 重投影输出） | 与 TAA 共享同一份数据，运动模糊也依赖它 | 无 |
| **T2 jitter + 历史 + 邻域钳制** | Halton 序列 jitter；历史缓冲；YCoCg 空间邻域 clamp（方差裁剪） | `TSRUpdateHistory.usf` 的 clamp 部分；`TemporalSuperResolution.cpp:285-303` 的速度加权 | T1 |
| **T3 disocclusion** | 深度反投影检验历史样本是否仍可见 | `TSRDepthVelocityAnalysis.ush`；`TSRClosestOccluder.ush` | T2 |
| **T4 着色拒绝（可选）** | 检测"当前帧着色本身不可信"（闪烁/薄几何）并降低历史权重 | `TemporalSuperResolution.cpp:121-198`；`TSRRejectShading.usf` | T2 |
| **T5 升采样** | 低分辨率渲染 + 时序累积 + 空间重建 | TSR 的 SpatialAntiAliasing 思路 | T2 T3 |

**验收指标**：镜头平移时细几何无爬行（连续 120 帧逐像素差异能量下降 > 60%）；高光闪烁消失；1080p 内部渲染输出 4K 时，静态画面锐度不低于原生 1440p；无鬼影（快速移动物体后沿无拖尾超过 2 帧）。

---

## 2.3 常量半球 → Lumen：屏幕探针、辐射缓存与四级追踪阶梯

### 2.3.1 Maho 现状：零件是好的，缺的是"装配图"

**SurfaceCache（相当完整的 Lumen 卡片缓存）**：6 向 mesh card、分辨率梯 16..128、`KSurfaceCardTexelsPerUnit = 64`（`ISurfaceCache.h:102-114`）；卡片长宽比偏置移植自 `LumenMeshCards.cpp:1235-1287`（`ISurfaceCache.h:217-269`，保留 `2500` 距离重分配惩罚）；物理页 128/虚拟页 127/边框 0.5 texel（`:132-147`）；`CardLookup[6]` 逐物体 80B（`:1854-1974`）；`TransformCardObb` 移植自 `MeshCardRepresentation.h:114-141`（`:1756-1806`）；`SqrtAlbedo` 捕获（`:1649-1666`）；L2 SH + `CosThetaAO` 锥裁剪移植自 `SHCommon.ush:291-336`（`:1456-1516,5061-5094`）；时域 `FramesAccumulated/SecondMoment/Kappa`（`:2305-2387`）。

`SurfaceCacheShaders.h`：8×8 卡片 tile relight（`:590-609`）；**真实 1-bounce**（余弦半球多方向 + 逐方向重投影 + 深度门限 + 上一帧辐射图，`:526-587`，方向上限 9）；天光走 `EvaluateSkyShIrradianceAoCone`（`:672-684`）；伪 `BounceFactor` 作为 legacy 保留（`:686-699`）。

**VoxelSDF**：clipmap 默认 4/上限 6，半径 16/64/256/1024/4096/16384m（`IVoxelSDF.h:82,295-299,1856-1865`）；mesh SDF 带 mip 链与"coarsest→finest 提前终止"（`:1589-1810`，`KVoxelSdfMipEarlyOutFactor = 0.25`）；稀疏砖 6³ + 1 texel 边界（`:66-79`）；每步跳过空 brick AABB（`:3197,3430-3460`）；`MaxSteps = 256` 等参数逐条移植 UE（`:331-340`）；9 锥 AO 完整移植（`:366-438,589-630`）。

**但默认场景零 GI**：全仓 `GetSurfaceCache()` / `GetVoxelSDF()` 的调用者只有示例工程与各插件自身的模块注册；`Projects/DefaultGame` **一次都没有**。默认环境光是 `GPUDrivenShaders.h:1467-1475` 的六行常量块，着色时 `mix(GroundSky.x, GroundSky.y, N.y*0.5+0.5)`（`:1897,2141`）。

**这是本审计最重要的单条发现**：Maho 已经有 Lumen 级别的 GI 零件，**但默认游戏的画面里一件都没用上**。

### 2.3.2 UE 5.6：四级追踪阶梯 + 屏幕探针 + 辐射缓存 + 多跳

**(a) 追踪阶梯**：`LumenSoftwareRayTracing.ush:889-895` 的 `ConeTraceLumenScene` 依次 `ConeTraceLumenSceneCards → Heightfields → Voxels`；切换点由 `CalculateVoxelTraceStartDistance` 计算（`:811-825`）。`RayTraceSingleMeshSDF`（`:124-260`）：`MaxSteps = 64`、`MinStepSize = 1/(16·MaxSteps)`、按编码距离自动跨 mip（`:209-217`）、`ExpandSurfaceAmount` 防薄面漏光（`:131,223-229`）、IGN 抖动步进（`:202`）。`RayTraceGlobalDistanceField`（`:775-803`）命中后走 `EvaluateGlobalDistanceFieldHit`（`:649-773`），用 object grid 从命中页取物体列表再逐物体插值卡片——**"global SDF 命中 → 回 mesh card 取辐射度"的桥**。

**(b) Screen Probe Gather**：`GLumenScreenProbeDownsampleFactor = 16`（`:84`）；八面体 8×8（`:68-71`）；质量缩放 clamp 4..16（`:426-429`）；自适应探针比例 0.5（`:52-58`）；时域 `MaxFramesAccumulated = 10`（`:217-220`）、法线阈值 45°（`:231-234`）；空域探针滤波（`:247-250`）；Radiance Cache：4 clipmap、2500m、分布基数 2、48³、32²（`:562-605`）。

**(c) Radiance Cache 插值**：clipmap 选择带边缘淡入 + 抖动（`LumenRadianceCacheInterpolation.ush:154-172`）；**最小插值距离** `MinTraceDistanceBeforeInterpolation = TMin + CellSize·√3`（`:207-208`）——防漏光的关键；三线性权重（`:395-396`）。

**(d) Lumen Reflections**：`MaxRoughnessToTrace`（≈0.6）+ `RoughnessFadeLength = 0.1` + `GGXSamplingBias = 0.1`（`:107-179`）；**辐射缓存粗糙度自适应追踪距离**（精髓）：粗糙度越大 → 追踪越短 → 越早切辐射缓存探针（`:64-95`）；8×8 tile 分类（`:461,750-757`）；时域 + 空域去噪（`:924-983,1019-1090`）；远场切换（`:1188-1189`）。

**(e) Radiosity 多跳**：使命注释直写"indirect lighting gather from the Surface Cache that provides multibounce diffuse"（`LumenRadiosity.cpp:19-23`）；探针间距 4、半球分辨率 4（`:27-41`）；探针平面权重 + 遮蔽（`:59-78`）；时域 4 帧（`:146-149`）；`FLumenRadiosityConvertToSH`（`:510-542`），RGB 分量分开存 atlas。

### 2.3.3 差距账本：哪一件有、哪一件没有

| 零件 | Maho | Lumen 对应 | 差距性质 |
|---|---|---|---|
| Mesh card + atlas | ✅ 完整（含 UE 的长宽比偏置与 OBB 变换） | LumenMeshCards | 基本对齐 |
| 卡片捕获 | ✅ SqrtAlbedo | LumenCardBasePass | 基本对齐 |
| 卡片直接光 | ⚠️ 有 tile relight | LumenSceneDirectLighting | 缺 per-light shadow mask 与 stochastic 采样 |
| 天光 SH + AO 锥 | ✅ 完整 | SHCommon.ush | 基本对齐 |
| 1-bounce | ✅ 半球 gather | Radiosity | 缺探针平面权重/遮蔽、缺多跳迭代 |
| SDF clipmap | ✅ 4–6 级 | GlobalDistanceField | 基本对齐 |
| Mesh SDF | ✅ mip 链 | MeshSDF | 基本对齐 |
| **屏幕探针 gather** | ❌ | LumenScreenProbeGather | **最大缺口** |
| **世界空间辐射缓存** | ❌ | RadianceCache | 同上 |
| **追踪阶梯串联** | ❌ 有零件无调度 | ConeTraceLumenScene | 缺"先卡片后体素"的调度 |
| **时域/空域去噪** | ❌ | Denoiser | 有 4 帧二阶矩，无反射/探针去噪 |
| **接进主视图** | ❌ | — | 默认场景零 GI |

**视觉影响**：暗部只有半球常量 → 室内/洞穴/背光面无色彩渗透，材质"发灰"；没有探针 gather 就没有**屏幕空间高频间接光**（接触阴影、角落变暗、天花板反光），这些是"次世代感"的主要来源；反射只有水面 → 湿地面、大理石、金属全靠假 cubemap，金属材质整体失真，是 PBR 管线最敏感的破功点。

**性能上的反向事实**：当前"没有 GI"意味着**性能上是赚的**。接 GI 必须做好分级（低端走 SurfaceCache-only + 天光 SH，高端才开屏幕探针），否则会直接吃掉帧率预算。

### 2.3.4 低成本跃迁：三步装配线，不做 Lumen 全量

| 阶段 | 内容 | 依赖 | 验收 |
|---|---|---|---|
| **G1 卡片 GI 上线** | 在 MeshFeature 里 `GetSurfaceCache()`，对场景物体建卡 + 每帧 relight；VisResolve 的间接光项用卡片间接着色替换 `GroundSky` 半球常量 | 无（零件全在） | 室内场景暗部出现色彩渗透；背光面无"纯黑"；与常量路径 A/B 可切换 |
| **G2 屏幕探针** | 16px 降采样 + 8×8 八面体探针 + 时域累积 + 空域滤波；追踪走现有 VoxelSDF | G1 | 角落接触变暗、天花板反光出现；探针噪声在 4 帧内收敛；无漏光（薄墙两侧不串色） |
| **G3 反射分级** | 粗糙表面直接切 SurfaceCache 卡片辐射度；光滑表面走 SSR（先抽水面 SSR 成公共实现） | G1 | 湿地面/玻璃有可信反射；粗糙金属不再"塑料"；SSR 缺失区域平滑回退到卡片 |
| **G4 Radiosity 多跳（可选）** | 探针平面权重 + 遮蔽 + SH 转换 | G1 G2 | 二次反弹可见（白墙旁的红色物体把墙染暖） |

**风险与对策**：SurfaceCache 的 1-bounce 读**上一帧**辐射图，首帧与场景切换会闪 → 用 `FramesAccumulated` 预热（字段已存在，`ISurfaceCache.h:2305-2387`）；相机切镜时历史失效 → 探针时域需按 disocclusion 重置。

---

## 2.4 规则网格寻路 → Recast 多边形 NavMesh：一处"算法再好也补不回"的数据模型

### 2.4.1 Maho 现状：每格只有一个高度

`Plugins/Navigation/Private/NavigationModule.cpp`：
- 烘焙是"逐三角形、按 cell 中心采样、**只保留最高面**"：`if (Height > Tile.Height[Index]) { Tile.Height[Index] = Height; Tile.Flags[Index] = 1; }`（`:426-432`）。`FNavTile` 每格一个 `float Height` + 一个 `uint8_t Flags`（`:88-93`）。
- 之后四遍过滤，每遍"读快照、写活 flag"，保证与遍历顺序无关：坡度（`:371-375`）→ 台阶（`|Δh| > MaxStepHeight + run*tan(slope)`，`:437-487`）→ 动态障碍盒盖章（`:489-536`）→ 半径腐蚀（`:538-589`）。
- 增量重建：脏 tile 集合 + 保留原始三角形（`:616-700`）。这一点做得干净。
- 精度细节做对的：`KNavStepSlack`/`KNavEdgeSlack` 浮点松弛（`:79-82`）、对角邻接显式禁切角且要求两个正交格也可走（`:1040-1060`）、外插边界不当作墙以免在 tile 缝刻假墙（`:568-573`）。

**后果**：桥、天桥、多层室内、悬崖挑檐、坡屋顶——**下层永久不可行走**，因为被最高面覆盖。这不是精度问题，是表达能力问题。

### 2.4.2 UE 5.6：Recast 全流水线（运行时走 tile-cache 变体）

1. 体素化 `rcRasterizeTriangles`（`RecastRasterization.cpp:1177,1199,1250`）；
2. 多 span 紧凑高度场 `rcBuildCompactHeightfield`（`Recast.cpp:445`）；
3. 距离场 `rcBuildDistanceField`（`RecastRegion.cpp:956`）；
4. 分水岭区域 `rcBuildRegions`（`:1466`，另有 Monotone `:1083`、Chunky `:1221`）；
5. 轮廓 `rcBuildContours`（`RecastContour.cpp:606`）；
6. 凸多边形 `rcBuildPolyMesh`（`RecastMesh.cpp:904`）；
7. 细节网格 `rcBuildPolyMeshDetail`（`RecastMeshDetail.cpp:955`，`getHeightData:750`、`getTriFlags:940`）。

**运行时不是直接调 `rcBuildContours`**（这点必须说准）：`RecastNavMeshGenerator.cpp:3239` 建紧凑高度场 → `:3273` 腐蚀 → `:3312` 距离场 → `:3290` 层划分 → `DetourTileCacheBuilder.cpp:2847` 建 tile-cache layer → `:863` 轮廓 → `:2201` 凸多边形 → `DetourTileCacheDetail.cpp:925` 细节 → `DetourNavMeshBuilder.cpp:279` 落盘。时间切片入口 `:1922-1924`、`:2584`。

### 2.4.3 差距按影响排序

1. **多 span 缺失 = 多层空间不可达（数据模型级）**。必须先换存储：每列 span 数组 + 区域号。
2. **无区域划分 → 无凸多边形 → 无 portal**。Maho 的路径是"格中心串 → 视线采样贪心拉直"（`PullPath:888-910` + `TestWalkableSegment:839-886`），在 L 形/凹走廊里反复回退（`while (Next > Index+1 && !TestWalkableSegment(...)) --Next;`，`:903-906`），最坏 O(n²) 且绕行质量明显差于 funnel。
3. **无 Off-Mesh Link**：跳跃/攀爬/翻越/传送一律不可寻路（UE：`DetourNavMeshBuilder.cpp:242,279,294-301`）。
4. **无 Area 代价**：步进代价是常量 `CellSize` 或 `CellSize*√2`（`:1062`），只有 tile 优先级。UE 的 `dtQueryFilterData` 有 `m_areaCost[DT_MAX_AREAS]` 与 `lowestAreaCost` 剪枝（`DetourNavMeshQuery.cpp:70-80`）。
5. **无时间切片烘焙**：`RebuildDirtyTiles` 一次同步跑完所有脏 tile（`:683-700`），`BakeTile` 是全格 O(cells²) 的 4 遍扫描。
6. 性能细节：`GScore/CameFrom/Closed` 全是红黑树（`:959-961`），每节点 O(log n) 且三个容器各一次分配；UE 用平坦数组 + 节点池。

### 2.4.4 跃迁路径：先换数据模型，再谈算法

| 阶段 | 内容 | 为什么这个顺序 |
|---|---|---|
| **N1 多 span 列** | `FNavTile` 从 `float Height` 改为 `TArray<FNavSpan>`（y/sm/reg/con 位域可直接照抄 `rcCompactSpan`/`rcCompactCell`）；过滤与 A* 同步改造 | 不做这一步，后面所有算法都无处落地；且一旦内容产出（桥/多层）就回不去 |
| **N2 区域划分** | 两遍 chamfer 距离变换 + 分水岭泛滥 + 小区域合并（`RecastRegion.cpp:956,1466`） | 区域是凸多边形的前置；`rcBuildDistanceField` 也可独立先用于"远离墙体优先"启发式 |
| **N3 轮廓 + 凸多边形** | 轮廓追踪/边合并/简化 + Hertel-Mehlhorn 凸分解（`RecastContour.cpp:606`；`RecastMesh.cpp:904`） | 有了凸多边形，`PullPath/TestWalkableSegment` 可整体删除 |
| **N4 funnel** | apex/left/right 三指针收窄（`DetourNavMeshQuery.cpp:2535`） | 40 行级算法，但输入必须是 portal 序列 |
| **N5 代价 + OffMeshLink** | `dtQueryFilterData` 的 areaCost 查表 + lowestCost 剪枝；off-mesh 连接分类落盘 | 玩法表达力（沼泽/道路/危险区、跳跃/攀爬） |
| **N6 分帧烘焙** | 借用 tile-cache 的分帧状态机形态（`RecastNavMeshGenerator.cpp:1922-1924`） | 大地图编辑与流送必需 |

**验收指标**：桥下/二层楼可分别寻路且路径不互相穿越；同一场景 A* 展开节点数下降 > 50%；路径在 L 形走廊无贴墙抖动；单 tile 重烘 < 2ms 且可分帧。

---

## 2.5 CPU 蒙皮 / CPU 粒子 / 软件混音 → GPU 三件套 + 真实音频后端

> 这三项被用户合并为一条，但它们的失败模式完全不同：蒙皮是"主线程算力墙"，粒子是"规模墙 + 排序墙"，音频是"根本没有输出设备"。因此分开讲，共用一条结论：**三者都是"基础设施缺失"，不是"效果参数不足"**。

### 2.5.1 GPU 蒙皮：从 `SkinMeshCpu` 到骨骼矩阵纹理 + 上一帧缓存

**Maho 现状**：只有 CPU LBS——`SkinMeshCpu`（`AnimationTypes.h:1727-1823`）单遍循环同时算当前与上一帧位置（`:1732,1777-1790`），法线用骨骼矩阵左上 3×3（`:1768-1774`），权重和归一化修补导入误差（`:1801-1809`）。服务入口 `IAnimationService::SkinCpu`（`IAnimation.h:124`）→ `AnimationModule.cpp:1141`。

渲染侧：`VertexFactory.h:59-60` 只把 `BoneIndices/BoneWeights` 声明为"reserved for a future skinning factory"；`EVertexFactoryPassType` 只有 `Default/PositionOnly`（`:230-234`）；RenderKit 全源码检索 `BoneIndices|BoneWeights|Skin` 零命中——**预留语义无任何消费者，无骨骼矩阵纹理、无蒙皮计算通道**。

**UE 标杆**：`GpuSkinVertexFactory.ush`：`GetBoneMatrix`(:526)、`CalcPreviousBoneMatrix`(:552)、`PreviousBoneMatrices`(:555)、`SkinPreviousPosition`(:593)、`bIsPreviousFrame`(:321)、`PrevFrameLocalToWorld`(:343)（供 MotionVector/TSR）；形态目标上一帧 `:506-519`；无限骨骼影响 `:537/:555`（`ComputeBoneMatrixWithUnlimitedInfluences`）。`GpuSkinCommon.ush:30,34,38,113` 定义 16 位索引/权重、无限影响开关，并注明布局必须与 `GpuSkinCacheComputeShader.usf` 一致。

**为什么是 P0**：10 万顶点 × 4 影响的角色，CPU 每帧 40 万次 mat4×vec4 + 40 万次法线变换，主线程必爆；上一帧蒙皮位置只能整骨近似，快速肢体运动下 TSR/MotionVector 拖影/鬼影；CPU 与 GPU 差 1–2 个数量级。

**跃迁路径**：

| 步骤 | 内容 | 复用 |
|---|---|---|
| K1 | 新增 Skin 顶点工厂 + 骨骼矩阵纹理（当前帧） | `VertexFactory.h` 已预留语义，只差消费者 |
| K2 | 每骨骼上传上一帧矩阵（CPU 侧已在算，`AnimationTypes.h:1732`） | 直接复用已有数据 |
| K3 | 蒙皮缓存计算着色器：把 `SkinMeshCpu` 的循环改成 CS，输出 position/previousPosition/tangent | `GpuSkinCacheComputeShader.usf` 的布局契约 |
| K4 | 与 TAA 对接：`PrevFrameLocalToWorld` 语义 | 依赖 2.2 的 T1 |

**验收**：10 万顶点角色 CPU 主线程蒙皮耗时归零；GPU 蒙皮 pass < 0.5ms；快速挥臂时 TSR 无拖影；上一帧位置与 CPU 参考实现逐顶点误差 < 1e-4。

### 2.5.2 Niagara 式 GPU 粒子：从"每粒子一次 CPU 积分"到"CS + 排序 + 间接绘制"

**Maho 现状**：CPU 单循环。`IntegrateEmitterUnlocked`（`VFXModule.cpp:505-576`）逐粒子：年龄淘汰（`:522-530`）→ 重力（`:535`）→ curl 噪声（`:537-542`）→ 显式阻尼 `v /= (1+Drag·dt)`（`:513,544`）→ SDF 碰撞（`:548-567`）→ 写位置/速度/尺寸/颜色（`:569-573`）。`Tick`（`:578`）按实例推进、循环取模、爆发与速率累积（`:622-661`）。导出 `BuildRenderBatch`（`:692-833`）两遍扫描（先计数 `:702-724`，再填充 `:732-825`）。上限 16384/发射器、32 发射器、256 实例（`IVFX.h:38-42`）。

**UE 标杆**：
- `NiagaraGpuComputeDispatch.cpp:182` 接收 `FGPUSortManager`；`:192-199` 注册排序键委托、声明精度/位置/类型；`:205-217` 在 PreRender/PostPostRender 更新**间接绘制缓冲**；`:47-50` 统计排序粒子数/缓冲数/派发数。
- 排序：`NiagaraSortKeyGen.usf:10-14` 五种模式（NONE/VIEW_DEPTH/VIEW_DISTANCE/CUSTOM_ASC/DESC），`:30-38` 键打包；底层 `GPUSortManager.cpp`（位序/基数排序管理）。
- 间接参数：`NiagaraDrawIndirectArgsGen.usf:10-16` 任务描述 `(InstanceCountBufferOffset, NumIndicesPerInstance, StartIndexLocation)` + `RWInstanceCounts`/`RWDrawIndirectArgs`，`:43` 消费剔除后计数；`NiagaraDispatchIndirectArgsGen.usf` 生成计算派发参数。

**跃迁路径**：Spawn/Update CS（粒子状态打包为 SoA）→ 计数压缩（GPUInstanceCounterManager 式）→ 排序（先做 32 位深度键 + 位序排序）→ 间接绘制参数生成（`NiagaraDrawIndirectArgsGen.usf` 可直接改造）→ 碰撞换 AsyncGpuTrace（先做深度缓冲碰撞，成本最低）。

**验收**：单发射器 100 万粒子在 16.6ms 帧内完成模拟；半透明粒子无排序穿插；发射器数量不再受 CPU 循环限制。

### 2.5.3 音频：从"没有设备"到"能出声、能定位、有空间"

**Maho 现状**：文件头注释直言"The mixer owns no thread and no device"（`AudioModule.cpp:13`）。`MixBlock`（`:964`）在 `unique_lock` 下渲染（`:972`），API 明确警告遮挡回调不得重入（`IAudio.h:241-246`："runs while the mixer holds its own lock... deadlocks, by design"）。

空间化只有恒功率双声道：`Pan = clamp(dot(方向, Right))`（`:1092`），角度映射到 `[0, π/2]` 后 cos/sin（`:1095-1097`），中心 0.707（`:66`）；距离衰减 = 反距离 × 线性 taper（`:704-725`）。遮挡 = 一阶低通（20k→500Hz）+ 增益 ×0.65（`:1107-1119`）；总线直接求和，无效果插入点（`:1224-1230`）。PCM 整段常驻（`KMaxClipFrames = 48000*1200`，`:55`），两点线性重采样（`:1181-1206`）。

**UE 标杆**：平台后端 + 音频线程亲和（`AudioMixerPlatformXAudio2.cpp:57,105-111,163-183,261-265`）；ITD 空间化（`ITDSpatializer.cpp:14-52`）；ResonanceAudio HRTF/Ambisonics；Submix 效果链 + 分区 FFT 卷积混响（`ConvolutionReverb.h:142,163-170,224-226`）；流式 + 解码任务图 + 多格式解码器（`AudioMixerSourceDecode.h:50,125`）。

**跃迁路径（严格按依赖）**：

| 步骤 | 内容 | 说明 |
|---|---|---|
| A1 | 音频后端 + 独立音频线程 + 环形缓冲 + 无锁命令队列 | 关键是把 `MixBlock` 从 `unique_lock` 下解放；这是"能出声"的唯一路径 |
| A2 | 每总线效果链（gain→filter→send） | 没有插入点，卷积混响无处安放 |
| A3 | ITD/ILD 空间化（延迟线 + 头部遮蔽低通） | 比 HRTF 卷积便宜得多，性价比最高 |
| A4 | 流式 + 解码（先接一种压缩格式） | 1 小时音乐 1.3GB float 不可接受 |
| A5 | 卷积混响 / 声源虚拟化 / 压缩器 | 质感与"声音不突然消失" |

**验收**：连续播放 1 小时无爆音/断流；声源绕头可分辨前后（ITD 生效）；室内外混响差异可听；内存占用与音频时长解耦。

---

## 2.6 16 控件 IMGUI → Slate/UMG 保留树 + MSDF：从"每帧重放"到"失效缓存"

### 2.6.1 Maho 现状：立即模式 + 位图图集

- `Projects/DefaultGame/Plugins/UIFeature/Private/UIFeatureModule.cpp:6-9` 私有编译 ImGui 1.91.9，明确"`UI.dll` never sees `imgui.h`"——隔离做得干净。
- 每帧 `ImGui::NewFrame()`（`:1146`）后按快照值树重放 ImGui 调用，再把 `ImDrawData` 拍平成 `FUIDrawPacket`（`FlattenDrawData:997`、顶点 `:1027`、索引 `:1038`、裁剪矩形 `:1054-1059`）。
- `IUIService` 侧是值树注册表（`IUI.h:362-392`，`UpdateViewTree:377`），控件类型共 16 种（`:42-60`），**没有布局容器语义**（无 VerticalBox/Grid/Overlay/ScrollBox，只有 `SameLine/Separator/Spacing`）。
- 字体：`CreateFontTexture`（`UIRenderer.cpp:252-311`）调 `IO.Fonts->GetTexDataAsRGBA32`（`:276`）上传单张 RGBA8（`:287`），单一采样器 `uFontTex`（`:88`），16 字节 push constant（`:42`）。
- 输入：只有 `WantCaptureMouse/WantCaptureKeyboard`（`IUI.h:421-422`）；无焦点路由、无控件组导航；手柄/键盘导航未启用；数据靠每帧重推值树（`:377`）。

### 2.6.2 UE 标杆：两趟布局 + 失效缓存 + HarfBuzz + MSDF

- `SWidget.cpp:669/674` `SlatePrepass`、`:946` `CacheDesiredSize`、`:1762` `ArrangeChildren`、`:1778` `Prepass_Internal`——标准两趟（DesiredSize → Arrange）。
- `SInvalidationPanel.cpp:113-115` `GetCanCache()`（失效面板缓存判定）；`SRetainerWidget.cpp`（渲染到 RT 的静态面板）。
- 文本：`SlateTextShaper.cpp:98` 字素簇断行迭代器、`:109` `ShapeBidirectionalText`、`:113-119` BiDi 分段 + `PerformTextShaping`、`FontCacheHarfBuzz.cpp` 接 HarfBuzz；`SlateFontRenderer.cpp:198/221` 逐字回退链、`:240-247` 由 FT 度量推算下划线；`msdfgen.h` 提供 MSDF。
- 输入：Slate 焦点/导航系统；`CommonUIActionRouterBase.cpp`（ActionRouter + ActivatableWidget 栈 + 返回键语义）；`MVVMCompiledBindingLibrary.cpp`（编译期绑定 + 增量更新）。

### 2.6.3 为什么这是两代差距

不是"能不能画出来"，而是三件事：

1. **成本随控件数线性增长**：立即模式无法跳过未变化子树，万级控件时每帧全量测量 + 全量顶点重建；
2. **没有文本排版能力**：阿拉伯/天城文连写语言无法正确显示，CJK 无回退即豆腐块，缩放时位图字形发虚；
3. **主机 SKU 不可用**：无焦点与手柄导航，菜单无法用手柄操作。

### 2.6.4 跃迁路径：保留 ImGui，但拿走 Slate 的两个思想 + 自建字体管线

**明确不建议**：把 UI 改写成 UE 式保留树。那会引入编辑器、反射、UObject 依赖，直接违反第 5 章的反向优势。可行的是三条"立即模式也能拿到"的改造：

| 步骤 | 内容 | 收益 |
|---|---|---|
| U1 | 把 `DesiredSize` 缓存在值树节点上，标记 dirty 才重测；静态面板"渲染到 RT + 脏标记"（RetainerBox 思想） | 复杂 HUD 的 CPU 成本降一个量级 |
| U2 | 自建字体图集 + 字形整形回调，绕开 ImGui 的 stb_truetype；接入 HarfBuzz 做 shaping，FreeType 做 raster；CJK 回退链 | 多语言正确性 + 缩放清晰度 |
| U3 | 用 msdfgen 离线生成 MSDF 图集，UI 文字按 SDF 采样 | 字号连续缩放不发虚，图集尺寸不再随字号增长 |
| U4 | 值树新增焦点状态 + 导航图（上下左右邻接）+ 返回栈；输入层把"手柄导航事件"路由到焦点控件 | 主机 SKU 可用 |
| U5 | 绑定改脏标记（MVVM 思想），只重推变化字段 | 每帧全量重建 → 增量更新 |

**验收**：10000 控件 HUD 的 CPU 时间 < 2ms；同一界面 4K 缩放文字锐利；阿拉伯语/日语正确连写与断行；手柄可完成全部菜单导航且返回键语义一致。

---

## 2.7 纯静态碰撞 → Chaos：从"两个静态形状 + 位掩码"到"刚体 + 流形 + 通道矩阵"

### 2.7.1 Maho 现状：一套"足够跑单机 demo"的查询库

- 只有两类可碰撞体：**轴对齐静态盒**（`IPhysics.h:212`）与**静态三角网**（`:286`）。
- 三角网 BVH2：中位切分 + `std::nth_element`（`PhysicsModule.cpp:650`，切分点 `:747`），叶 ≤4 三角（`:94`），遍历用固定 64 深显式栈（`:100,801`）。
- 几何核全是"解析 + Ericson 闭点"：`ClosestPointOnTriangle`(:289)、`ClosestPointSegmentSegment`(:353)、`ClosestSegmentTriangle`(:464)、Möller-Trumbore(:507)、射线-AABB 三段 slab(:558)、线段-扩张 AABB(:597)。
- 胶囊-盒是手写解析特例：`ComputeCapsuleBoxContact`（`:855-928`）——竖直胶囊轴钳到盒 XZ 足迹、Y 分段、按"最便宜 XZ 面"逃逸（`:896-918`）。
- 胶囊-三角退化为"线段到三角最近距离"单点接触：`AccumulateMeshContact`（`:2099-2178`）只保留**穿透最深的一个**（`:2135`）。
- 碰撞过滤只有一个 `LayerMask` 与运算（`:2193,2214`）；无 Overlap、无 Trigger、无接触事件。
- `IPhysicsService` 全部 `const` 纯查询（`IPhysics.h:233,240,269,334`），世界内无质量/惯量/冲量/约束/积分状态。

### 2.7.2 UE 标杆：GJK/EPA + 流形 + 扫掠 + XPBD

- **SIMD GJK**：`GJK.h:147` `GJKIntersectionSimd`；支撑函数对 `:181-185`；带厚度膨胀的终止判据 `:187`；单纯形最近点 `:194`；迭代上限 32（`:176`）；射线版 `GJKRaycast2Impl`（`:1874`）。
- **EPA**：`EPA.h:443`；结果分类 `EEPAResult{Ok,MaxIterations,Degenerate,BadInitialSimplex,NoValidContact}`（`:420-427`）；重心坐标重建接触点 `ComputeEPAResults`（`:377-418`）；小数组内联避免堆分配（`:15`）。
- **接触流形**：`ConvexContactPoint.h:10` 定义"凸特征对 → 接触点"，`:62` 持 `FConvexFeature Features[2]`，配合 `ConvexFeature.h` 做特征裁剪——**输出多点流形而非单点**。
- **扫掠/CCD**：`SimSweep.h:17` `FSimSweepParticleHit` 带 `HitTOI`（`:57`），`TSimSweepSQVisitor::Sweep`（`:102`）按 TOI 排序（`:199`）；`ParticlePairMidPhase.h:104` `GenerateCollisionCCD`、`:371` `IsCCD`、`:407` 启用判定。
- **动力学**：`XPBDCorotatedConstraints.h:34-49`（E/ν 预计算 λ/μ、单元 measure、翻转预处理）；`PBDJointConstraints.h`；摩擦锚点流形复用 `PBDCollisionConstraint.cpp:35-37,44,1148-1195`；布娃娃 `AnimNode_RigidBody.cpp`。

### 2.7.3 差距：四个独立的能力断点

| 断点 | 现状 | 后果 |
|---|---|---|
| 形状族 | 只有盒 + 三角网 | 武器、载具、破碎块无法参与碰撞 |
| 流形 | 单点最深穿透 | 箱堆/斜面转角抖动、穿插；需要 6 次残余去穿来掩盖 |
| 时间 | 离散 + 8 子步上限 | 单帧位移 >4×半径即隧穿 |
| 过滤 | 一个位掩码 | 无 Block/Overlap/Ignore、无 Trigger、无命中事件 |
| 动力学 | 完全无 | 无掉落、无堆叠、无布娃娃、无破碎 |

### 2.7.4 跃迁路径：先"查询能表达玩法"，再"刚体能站立"

| 阶段 | 内容 | 复用 | 验收 |
|---|---|---|---|
| P1 通道矩阵 | 把 `LayerMask` 升级为 `FCollisionResponseType`（Block/Overlap/Ignore 三态 × 通道）+ Overlap 查询 + Trigger 事件 | 现有查询核不动，只加过滤层 | 子弹穿玻璃不穿金属；进入区域触发事件；伤害体积可用 |
| P2 GJK+EPA | 引入凸包/胶囊支撑映射 + SIMD→标量 GJK + EPA；复用现有 BVH 作广相候选 | `GJK.h` 的支撑函数接口清晰，替换 `VectorRegister` 为标量 `FVec3` 即可 | 凸-凸接触稳定；退化情况有 `EEPAResult` 级上报 |
| P3 多点流形 | 凸特征裁剪或至少"面-面 4 点"特例 | `ConvexContactPoint.h` 作架构参考 | 箱堆静置 10 秒无抖动；接触点数 > 1 |
| P4 TOI 扫掠 | 沿位移求首个 TOI 并对剩余位移循环 | 现有 `ClosestSegmentTriangle` 与线段-扩张 AABB | 300m/s 抛射物不穿 5cm 薄墙 |
| P5 最小刚体 | 质量/惯量/冲量 + 休眠 + 盒/球/胶囊；先不做柔体 | 摩擦锚点复用（`PBDCollisionConstraint.cpp:35-37`） | 可推箱、可堆叠、可击飞；静止后休眠 |
| P6 Ragdoll | 关节约束 + 骨骼映射 | `PBDJointConstraints` 参考 | 死亡时自然倒地，无爆炸 |

**明确不做**：完整 XPBD 柔体/布料。那是二期，且 Maho 当前连刚体都没有，直接上柔体等于在沙地上盖楼。

---

## 2.8 地形 / 水体 / 体积云：三处"渲染算法不差、系统层差一代"

### 2.8.1 地形：渲染对齐、碰撞为零

**渲染侧（做得扎实）**：连续顶点 morph（父格点收敛公式，`TerrainShaders.h:12-22,76-83`；CPU 孪生 `TerrainCdlod.h:948-982`）；四叉树 cut + 细分规则（子在父的 MorphEnd 处才到 t=1，`TerrainCdlod.h:821-947`）；8 层 Height-Lerp + 陡坡 triplanar（`ITerrain.h:18-23,64,143,152-158`）；tile min/max 金字塔（编辑后部分重建，`:138-293`）；8 通道 splat（2×RGBA8，`:295-460`）；RVT 采样与烘焙（seam 用 clamp 边，`TerrainShaders.h:273-355,363-430`）；部分上传（`TerrainModule.cpp:332,839-932,994-1000`）。

**UE 侧**：Landscape 层数默认就是 8（`LandscapeSettings.h:86` `MaxNumberOfLayers = 8`，可配）——**Maho 的 8 层与 UE 默认同级，不是代差**；Nanite Landscape（`LandscapeComponent.h:519` `bNaniteActive`；`Landscape.h:542-545` `EnableNaniteSkirts`/`SetNanitePositionPrecision`）；VirtualHeightfieldMesh 插件；heightfield 碰撞（`LandscapeComponent.h:512` `CollisionComponentRef`、`:1287` `GetCollisionComponent()`）。

**真正的 P0**：`Plugins/GameEngine/WorldFX/Terrain/**` 全目录检索 `Collision|Physics|Raycast|Trace` **零命中**；`Plugins/Physics/**` 检索 `Heightfield|Terrain` **零命中**。角色/植被/水/载具没有可站立几何。次生问题：heightfield 单值域 ⇒ 无洞穴/悬崖体；无 Nanite 地形 ⇒ 超高密度地形三角形与 draw 数高于 UE。

**跃迁**：heightfield 碰撞不需要生成三角网格——逐组件高度图直接构造查询结构（每 quad 两三角 + 高度插值），正好复用 Maho 已有的 tile min/max 金字塔与部分上传模型。**这是全报告里"投入最小、解锁最多"的一项**：没有它，角色控制、植被贴地、水体交互都无法验收。

### 2.8.2 水体：着色不弱，几何与系统层落后

**Maho 已落地**：8 波 Gerstner + Jacobian 和钳制（防打结）+ CPU/GPU 同一表达式（`IWater.h:67,115-149`；`WaterMath.h:89-111,136-144`）；Vlachos 双相 flowmap（相位差 0.5，`IWater.h:21,566-590`；`WaterShaders.h:1180-1218`）；Beer-Lambert 逐通道（`IWater.h:590-611`；`WaterShaders.h:1220-1233`）；屏幕空间折射 + 深度校正 + 焦散 + 岸线 SDF 泡沫 + 世界空间反射 ray march（`WaterShaders.h:95-102,188-293`）。

**UE 侧**：Gerstner + `GetWaveHeightAtPosition`（`GerstnerWaterWaves.cpp:62`）；**WaterInfoTexture**（WaterZone 内运行时重建深度/流速，全系统共享；`WaterBrushManager.h:188`；`WaterInfoFinalize.usf`；`WaterInfoMerge.usf`）；**屏幕空间自适应水体网格**（`WaterQuadTree*.usf` 全套）；**浮力**（`BuoyancyComponent.cpp`）；水下后处理。

**差距**：Maho 水面是**单块固定网格**（默认 96²、上限 512：`IWater.h:199-200`；`WaterMath.h:84`），近处浪形不足、远处浪费，大湖/长河必须切块；无 WaterInfoTexture（深度/岸线/流速不能被植被、角色、贴花复用）；无水下后处理；无浮力刚体（只有 CPU 表面高度查询）。

**跃迁**：① 四叉树 + indirect draw 替代固定网格（与现有 MDI 基础设施契合；难点是 Gerstner 相位随格点连续）；② WaterInfoTexture 做成水区纹理，同时供给泡沫、水下雾、PCG 离水距离（现在只能给常数水位）；③ 浮力等 P5 刚体就位后再接。

### 2.8.3 体积云：骨架同级，卷积质量与耦合落后

**Maho 已落地**：64³ Perlin-Worley + 32³ Worley-FBM 自烘焙（`IVolumetricCloud.h:61-97`）；Wrenninge 三阶多散射 + 双瓣 HG（`:105-130`）；4×4 Bayer 时间调度（`rank == frame%16` 才 march，其余重投影，`VolumetricCloudShaders.h:650-694`）；重投影 + 3×3 邻域 clamp + 去遮挡重算（`:605-647,669-692`）；地面 CloudShadowMap（R8，`:383-423`）；空域跳过 1.6×。

**UE 侧**：材质图驱动 + 独立 `SHADER_EMPTY_SPACE_SKIPPING_CS`（`VolumetricCloud.usf:34-36`）；`ADVANCED_PHASE_PERPIXEL/PERSAMPLE`、`ADVANCED_MULTISCATTERING_OCTAVE_COUNT`（`:278-300`）；大气光 shadow map / VSM 采样（`:304-320`）；half/quarter-res tracing + checkerboard + 双边升采样。

**差距**：全分辨率 march、无 checkerboard/双边升采样 → 同预算步数更少、云边缘更软、细节更少；云不参与 AerialPerspective、不接受 VSM/天空光遮蔽 → 日落时云底亮度可见偏差；无材质图（美术不能自定义密度/相函数）。

**顺带把体积雾一起说**（M18）：Maho 是单趟前向列积分，**无时间重投影、无局域光注入、无空间滤波**。UE 的 `VolumetricFog.usf:382` 有 `USE_TEMPORAL_REPROJECTION`、`:365` `InjectShadowedLocalLightCommon`、`:456-470` 逐体素阴影采样、`:123-133` 材质体素。后果：火把/魔法光在雾里不发光（夜景几乎不可用）；不加时间重投影则要么噪点要么步数极少；切片边界可见。

**跃迁顺序**：雾的时间重投影（复用云已有的 `PrevViewProj` + 3×3 clamp 模式）→ 局域光注入（先做无阴影版）→ 空间滤波（前后分离）→ 云接 AP/VSM。

---

## 2.9 虚拟几何闭环：不是"缺 Nanite"，是"只覆盖了半个场景 + 压缩没接线"

### 2.9.1 已经对齐的部分（禁止误报）

4-wide 层次与 UE 同代（`NaniteDefinitions.h:100-102` 的 `NANITE_MAX_BVH_NODE_FANOUT_BITS 2`）；单分母 Cluster-LOD cut 有划分性证明（`IGPUDriven.h:254-296`，实现 `:356-396`，扫描 `:444-505`）；节点层持久遍历（`GPUDrivenShaders.h:2762-3097`，512 项 groupshared 环形队列、三种剪枝）；两相 HZB（`GPUDrivenModule.cpp:6108-6304`）；64-bit `atomicMax` SW 光栅 + VisBuffer64（`GPUDrivenShaders.h:3116-3300`）；材质 tile binning + 2×2 quad 复用（`MaterialTileBinning.h`）。

### 2.9.2 四个真实缺口

**(1) Programmable Raster 缺失（代差 2 代+，P0）**

Maho 的 VisBuffer pass 是 identity index + 四路 storage buffer 顶点拉取（`IGPUDriven.h:711-735`），**不跑材质 VS/PS**；遮罩/位移只在传统前向 pass（`GPUDrivenShaders.h:1820-1914` 的 alpha clip 分支）；NanoMesh 与 GPUDriven 全插件检索无 `WPO|Spline|Tessellation|Assembly|Impostor|ProgrammableRaster` 语义。

UE：`r.Nanite.ProgrammableRaster`（`NaniteCullRaster.cpp:90-91`）+ RasterMaterial 的 Vertex/Pixel/Compute 三路 proxy（`:5102-5145`）；WPO/Spline（`NaniteVertexDeformation.ush:12-40`）；tessellation patch 拆分 + SW patch 光栅（`NaniteCullRaster.cpp:5725-5779`）；Impostor atlas（`NaniteImposter.ush:14-30`）。

**后果**：Maho 的虚拟几何只能表达"不透明、无动画、无遮罩"的静态硬表面。树叶/草/栅栏（masked）、角色蒙皮、风场 WPO、样条道路管道、位移地形全部退回传统 pass——**GPU-Driven 只用在一半场景上，收益被结构性腰斩**；Nanite Foliage/Impostor 完全缺失，远景植被无法用虚拟几何表达。

**最小闭环**：先做 Masked + WPO 两条（材质 depth pass + 顶点变形接进 VisBuffer pass），让树叶/草/风场进入虚拟几何；Tessellation/Spline/Assembly 后续。

**(2) v3 载荷与运行时断裂（明显落后，P1，最"亏"的一条）**

v3 载荷设计完整且工业级：布局与三条设计理由（`NanoMeshCodec.h:64-117`）、量化规划含自动降级（`:2203-2300`）、页块写入/读取（`:2330-2700,2718-2940`）、`DecodeSinglePageV3`（`:1704-1760`）、双口径字节与 `static_assert`（`:3125-3144`）。

**但 GPUDriven 流式没有消费它**：`GPUDrivenModule.cpp:7428-7429` 直接把 `Descriptor.FileOffset/ByteSize` 拷进页记录，`:6969-6986` 与 `:7309-7312` 用 `Page.ByteSize` 做 `ReadFileRange` 并当裸 `u32` 索引块；全插件检索 `DiskBytes|DecodeSinglePageV3|GpuBytes|QuantizationPrecision` **零命中**。

UE 的页是运行时解码的自包含块（`NaniteDataDecode.ush:687-722`），页格式/页表/流式请求同一套。**影响**：离线 BC/量化/去重收益未兑现，读盘与上传字节约为设计目标 2–4 倍，并维护两套语义。

**修复成本极小**：`RegisterStreamingNanoMesh` 改读 `DiskBytes` 并存 `GpuBytes` 预算，页解码复用 `DecodeSinglePageV3`。这是"已经写好的代码没接线"。

**(3) 材质 Shading Bin 只有一趟（明显落后，P1）**

Maho：32 bin × 8 深度桶、8×8 tile、per-bin dispatch、Bayer dither（`MaterialTileBinning.h:45-54,97-109,155-254,256-290`；`GPUDrivenModule.cpp:8464`）。UE：四趟 COUNT/RESERVE/SCATTER/VALIDATE（`NaniteShadeBinning.usf:24-39`）、tile 32|8、VRS 半 tile 合并（`:194-213`）、`SubTileMatch`（`:22`）、per-bin material flags（`:55-63`）、gather4（`:31`）。

差距：无 reserve 预分配与 validate 校验 → 空 dispatch；无 VRS/半 tile → 着色利用率低；bin 内材质靠 CPU 取模折叠（`MaterialTileBinning.h:101`）→ >200 材质时 bin 抖动。

**(4) 流式反馈环 256 词太小 + 无 cluster batch（局部落后，P1）**

反馈环（`GPUDrivenShaders.h:2576-2581`，注释已承认曾越界并加 `min(bucket, ring)`）；UE 的 persistent-thread 队列 + `AddToClusterBatch`（`NaniteClusterCulling.usf:603-660`，HW 从高地址写、SW 从低地址写 `:639,656`）。后果：一次切镜即溢出（有计数但请求丢失，粗层兜底=可见"糊一帧"）；每 cluster 一个 SW job，微三角形多时线程数爆炸。

**跃迁顺序**：v3 接线（最小成本）→ Masked+WPO（解锁半个场景）→ cluster batch（压平远场成本曲线）→ 四趟 binning → Scanline/8×8 光栅 + SW 深度回写。

---

## 2.10 大世界系统层：HLOD / 实例化聚合 / 资产容器 / PSO 缓存 —— 决定"能不能做大"

### 2.10.1 HLOD：整块缺失（代差 2 代+）

`Plugins/WorldPartition` 目录内检索 `HLOD` **零命中**；`FCellDescriptor` 只有 `InstanceCount`/`ActionCount`（`WorldPartitionTypes.h:527-528`），cell 没有 LOD 层概念。全仓 4 处 `HLOD` 命中全是无关子串。

UE：HLOD 层是一等资产，带 `CellSize`/`LoadingRange`/`ParentLayer`/`EHLODLayerType`，非空间加载时 `LoadingRange` 退化为 `WORLD_MAX`（`HLODLayer.h:30,52,59-64`）；`HLODRuntimeSubsystem` 建 cell→HLOD 映射并在流送中切层（`:212-223`），有专门驻留视图扩展（`:112`）。

**影响**：远景没有廉价代理，只能原网格 + 剔除；视距一推远就撞 draw call/顶点墙，且**没有"代理→真身"切换路径**——这是 5km+ 视距的硬阻塞，无法用调参绕过。

**低成本接入的关键设计**：不是"建 HLOD 网格"，而是"HLOD 层自带 CellSize/LoadingRange/ParentLayer，从而与源 cell 用同一套流送决策器"。Maho 的 `FGridDesc`（`WorldPartitionTypes.h:453-463`）已有 Name/CellSize/LoadingRange/LevelCount，可复用表达 HLOD 层；只需给 cell 增加"我属于哪个 HLOD 层"与"我的代理是谁"两个字段，就能**不改流送状态机**接入。

### 2.10.2 LevelInstance / 实例化聚合：整块缺失（代差 2 代+）

全仓 `LevelInstance` **零命中**。cell 激活时逐实例 `Registry.CreateEntity<FTransformComponent, FMeshRenderComponent>`（`WorldStreamingBridge.cpp:334-367`），销毁时逐实体销毁（`:371-387`）。

UE：`LevelInstanceActorDesc` 容器化（`LevelInstanceActorDesc.cpp`）；`PackedLevelActorBuilder::FindOrAddCluster` 把同簇静态网格合成 InstancedStaticMesh（`:42`）。

**影响**：一个 500 块石头的废墟 = 500 实体 + 500 次提交；UE 是 1 cluster = 1 次 instanced draw。密集城区实体数与提交数线性膨胀。

### 2.10.3 资产容器：单文件 + 单线程 + 零压缩（代差 2 代+，P0）

Maho：资产 = 单文件 `.masset`（magic + GUID + 类型 + 依赖边），`ScanContentRoot` 只读头建索引（`IAsset.h:37-41`；`AssetModule.cpp:386,415`）；IO 是单一 `FThreadedServer("AssetIO")`（`:441`），解码结果经 mailbox 发布、`PumpCompleted` 在安全点转正（`:367`，设计陈述 `:18-23`）；依赖闭包 BFS + VISITED（`IAsset.h:23-25`，`AssetModule.cpp:351`）；**全模块 `LZ4/Zstd/Compress/Chunk/mmap/Oodle` 零命中**。

UE：IoStore 容器 + 分块压缩（`IoChunkEncoding.cpp:21-42,71-73`：块大小 2^exponent、块数 ceil(RawSize/BlockSize)、逐块偏移表）；读取按块选解压方法（`IoStore.cpp:653-681,840-869`），加密 key（`:230,510`）；`OnBatchIssued`（`IoDispatcher.cpp:104`，空实现 `:185`）、请求池 `:311`、解压 worker 数 `:355`、多线程开关 `:371-372`。

**说明（避免误判）**：本机 checkout 内没有 ZenLoader 模块，也没有 IoStoreOnDemand 插件；Zen 只有服务端/客户端（`ZenClient.cpp`、`ZenServerHttp.cpp`）。因此"ZenLoader"不可对标，可对标的是 Core 的 IoStore/IoDispatcher。

**影响**：数千资产 = 数千次 open/seek，冷启动与流送毛刺无法靠调参消除；无压缩 = 包体与 IO 带宽双输；单 IO 线程 + 无批量 = 每次请求一次系统调用，随机读放大；无 mmap = 大树/大贴图必须整块读入。

**最低成本路径**：块大小 2 的幂 + 每块一条压缩方法索引 + 块偏移表（`IoChunkEncoding` 格式极简，可直接套到 `.masset`）；保留 mailbox 作结果回流，只把"一个 worker"换成"N 个解压 worker + 一个提交线程"，单请求改批次。

### 2.10.4 PSO 缓存 / 异步计算：明显落后（P1）

Maho：`vkCreateGraphicsPipelines` 传 `VK_NULL_HANDLE` 缓存句柄（`VulkanResources.cpp:2002`）；`VkPipelineCache`/`AsyncCompute`/`ComputeQueue`/`breadcrumb` 全模块零命中；仅单图形队列（`VulkanContext.h:183`）。

UE：分块 PSO 缓存 + 预缓存 + 压缩（`VulkanPipeline.cpp:118-152`；`VulkanChunkedPipelineCache.cpp:771,1024,1181`）；异步计算队列（`VulkanDevice.h:283-301`；`VulkanDevice.cpp:24-25,435`；`VulkanQueue.cpp:98,113-117`）；RHI Breadcrumb / GPU Crash 数据（`VulkanRHI.cpp:1215,1286,1342`）；descriptor buffer（`VulkanExtensions.cpp:1432-1461`）。

**影响**：无 PSO 缓存 = 每次进场景首帧编译尖峰（数十到数百 ms 硬卡顿），且无预缓存路径提前消化；无异步计算 = 后处理/粒子/SSAO 无法与图形并行；无 breadcrumb = GPU hang 只能猜。

**第一步只需引入一个持久化 `VkPipelineCache` blob（磁盘读写 + 版本校验）**，立刻消掉首帧尖峰；分块/按需逐出是第二步。

### 2.10.5 脚本绑定：机制做完了，内容侧用不上（明显落后，P1）

`ScriptBindingsModule.cpp:66`：

```cpp
constexpr const char* KBoundModules[] = { "World", "Input", "Physics", "UI", "Log", "Time" };
```

`UnbindAll` 按此表撤销（`:350-359`）。也就是说 Ability（1448 行）、Camera（728 行）、Sequencer（1291 行）、GameplayTags（1090 行）、GameplaySave（1023 行）、DataTable（2044 行）、Navigation/AI（1265/1598 行）、WorldPartition（2396 行）、GameplayRuntime（1079 行）、Asset（2775 行）**全部不可达**。

**这是投入产出比最高的一项**：机制已经写完了，只差绑定与暴露。它的收益不是画面，而是"这些机制终于能进入内容生产"。

---

# 第 3 章 四大领域逐模块详细对标证据账本

> 本章是"证据本体"：每条给出 Maho 与 UE 5.6 的精确 `文件:行号`、关键符号与判定依据。第 1 章给结论，第 2 章给原理，本章给可复核的账。
> 行号均为侦察员实读输出；未读过的文件不写行号。标注"检索零命中"的，判据是该模块目录内全量 grep 结果为 0。

## 3.1 领域一：阴影 / 光照 / 材质 / GI / 反射 / 后处理

### 3.1.1 阴影系统（M01–M04）

#### M01 方向光阴影 —— 代差 2 代+
- **Maho**：三份并存的 CSM 实现（`AtmosphereMath.h:288-429` 权威、`MeshFeatureModule.cpp:331-585` 实际、`GPUDrivenShaders.h:1359-1439` 采样）；4 级（`IAtmosphere.h:75,216`）；log-linear λ=0.72（`AtmosphereMath.h:329-341`）；包围球正交（`:371-409`）；整纹素吸附（`:387-402`）；图集 2048² + D32_SFloat + 1024/级（`IRenderKit.h:77-86`；`RenderKitModule.cpp:165-180,1992-2020`）；每帧 4 次深度视图无裁剪（`MeshFeatureModule.cpp:1692-1760`）；`MaxShadowDistance = 400`（`IAtmosphere.h:222`）。
- **UE 5.6**：页 128 / 页表 128² / 16k² 虚拟分辨率（`VirtualShadowMapArray.h:66-73`）；页表 mip 链与行压缩（`VirtualShadowMapArray.cpp:1928-1935,1804-2020,2006-2016,2328-2333`）；clipmap 17 级（`VirtualShadowMapClipmap.cpp:43-58,306`）；逐级 ReversedZOrtho（`:440-447`）；按级页尺寸对齐（`:350-377`）。
- **判定依据**：分辨率不是问题，"成本与内容无关 + 无接收者信息 + 无射线式过滤"三项机制缺失，每项一代。
- **影响**：阴影边缘常量模糊、级联宽度跳变 10 倍、远景 400m 截断、静止场景仍付 16MB/帧深度写。
- **附带隐患**：Atmosphere 自建 fallback 图集为 `R8_UNorm` + DepthStencil（`AtmosphereModule.cpp:582-592`），只装 Atmosphere 的宿主会得到 8-bit 深度图（256 层阶梯）。默认路径不走它，但应在审计结论中标注。

#### M02 局域光阴影 —— 代差 2 代+
- **Maho**：`CastShadow` 位已发布（`MeshFeatureModule.cpp:1614-1616`），但主视图只做半径/背面/锥体剔除（`GPUDrivenShaders.h:2071-2105`），从不采样任何阴影掩码；无局域光 shadow 图集。
- **UE 5.6**：局域光同走 VSM，`GetMipLevelLocal` + receiver mask 决定 mip（`VirtualShadowMapProjectionCommon.ush:57-66,452-497`）。
- **判定依据**：不是"质量差"，是"完全没有"。
- **影响**：点光/聚光灯穿墙；室内与夜景立体感失真；补此项会先掉性能，必须与页缓存（M03）同批做。

#### M03 阴影页缓存 —— 代差 2 代+
- **Maho**：无缓存层；每帧全量重画（`MeshFeatureModule.cpp:1692-1760`）；Atmosphere 每帧重采样同一图集。
- **UE 5.6**：页年龄（`VirtualShadowMapCacheManager.cpp:82-88`）；`FramesStaticThreshold` 提升 static（`:97-108,1589-1666`，回写标志 `:1646-1650`）；失效分 Added/Updated/Removed（`:528-548`）；GPU 只失效相交页（`:1671-1805`，含 `FInvalidateInstancePagesLoadBalancerCS:1518-1550`、`FProcessInvalidationQueueGPUCS:1552-1587`）；页池 LRU 与 static 页合并（`VirtualShadowMapArray.cpp:1282-1300,1376-1406`）。
- **判定依据**：VSM 的收益一半来自"时间维度的不重复"。
- **影响**：静态大场景阴影开销恒定满额，做不出"静止画面零成本"。

#### M04 软阴影与过滤 —— 代差 2 代+
- **Maho**：9-tap Poisson 固定半径 `1.5/Resolution`（`IAtmosphere.h:924-925,929`）；二值深度比较 + `1e-4`（`:933`）；法线偏移 `Slope = 1+2(1-|N·L|)`（`:901-906`）；GPUDriven 侧常量偏移 `0.04+0.06*cascade` + `8e-4`（`GPUDrivenShaders.h:1401,1437`）。
- **UE 5.6**：SMRT 指数步 + 深度历史 + 斜率外推 + 相对容差（`VirtualShadowMapSMRTTemplate.ush:26-137`）；屏幕射线预判 4 步（`VirtualShadowMapScreenRayTrace.ush:12-61`）。
- **判定依据**：核宽与半影角无关 = 没有软阴影的物理自由度；两套偏移策略不一致 = 跨 pass 接触点错开。
- **影响**：接触硬化缺失、自遮挡无法消除、级联切换宽度跳变。

### 3.1.2 光照与材质（M05–M09）

#### M05 多光源裁剪 —— 明显落后
- **Maho**：froxel 16×9×24、每格 32 槽（`ClusteredLightGrid.h:45-68`）；Z 方向 log 分布（`:167-174`）；球体跨切片保守展开（`:232-244`）；64B 记录 `FClusteredLightGpu` 与 `FSurfaceCacheLightGpu` 六个 `static_assert` 同构（`:113-150`）；构建 kernel 一线程一光源、`atomicAdd` 抢槽、`atomicMax` 记最满格（`GPUDrivenShaders.h:3762-3888,3824-3843`）；每帧执行（`GPUDrivenModule.cpp:8837-8980`）；对外暴露（`:9008-9011`）。
- **Maho 缺口**：着色端明确不绑定该网格（`GPUDrivenShaders.h:1621-1624` 原注释：Set 0 只有四个 storage slot，"A bounded per-pixel loop over the light table with a radius reject is the correct-and-honest fallback"）；实际执行 `for (Index < 96)` 全局表循环（`:2071-2105`），`KGDMaxLocalLights = 96`（`:1643`），注释说明从 64 提到 96 是为"工厂大厅天花板灯"（`:1634-1642`）。
- **UE 5.6**：`GLightGridPixelSize = 64`（`LightGridInjection.cpp:67`）、`GLightGridSizeZ = 32`（`:75`）；`GMaxCulledLightsPerCell = 32`（`:119`）；链表模式默认开（`:127-133`），此时上限变全局而非每格（`:1472`）；二段 Parent 粗格（`:145-174,1547-1555`）；HZB 裁剪（`:103-106,365,847`）；rect light 裁剪平面（`:619-651`）；16bit 打包（`:539,580,752-755`）。
- **判定依据**：基础设施已在，属"接通即收益"；当前每像素 O(96) 且第 97 个光源静默消失。
- **落点**：`ClusteredLightGrid.h` 增加 `ParentGrid` 与 `16bit` 布局；着色器改"读本格 header → 遍历 count"；需先解决 Set 0 slot 已满（把 mesh range 或 instance 表移到 Set 1，或 push constant + bindless index）。

#### M06 海量光源 —— 代差 2 代+
- **Maho**：无；硬上限 96（`GPUDrivenShaders.h:1634-1644`）。
- **UE 5.6**：MegaLights 随机采样 + 可见光源哈希（`MegaLights.cpp`；`MegaLightsVisibleLightHash.usf`）+ VSM 追踪（`MegaLightsVSMTracing.usf`）+ 时空去噪（`MegaLightsDenoiserSpatial.usf` / `MegaLightsDenoiserTemporal.usf`）+ 体积版本。
- **判定依据**：这是"每像素 N 次着色"→"固定 K 次采样 + 去噪"的范式切换，且依赖 VSM。
- **影响**：千灯场景不可表达；应在 VSM 完成后再做。

#### M07 BRDF 与能量守恒 —— 局部落后
- **Maho 主视图**：`GDDistributionGGX`（Trowbridge-Reitz，`A=max(r²,1e-4)`，`D=A²/(π·denom²)`）、`GDGeometrySchlickGGX`（`k=(r+1)²/8`）、`F_Schlick(F0,1)`（`GPUDrivenShaders.h:1477-1522`）；漫反射固定 Lambert `DiffLocal = KDLocal*BaseLinear/π`（`:2102`），`KDLocal=(1-F)(1-Metalness)`（`:2098`）。**无多散射补偿、无 Burley/Chan、无漫反射能量扣除**。
- **Maho 另一套（更强，但不在主视图）**：`EnvBRDFApprox`（`MaterialShadersCommon.h:206-213`）；多散射 `W = 1 + F0·(1-E.x)/E.x`（`:216-220`）；漫反射扣镜面能量 `SpecularAlbedo = E.x·F0 + E.y·(1-F0)`、`Preservation = 1-Luminance(...)`（`:504-507`）；清漆 Beer-Lambert（`:511-524`）；Fuzz（`:526-531`）；由 `MaterialGlslEmitter.cpp:724,1014` 发射。
- **UE 5.6**：`Diffuse_Burley(:183)`、`Diffuse_Chan(:234-266)`（含 `g = saturate((1/18)·log2(2·rcp(a2)-1))`、Fd/retro 双瓣、`min(1,Lobe)`）、`D_GGX(:284-288)`、`D_GGXaniso(:292-305)`、`Vis_SmithJointApprox(:346-353)`、`F_Schlick(:376-389)`、`EnvBRDFApprox(:606-609)`、`SimpleClearCoatTransmittance(:706-741)`、`D_Charlie/Vis_Charlie(:670-700)`。
- **判定依据**：不是"没有正确公式"，而是"正确的公式在另一条路径上，主视图用了简化版"；两套并存导致同一材质在不同 pass 读数不一致。
- **落点**：把 `MahoEvaluateDefaultLit` 提升为唯一实现，主视图内联版本改为调用它；再把 `Diffuse_Burley` 与 `Diffuse_Chan` 作为可选漫反射模型。

#### M08 着色模型分层 —— 明显落后
- **Maho**：两套枚举——GPUDriven 5 个（DefaultLit=0/StylizedToon=1/SubsurfaceFoliage=2/Unlit=3/WaterOptical=4），由 `MeshFeatureModule.cpp:1419-1426` 静态断言钉死；Material 7 个（上述 5 + TranslucentGlass + CustomLighting，`MaterialTypes.h:106-112`，`ToString :257-268`）。后者未进入主视图光栅路径。
- **UE 5.6**：Substrate slab/operator 树，每 closure 独立 BSDF，层叠与闭包数自适应（`Engine/Shaders/Private/Substrate/`）。
- **判定依据**：加一层清漆/布料需改两处枚举 + 两套 GLSL，属结构性维护成本。
- **落点**：短期先"收口到一套枚举 + 一套 GLSL"，Substrate 式分层列为 P2。

#### M09 贴花 —— 明显落后
- **Maho**：无 Deferred Decal / DBuffer（全仓检索零命中）。
- **UE 5.6**：DeferredDecal pass（DBuffer + 逐贴花投影与混合）。
- **影响**：弹孔、血迹、湿痕、地面贴花只能烘进材质或额外 draw，批次与内存双劣化。

### 3.1.3 GI 与反射（M10–M11）

#### M10 间接漫反射 —— 代差 2 代+
- **Maho 已有（SurfaceCache）**：6 向卡片（`ISurfaceCache.h:102`）；分辨率梯 16..128、`KSurfaceCardTexelsPerUnit = 64`（`:105-114`）；长宽比偏置移植自 `LumenMeshCards.cpp:1235-1287`（`:217-269`，保留 2500 距离惩罚 `:30`）；物理页 128/虚拟页 127/边框 0.5 texel（`:132-147`）；res level 3..11（`:150-156`）；`CardLookup[6]` 80B 六断言（`:1854-1974`）；`TransformCardObb` 移植自 `MeshCardRepresentation.h:114-141`（`:1756-1806`）；`SqrtAlbedo`（`:1649-1666`）；L2 SH + `CosThetaAO` 锥移植自 `SHCommon.ush:291-336`（`:1456-1516,5061-5094`）；时域 `FramesAccumulated/SecondMoment/Kappa`（`:2305-2387`）。
- **Maho shader 侧**：8×8 tile relight（`SurfaceCacheShaders.h:590-609`）；1-bounce 余弦半球 + 逐方向重投影 + 深度门限 + 上一帧辐射图（`:526-587`，方向上限 9 `:571`）；天光（`:672-684`）；`CosThetaAO` 由 SDF clipmap 采样（`:513-524`）；legacy `BounceFactor`（`:686-699`）。
- **Maho 缺口**：默认游戏从未调用（仅示例工程与插件自身）；主视图间接光为常量半球（`GPUDrivenShaders.h:1467-1475,1897,2141`）。
- **UE 5.6**：SPG 16px + 8×8 八面体 + 自适应探针 + 时域 10 帧 + 空域滤波（`LumenScreenProbeGather.cpp:52-58,68-71,84,217-250,426-429`）；Radiance Cache 4 clipmap/2500m/48³/32²（`:562-605`）；追踪阶梯（`LumenSoftwareRayTracing.ush:811-825,889-895`）；Radiosity 多跳（`LumenRadiosity.cpp:19-23,27-41,59-78,146-149,510-542`）。
- **判定依据**：零件齐、装配缺；缺屏幕探针、辐射缓存、阶梯调度、去噪、接线五件。
- **影响**：暗部无色彩渗透、材质发灰、室内外过渡断层。

#### M11 反射 —— 代差 2 代+
- **Maho**：仅水面 20 步世界空间 SSR，步长二次增长 `0.55+1.05i+0.52i²`（`WaterShaders.h:174`）；命中判定在**米**而非深度编码（`:193-200`，注释解释为何不能用 raw depth compare）；置信度按屏幕边界 + 步数淡出（`:205-208`）；天空 cube 混合（`:299-307`）。不透明表面无 SSR、无粗糙度、无去噪。
- **UE 5.6**：粗糙度自适应追踪距离 + 辐射缓存权重（`LumenReflections.cpp:64-95,107-179`）；8×8 tile 分类（`:461,750-757`）；时域/空域去噪（`:924-983,1019-1090`）；SurfaceCache 回退与远场（`:1188-1189,1227-1269`）。
- **判定依据**：水面那份实现质量不低（用米做深度比较是正确做法），但只服务一个表面。
- **影响**：湿地面/玻璃/金属只能靠假 cubemap；金属感整体塌陷。

### 3.1.4 抗锯齿与后处理（M12–M15）

#### M12 抗锯齿 / 时序升采样 —— 代差 2 代+
- **Maho**：FXAA 3.11 Quality（`IPostProcess.h:628-735`）——亮度取 alpha（`:644`）、3×3 + 二阶导数（`:677-682`）、12 步端点搜索（`:640,700-718`）、亚像素项（`:725-732`）、双阈值（`:666-670`）；RenderKit 另有一版简化 FXAA（`RenderKitModule.cpp:328-352`，注释说明因 HDR alpha 被占用）。全仓无 TAA/TSR/jitter/velocity/history 符号；`RDGBuilder.h:47` 仅假设语气提及。
- **UE 5.6**：五 pass（`TemporalSuperResolution.cpp:1396-1400`）；16 帧历史（`:43-47`）；速度加权钳制（`:285-303,1191-1194`）；着色拒绝（`:121-198`）；重投影场（`:265-283`）；薄几何（`:979-1050,1588-1600`）；卷积网络（`:583-680`；`TSRConvolutionNetwork.ush`）；深度速度分析（`TSRDepthVelocityAnalysis.ush`）。
- **判定依据**：FXAA 不产生新信息，因此既不能升采样也不能消除高光闪烁。
- **落点**：先 TAA（速度缓冲 → jitter/历史/邻域钳制 → disocclusion），TSR 卷积网络列为"最后 10%"。

#### M13 运动模糊 / 景深 / 局部曝光 —— 代差 2 代+
- **Maho**：参数块 192B 内只有泛光/曝光/色调/调色/暗角/FXAA（`IPostProcess.h:217-243`），三项全无。
- **UE 5.6**：Local Exposure 双边网格（`PostProcessLocalExposure.cpp:31-105`）；Diaphragm DOF scatter-as-gather（`DiaphragmDOF.cpp`，126KB）；Motion Blur 重建滤波（`PostProcessMotionBlur.cpp`，57KB）。
- **依赖**：Motion Blur 与 TAA 共用速度缓冲，因此顺序必须是"先 TAA 后运动模糊"。

#### M14 后处理参数空间混合 —— 明显落后
- **Maho**：单一 `FPostProcessParams`（`IPostProcess.h:87-162`），无体积、无优先级、无空间混合、无覆盖位。
- **UE 5.6**：`LocalWeight *= 1 - DistanceToPoint/BlendRadius`、超半径置 0、`bIsUnbound` 跳过衰减（`World.cpp:10702-10734`）；逐体积叠加（`:10757-10768`）；`LERP_PP` 逐属性覆盖 + Lerp（`SceneView.cpp:1602,1607`）；WeightedBlendables（`:1961-1990`）。
- **落点**：纯 CPU 改造 + 一次 uniform 上传，风险极低、艺术收益极高（分区调色是氛围设计主要手段）。

#### M15 色调映射 / 泛光 / 自动曝光 —— 基本对齐（P3）
- **Maho**：5 级泛光（`KBloomMipCount = 5`，`IPostProcess.h:55`）；Karis 平均（`:17-22`）；13-tap 下采样 + 9-tap tent 上采样（`:18-20`）；逐级权重 `{0.8,0.8,0.8,0.8,1.0}`（`:101`）；软膝 `Soft=clamp(L-T+K,0,2K)`、`Soft²/(4K)`（`:532-540`）；64 bin 直方图（`:58`）+ 像素级百分位裁剪（`:318-330`）；眼适应双向速率（`:117-119`）；AgX 真实 inset/outset（`:422-429`）、log2 窗口 -12..8（`:433-435`）、6 次单调多项式（`:441-454`）、单调肩部（`:459-468`）；ACES Hill（`:484-503`）；扩展 Reinhard（`:506-513`）；ASC-CDL + 白平衡 + 对比度枢轴 0.18（`:560-572`）；sRGB + IGN 抖动（`:543-556`）。
- **UE 5.6**：ACES + 显式 film 参数 + Local Exposure + FFT/SOG Bloom 双路径。
- **判定依据**：三套曲线都可选且 GPU 全闭环自动曝光，AgX 是真实现（不是"看起来像"的多项式）。唯一差距是缺局部曝光与 FFT 泛光。
- **注意**：默认游戏走的是 RenderKit 子集（12-tap 双环泛光 + 简化 FXAA），不是 PostProcess 插件完整链——这是另一处"装配不到位"。

### 3.1.5 底座与大气（M16–M18）

#### M16 HZB 与虚拟页表 —— 基本对齐（P1，战略资产）
- **Maho HZB**：Reverse-Z 保守 MIN 归约 + 16bit 定点量化方向契约（occluder floor / object near ceil）+ 奇偶尺寸 clamp-to-edge + 自适应级选择（`Hzb.h:9-32,80-100,148-211,278-298`）；`IsOccluded` 实例级已工作（`:223-272`）。
- **Maho VT**：位压缩页表（`PhysTileX:12|PhysTileY:12|ResidentMip:7|Valid:1`）+ 多层 + GLSL 解码 + LRU 迟滞 + GPU 页表光栅化 + 1/256 反馈抽稀（`IVirtualTexture.h:236-332,725-796,1393-1612`）。
- **UE 5.6**：页矩形测试（`PageOverlap.ush:200-240`）；页表 mip 链（`VirtualShadowMapArray.cpp:1928-1935`）；页池 LRU（`:1282-1300`）。
- **判定依据**：四件套（页表 + mip 链 + LRU 页池 + HZB 剔除）已有三件，缺口只在"用于阴影"。
- **战略含义**：这是全报告里最重要的"复用资产"，决定 VSM 是"改造"而非"重写"。

#### M17 大气 / 天空 —— 基本对齐（P3）
- **Maho**：Bruneton/Hillaire 三 LUT（Transmittance 256×64、MultiScattering 32×32、SkyView 192×108）（`IAtmosphere.h:57-138`）；32 步中点积分 + 归一化 HG（`AtmosphereMath.h:37-110`）；臭氧 tent + 550–600nm 带（`IAtmosphere.h:18-19,69-72`；`AtmosphereMath.h:85-93`）；解析高度雾三段数值稳（|x|<1e-4 极限、|x|<1e-2 级数、否则闭式，`AtmosphereMath.h:112-150`）；Froxel 指数切片（`:191-199`）；CPU 孪生可与 GPU 对拍。
- **UE 5.6**：三 LUT + AerialPerspective 相机 3D LUT（非线性深度切片 + `frac(NonLinSlice)` 抖动修边，`SkyAtmosphereCommon.ush:42-121,123-154`）。
- **缺口**：无 AerialPerspective 体积 → 远山不会被"洗白"到天空色，日落暖色不随距离累积，远景缺空气层次；无太阳盘/临边模型。

#### M18 体积雾 —— 代差 2 代+（P1）
- **Maho**：单趟前向列积分（`IAtmosphere.h:28`）；阴影来自 CSM atlas（`:325-329,516`）；无 `Reproject|Temporal|Blur|Filter` 命中。
- **UE 5.6**：`USE_TEMPORAL_REPROJECTION`（`VolumetricFog.usf:382`）；`InjectShadowedLocalLightCommon`（`:365`）；局域光逐体素阴影（`:456-470`）；材质体素（`:123-133`；`VolumetricFogVoxelization.usf`）。
- **判定依据**：三个机制（时间重投影、局域光注入、空间滤波）全缺，任一项都构成一代。
- **影响**：夜景"火把不照亮雾"；要么噪点要么步数极少；切片边界可见。

---

## 3.2 领域二：虚拟几何 / GPU-Driven / 虚拟纹理 / 自然系统

### 3.2.1 虚拟几何与 GPU-Driven（M19–M26）

#### M19 NanoMesh 离线 DAG 构建 —— 局部落后（P2）
- **Maho**：cluster 上限 128 tri/128 vert、LOD 层 ≤16（`INanoMesh.h:79-91`）；4-wide 设计动机与 `alignas(16)` 128B BFS 布局（`:125-149,630-680`）；21-bit/轴（3×21<64，单 64-bit run，`:158-161,975-978`）；页面描述含 v3 双口径（`:682-756`）；构建契约（`:896-920`）；Morton 分块（`NanoMeshBuilder.h:1102-1175`）；共享顶点图 + 岛/局部性边（`:1340-1412`）；边界锁定（`:1659,1691-1692,2049,2146-2147`）；属性 + 位置 QEM、边约束二次型、`OptimizeVolume`（`:1720-1785,2094-2098,2344`）；并行分组 + 严格确定性合并（`:1204-1256,2457`）；页面表（`:2529-2879`）。
- **UE 5.6**：4-wide fanout（`NaniteDefinitions.h:100-102`）；层次打包（`NaniteEncode.cpp:941-1002`）；`BVH_Cost/BVH_SortNodes/BuildHierarchyTopDown`（`:3386-3520`）；解码布局（`NaniteDataDecode.ush:687-722`）。
- **判定依据**：简化质量同级（QEM 属性保持甚至更显式）；差在 cluster 无材质量程、无 assembly/变换索引、无 skinning/foliage 通道、组划分更保守（8..32，层次更浅、页更大）。
- **影响**：多材质硬表面必须拆资产、跨材质组简化丢失、唯一资产数与显存上升；LOD 切换在材质边界出现"分块切换"。

#### M20 v3 载荷 ↔ 运行时 —— 明显落后（P1）
- **Maho 设计**：布局与三条理由（`NanoMeshCodec.h:64-117`）；量化规划含自动降级 100 次迭代（`:2203-2300`）；页块写入/读取（`:2330-2700,2718-2940`）；`DecodeSinglePageV3`（`:1704-1760`）；双口径与尺寸断言（`:3125-3144`）。
- **Maho 断裂**：流式按 v2 裸索引（`GPUDrivenModule.cpp:7428-7429,6969-6986,7309-7312`）；`DiskBytes|DecodeSinglePageV3|GpuBytes|QuantizationPrecision` 在 `Plugins/GPUDriven/**` 零命中。
- **UE 5.6**：页内自包含 + 运行时按页解码（`NaniteDataDecode.ush:687-722`），页格式/页表/流式同一套。
- **判定依据**：离线压缩了，运行时没消费——"设计已赢，实现未兑现"。
- **影响**：读盘与上传 2–4 倍；两套语义并存。

#### M21 4-wide 节点层 —— 基本对齐（P3）
- **Maho**：128B `alignas(16)`、BFS 扁平化（下钻=一次加法）、CPU 孪生同规则、`Self<=T<Parent`、线程数对比 `ComputeFlatCullThreads` vs `ComputeHierarchyCullThreads` 给出"≥5× 更少线程"（`NanoMeshHierarchy.h:22-36,470-521,611-680,633-657,747-922`）。
- **UE 5.6**：`NANITE_MAX_BVH_NODE_FANOUT_BITS` 拆 LocalNodeIndex/ChildIndex（`NaniteHierarchyTraversal.ush:60-200`）。
- **判定依据**：本体同级；UE 父记录 208B 四分片 + VSM 页表字段，Maho 128B 单节点 + BFS——差异只影响移植成本。

#### M22 GPU-Driven 剔除 —— 局部落后（P1）
- **Maho**：扁平 cull（64 线程/组、1 lane/instance）+ TLAS 门控 + 页未驻留跳过 + 节点候选掩码复检 + 视锥 + 单分母 LOD + 法线锥 + 5-tap HZB + HW/SW 分流 + 分桶 MDI（`GPUDrivenShaders.h:780-861,871-1080`）；单分母 cut 代数证明（`IGPUDriven.h:254-296`，实现 `:356-396`，扫描 `:444-505`）；节点层持久遍历（`GPUDrivenShaders.h:2762-3097`）；两相 HZB（`GPUDrivenModule.cpp:6108-6304`）；HZB 契约（`Hzb.h:9-32,80-100`）；精确球投影 + `findMSB`（`SphereProjection.h:19`；`GPUDrivenShaders.h:306-330,446`）。
- **UE 5.6**：四种剔除趟（`NaniteCulling.ush:9-12`）；MAIN/POST 由 C++ 驱动（`NaniteCullRaster.cpp:6444,6507`）；persistent threads（`NaniteHierarchyTraversal.ush:210-260,245`）；cluster batch（`NaniteClusterCulling.usf:603-660,639,656`）；HZB 逐 node（`:773`）；主趟未映射当遮挡（`NaniteCullingCommon.ush:448-449`）；per-view LOD（`NaniteClusterCulling.usf:300,319-338`）。
- **判定依据**：两段式等价正确但多付一次 range fetch + 投影 + 掩码读写；缺 cluster batch 是远场成本曲线的关键；无 VSM 剔除路径；线程数随实例数线性（`IGPUDriven.h:1075-1076,1117-1118`）。

#### M23 SW 光栅 + VisBuffer64 —— 局部落后（P1）
- **Maho**：64-bit 记录 `(depth32<<32)|visId32` 单次 `atomicMax`（`GPUDrivenShaders.h:3202-3203`）；4.8/256 定点、Top-Left、`SetupTriangle`（`:3206-3269`）；Rect 扫描（`:3271-3300`）；12-bit instance 上界（`:3168-3169,3317-3320`）；CPU 孪生（`SwRaster.h:13-49`）。
- **UE 5.6**：`FRasterTri`（`NaniteRasterizer.ush:5`）、`SetupTriangle`（`:28-130`）、`RasterizeTri_Rect`（`:133-200`）、`RectSingle`（`:183`）；64-bit 原子（`NaniteWritePixel.ush:29-31`）；早深度（`:48-59`）；SW 深度回写（`:27-28`）；tessellation patch SW（`NaniteCullRaster.cpp:5725-5779`）。
- **判定依据**：位级算法已对齐；缺 Scanline/8×8、cluster batch、SW 深度回写（Maho 靠独立 `EmitDepthTargets` 桥接，多一趟全屏写）。

#### M24 材质 Shading Bin —— 明显落后（P1）
- **Maho**：32 bin × 8 log2 深度桶（`MaterialTileBinning.h:45-54`）；桶号 `MaterialId % 32`、深度桶 log2（`:97-105`）；8×8 = 4 个 2×2 quad（`:53`）；`QuadSharesMaterial`（`:299-326`）；Bayer 4×4 LOD dither（`:259-290`）；classify pass（`GPUDrivenModule.cpp:8464`）。
- **UE 5.6**：四趟（`NaniteShadeBinning.usf:24-39`）；tile 32|8（`:33-39`）；VRS 半 tile（`:194-213`）；`SubTileMatch`（`:22`）；per-bin flags（`:55-63`）；gather4（`:31`）；`AllocateElements`（`:225`）。
- **判定依据**：Maho 解决"材质分支发散"但未解决"空 dispatch / bin 内一致性 / 着色率"。

#### M25 Programmable Raster / Foliage / Assembly / Displacement —— 代差 2 代+（P0）
- **Maho**：VisBuffer pass identity index + 四路 storage buffer 顶点拉取（`IGPUDriven.h:711-735`），不跑材质 VS/PS；alpha clip 仅在传统前向（`GPUDrivenShaders.h:1820-1914`）；`WPO|Spline|Tessellation|Assembly|Impostor|ProgrammableRaster` 零命中。
- **UE 5.6**：`r.Nanite.ProgrammableRaster`（`NaniteCullRaster.cpp:90-91`）；RasterMaterial 三路 proxy（`:5102-5145`）；WPO/Spline（`NaniteVertexDeformation.ush:12-40`）；tessellation patch（`NaniteCullRaster.cpp:5725-5779`）；Impostor（`NaniteImposter.ush:14-30`）。
- **判定依据**：这是"能不能用"的问题，不是"好不好看"。
- **影响**：虚拟几何只覆盖一半场景；Nanite Foliage/Impostor 完全缺失。

#### M26 虚拟几何流式 —— 局部落后（P1）
- **Maho**：固定字节预算页池；每视图 256 词反馈环（`GPUDrivenShaders.h:2576-2581`）；反馈 kernel 每实例一 lane 带视锥（`:2616-2659`）；异步 `ReadFileRange`（`GPUDrivenModule.cpp:7250-7312`）；批量 install/uninstall + O(1) Cluster→Page（`IGPUDriven.h:1100-1108`）；root 永驻 + LRU 驱逐。
- **UE 5.6**：`StreamOutRequests`/`FInitQueueCS`/`FNaniteStreamOutTraversalCS`（`NaniteStreamOut.cpp:48-88`）；页内节点按 fanout 拆线程（`NaniteStreaming.usf:93-99`）。
- **判定依据**：256 词太小、无请求排序、仍读 v2 未压缩页 → 切镜"糊一帧"风险高于 UE。

### 3.2.2 虚拟纹理（M27–M31）

#### M27 SVT 页表/反馈/流式/LRU —— 明显落后（P1）
- **Maho 已落地**：136×136 tile + border、多 mip `R32_UInt` 页表、零 staging/零 WaitIdle（`IVirtualTexture.h:18-28`）；128+4 border（`:59-72`）；4 层共享驻留（`:83-90`）；反馈环 4096 + 溢出可推导（`:103-120`）；32-bit 字段预算断言（`:137-168`）；反馈 token 3-bit slot + 5-bit generation 修掉"第 256 次注册静默失效"（`:184-214`）；单层冻结布局 / 多层 UE 15-bit 双轨（`:216-335`）；地址模式/各向异性 mip/IGN 抖动 + CPU 孪生（`:393-503,552-608`）；采样 snippet（`:1570-1736`）；异步预取 + in-flight 上限 + epoch 门控 + 二分堆 LRU + 迟滞 + 根页钉住（`VirtualTextureModule.cpp:197-200,3018-3024,3148,3441,3545-3549`）；三条分离预算 SVT 32 / 新 RVT 2 / 重绘 8（`IVirtualTexture.h:646-720`）。
- **UE 5.6**：GPU 反馈压缩（`VirtualTextureFeedbackResource.cpp:6,77-80`，compaction factor 16）；页表以 VS/PS 光栅绘制（`PageTableUpdate.usf:21-105`，`PS_1/2/4` 三通道变体）；请求列表（`UniqueRequestList.h`）；页池（`TexturePagePool.cpp`）。
- **判定依据**：去重与写入都在 CPU（memcpy + CopyBufferToTexture，`VirtualTextureModule.cpp:4344,4559,4583`），4096/帧 + CPU 成本成为瓶颈。

#### M28 物理池格式与压缩 —— 明显落后（P1，可量化）
- **Maho**：BC1(8:1)/BC5(4:1)/YCoCg-BC3(4:1) 编解码完整（`VirtualTextureCodec.h:118-124,471-545,713-760,802`），但**只用于 cook**；加载展开 RGBA8（`VirtualTextureModule.cpp:64-65`；`VirtualTextureCodec.h:411`）。
- **UE 5.6**：物理池按层直接持 BC1/BC5/BC7/ASTC；BC5 解包证明物理层是压缩的（`VirtualTextureCommon.ush:964-970`；`VirtualTextureCompress.usf`）。
- **判定依据**：同视觉下显存/带宽 4–8 倍，直接压低可驻留页数。

#### M29 各向异性过滤 —— 局部落后（P1）
- **Maho**：只有 mip 级各向异性（`IVirtualTexture.h:407-424,484-503`）；采样本体单次双线性（`:1674`）。
- **UE 5.6**：`TextureVirtualSampleAniso` 多 tap、trilinear 两级各一次（`VirtualTextureCommon.ush:815-860,837,850`），关闭时退回双线性（`:862-872`）。
- **影响**：掠射角地面/道路糊化与拉丝。

#### M30 Adaptive VT —— 明显落后（P2）
- **Maho**：无；每虚拟纹理一张固定页表、全纹理统一 mip。
- **UE 5.6**：`ApplyAdaptivePageTableUniform` 查间接图取 `XOffsetInPages/YOffsetInPages/MaxLevel`，并把 `AdaptiveLevelBias` 施加到 mip（`VirtualTextureCommon.ush:294-330`；`AdaptiveVirtualTexture.cpp`）。

#### M31 RVT 集成 —— 局部落后（P2）
- **Maho**：Terrain 原生 bake provider（compute 逐页 + 4px border + 逐层，`TerrainModule.cpp:184-233`；`TerrainShaders.h:363-430`）；`MarkRegionDirty` 局部重烘（`IVirtualTexture.h:1377-1379,1498-1507`）；重绘优先于新页（`VirtualTextureModule.cpp:3286-3324`）；独立 `VirtualTexture.SceneBake` 阶段在 Scene3D 后（`:1312-1321`）；provider 三态对齐 UE 语义（`IVirtualTexture.h:1200-1215`）。
- **UE 5.6**：RVT 与 Landscape/Decal/Grass 全链路；RVT 体积；decal 写回；grass 输出。
- **缺口**：无 Decal 写 RVT、无 Grass 输出 RVT、无 RVT 体积 actor；动态痕迹无法持久化。

### 3.2.3 自然系统（M32–M37）

#### M32 地形渲染 —— 局部落后（P2）
- **Maho**：CDLOD 四叉树 + 顶点连续 morph（`TerrainShaders.h:12-22,76-83`；`TerrainCdlod.h:948-982`）；四叉树 cut（`TerrainCdlod.h:821-947`）；8 层 Height-Lerp + triplanar（`ITerrain.h:18-23,64,143,152-158`）；tile min/max 金字塔（`:138-293`）；8 通道 splat（`:295-460`）；RVT 采样/烘焙（`TerrainShaders.h:273-355,363-430`）；部分上传（`TerrainModule.cpp:332,839-932,994-1000`）。
- **UE 5.6**：Nanite Landscape（`LandscapeComponent.h:519`；`Landscape.h:542-545`）；VirtualHeightfieldMesh；默认 8 层（`LandscapeSettings.h:86`）；碰撞（`LandscapeComponent.h:512,1287`）。
- **判定依据**：视觉基本对齐（无裂缝、混合成熟）；**UE 默认就是 8 层，Maho 的 8 层不是代差**；缺 Nanite 地形与洞穴/悬崖体。

#### M33 地形碰撞 —— 代差 2 代+（P0）
- **Maho**：Terrain 全目录 `Collision|Physics|Raycast|Trace` 零命中；Physics 插件 `Heightfield|Terrain` 零命中。
- **UE 5.6**：`ULandscapeHeightfieldCollisionComponent`，逐组件高度图构造查询（每 quad 两三角 + 高度插值），不生成三角网格（`LandscapeComponent.h:512,1287`）。
- **判定依据**：可玩性阻断；且越晚补，越多系统要改接口。

#### M34 水体 —— 明显落后（P1）
- **Maho**：8 波 Gerstner + Jacobian 钳制（`IWater.h:67,115-149`；`WaterMath.h:89-111,136-144`）；Vlachos 双相（`IWater.h:21,566-590`；`WaterShaders.h:1180-1218`）；Beer-Lambert（`IWater.h:590-611`；`WaterShaders.h:1220-1233`）；折射/深度校正/焦散/泡沫/反射（`WaterShaders.h:95-102,188-293`）；变体与 PSO（`WaterModule.cpp:66-69,409-438`）；网格 96² 上限 512（`IWater.h:199-200`；`WaterMath.h:84`）。
- **UE 5.6**：Gerstner + `GetWaveHeightAtPosition`（`GerstnerWaterWaves.cpp:62`）；WaterInfoTexture（`WaterBrushManager.h:188`；`WaterInfoFinalize.usf`；`WaterInfoMerge.usf`）；四叉树网格（`WaterQuadTree*.usf`）；浮力（`BuoyancyComponent.cpp`）。
- **判定依据**：着色不弱，几何与系统层落后。

#### M35 植被 —— 明显落后（P1）
- **Maho**：GPU 放置（3 环）+ MDI + 风 `bend·h²` + 128² 交互场（弹性恢复 + 整 texel 重投影）+ 接缝/逆光（`IFoliage.h:9-42,72-83,723-763,1089-1215`；`FoliageShaders.h:231-287,344-354`）；`FoliageInstanced` 写入 VisBuffer（`FoliageModule.cpp:117-119,1254-1335`）。
- **UE 5.6**：每类型距离剔除 + PerInstanceFade + HLOD（`FoliageType.h:292-296,606-609,634-638`）；WPO（`NaniteVertexDeformation.ush:12-40`）；Nanite Impostor（`NaniteImposter.ush:14-30`）。
- **判定依据**：`LOD|Impostor|Billboard|CullDistance` 零命中；零 LOD/零 Impostor/无 pivot-painter 层级风/无每实例剔除。

#### M36 PCG —— 明显落后（P2）
- **Maho**：Bridson Poisson-disk（`MinSpacing/√2` 网格 + `dist²<r²` 拒绝）+ dominant 抑制 + understory boost + 硬过滤 + 排除样条 + 确定性全序（`IPCGScatter.h:24-39`；`ScatterEngine.h` 918 行）；离线烘 `.masset`（`AssetBakery.h`）。
- **UE 5.6**：图框架（`PCGComponent.cpp`；`PCGComputeGraph.cpp`；`PCGComputeKernel.cpp`；`PCGDataForGPU.cpp`；`PCGSplineData.cpp`；`PCGLandscapeSplineData.cpp`）。
- **判定依据**：散布质量达标，缺"可编排 + GPU 化 + 运行时/分区"。

#### M37 体积云 —— 局部落后（P1）
- **Maho**：64³/32³ 自烘焙、三阶多散射 + 双瓣 HG、4×4 Bayer + 重投影 + 3×3 clamp + 去遮挡（`IVolumetricCloud.h:8-33,61-130`；`VolumetricCloudShaders.h:605-694`）；CloudShadowMap（`:383-423`）；空域跳过 1.6×。
- **UE 5.6**：独立 EMPTY_SPACE_SKIPPING CS（`VolumetricCloud.usf:34-36`）；ADVANCED_PHASE/MULTISCATTERING（`:278-300`）；大气/VSM 遮蔽（`:304-320`）；half/quarter-res + checkerboard + 双边升采样。
- **判定依据**：骨架同级；差在卷积质量、无材质图、与 AP/VSM 未耦合。

---

## 3.3 领域三：物理 / 角色运动 / 骨骼动画 / VFX / 音频 / UI

### 3.3.1 物理与角色运动（M38–M44）

#### M38 窄相形状与 GJK/EPA —— 代差 2 代+（P0）
- **Maho**：仅 AABB 静态盒（`IPhysics.h:212`）与静态三角网（`:286`）；BVH2 中位切分 + `nth_element`（`PhysicsModule.cpp:650,747`）、叶 ≤4（`:94`）、固定 64 深栈（`:100,801`）；解析核 `ClosestPointOnTriangle(:289)`、`ClosestPointSegmentSegment(:353)`、`ClosestSegmentTriangle(:464)`、Möller-Trumbore(:507)、射线-AABB(:558)、线段-扩张 AABB(:597)；胶囊-盒手写特例（`:855-928`，最便宜面逃逸 `:896-918`）；胶囊-三角只保留最深点（`:2099-2178`，`:2135`）。
- **UE 5.6**：`GJKIntersectionSimd`(:147)、支撑函数对(:181-185)、厚度膨胀终止(:187)、`VectorSimplexFindClosestToOrigin`(:194)、迭代 32(:176)、`GJKRaycast2Impl`(:1874)；`EPA`(:443)、`EEPAResult`(:420-427)、`ComputeEPAResults`(:377-418)、`ArraySizeEPA=16`(:15)；`ConvexContactPoint`(:10) + `FConvexFeature Features[2]`(:62) + `ConvexFeature.h`；形状族 `ImplicitObjectUnion/HeightField/Scaled/Transformed`。
- **判定依据**：无凸包/高度场/一般凸-凸；单点流形导致多接触场景只能取最深点。
- **影响**：任意凸体（武器、载具、破碎块）无法参与碰撞；接触抖动/穿插；这正是 Maho 需要 6 次残余去穿（`:103`）的根因。

#### M39 Swept / CCD —— 代差 2 代+（P0）
- **Maho**：`StepCharacterMovement`(:2551) 计算 `MaxStepTravel = 0.5×Radius`(:2610)，子步数 ceil 后硬钳 8(:2620，常量 :106)；无扫掠、无 TOI。
- **UE 5.6**：`FSimSweepParticleHit`(:17) + `HitTOI`(:57) + `TSimSweepSQVisitor::Sweep`(:102，TOI 排序 :199)；`GenerateCollisionCCD`(`ParticlePairMidPhase.h:104`)、`IsCCD`(:371)、`:407` 启用判定；`GJKRaycast2Impl`(`GJK.h:1874`)。
- **判定依据**：单帧位移超过 `8×0.5R = 4R` 即隧穿（R=0.38m 时约 45m/s @30fps）。
- **落点**：把"离散位移"换成"沿位移求首个 TOI + 对剩余位移循环"，复用现有 `ClosestSegmentTriangle` 与线段-扩张 AABB。

#### M40 碰撞通道 / Overlap / Trigger —— 明显落后（P1）
- **Maho**：单一 `LayerMask` 与运算（`IPhysics.h:94,128,179,230,234`；`PhysicsModule.cpp:2193,2214`）；`bBlockNav`(:96) 只服务导航；整份头文件只有 Raycast/LineOfSight/MoveCapsule/StepCharacterMovement 四个查询，无 Overlap/Trigger/事件。
- **UE 5.6**：`CollisionFilter.h`/`CollisionFilterBits.h`/`CollisionConstraintFlags.h` 通道响应矩阵；`CollisionVisitor.h`/`BasicCollisionDetector.h` 的 overlap/block 遍历；Engine 层 `FCollisionResponseContainer`（Block/Overlap/Ignore）。
- **影响**：无法表达"子弹穿玻璃但被金属挡""进入区域触发剧情""伤害体积"。

#### M41 刚体动力学 / 约束 / Ragdoll —— 代差 2 代+（P0）
- **Maho**：完全没有；`IPhysicsService` 全 `const`（`IPhysics.h:233,240,269,334`）；无质量/惯量/冲量/约束/积分状态；文件内 `RigidBody|Mass|Inertia|Impulse|Constraint|Ragdoll` 仅命中注释。
- **UE 5.6**：`XPBDCorotatedConstraints`(λ/μ 预计算 :34-38、measure 与翻转预处理 :41-49)；`XPBDBending/Spring/Volume/LongRange`；`PBDJointConstraints`；摩擦锚点复用（`PBDCollisionConstraint.cpp:35-37,44,1148-1195`）；`PBDRigidClustering`；`AnimNode_RigidBody`。
- **影响**：掉落、可推箱、破碎、布娃娃全缺；且需约束求解器与休眠/岛管理，上层脚本无法高效补齐。

#### M42 物理材质 —— 明显落后（P1）
- **Maho**：`ESurfaceType` 7 值（Concrete/Metal/Wood/Water/Glass/Dirt/Rubber，`IPhysics.h:73-82`），仅用于命中音效路由（`IAudio.h:194`）；无摩擦/弹性/合并规则。
- **UE 5.6**：Chaos 材质 Friction/Restitution + 合并模式；接触求解按材质更新摩擦（`PBDCollisionConstraint.cpp:479`）。
- **影响**：冰面/泥地/橡胶无差异化手感；滑动/反弹写死在控制器。

#### M43 角色运动地形适配 —— 明显落后（P1）
- **Maho**：`StepCharacterSubStep`(:2429-2549) 顺序：重力/落地清零(:2439-2452) → 水平 `MoveWithSlide`(:2383)（可行走面沿法线爬升、陡面滑墙、被挡则 `TryStepUp`(:2283) 加 MaxStepHeight 重试）→ 竖直后最多 6 次沿真实法线去穿(:2476-2503，落地判定 `>= WalkCos` :2488) → 残差水平去穿(`ResolveHorizontalPenetration:2245`) → `SnapToGround`(:2523，守卫 :2525)；子步切分(:2606-2630)；配置清洗 `MakeCharacterStepContext`(:931-965) 对 NaN/负值钳制；确定性由 `IPhysics.h:304` "两次 120 步 memcmp==0" 门禁。
- **UE 5.6**：`PhysWalking`(:5529) 迭代到 `MaxSimulationIterations`(:5562)、动态步长(:5566)、`CalcVelocity`(:5586)、`ApplyRootMotionToVelocity`(:5590)、`MoveAlongFloor`(:5614)；`StepUp`(:7377) 头顶早退(:7393)、步高按 floor dist 修正(:7406-7418)、`FScopedCapsuleMovement` 可回滚(:7439)、先垂直(:7444)再水平(:7455)、失败 Revert(:7455 附近)；`ComputeGroundMovementDelta`(:5369)、`AdjustFloorHeight`(:6121)、`ComputeFloorDist`(:6876)、`FloorSweepTest`(:7152)、`ComputePerchResult`(:7307)、`GetLedgeMove`(:5197)/`CheckLedgeDirection`(:5171)。Mover 插件把其拆成可组合库：`ComputeControlledGroundMove`/`TryMoveToStepUp`/`TryMoveToAdjustHeightAboveFloor`/`TryWalkToSlideAlongSurface`/`ComputeDeflectedMoveOntoRamp`/`TestMoveToAdjustToFloor`（`GroundMovementUtils.h:85-124`）、`FFloorCheckResult`（`FloorQueryUtils.h:22`）、`MovementModeStateMachine.h`、`LayeredMove.h`。
- **判定依据**：Maho 的几何消解是扎实的（纯函数、确定性、无隐藏状态），缺的是**速度模型**（加速度/摩擦/刹车）、**栖边与掉边判定**、**floor dist 滞回带与步高修正**。
- **影响**：上坡加速/下坡刹停手感缺失；台阶边缘站不住；极窄台阶反复失败；每子步最多 6 次全量查询（无 floor 缓存）。

#### M44 运动模式 / 基座 / 网络预测 —— 代差 2 代+（P2）
- **Maho**：仅 `Walking/Falling/Flying`（`IPhysics.h:133-138`）；无游泳/蹲伏/移动基座/根运动消费/网络预测。
- **UE 5.6**：`PhysSwimming`(:4503)、`StartSwimming`(:4623)、`Swim`(:4659)、`CheckWaterJump`(:6652)、`PhysFlying`(:4327)、`PhysFalling`(:4779)+`LimitAirControl`(:5144)、`Crouch/UnCrouch`(:3158/:3251)、`MovementBase`(:2349,2447)、`ApplyRootMotionToVelocity`(:4407)、`FSavedMove/ServerMove`(:9870)/`SmoothCorrection`(:7994)、异步物理(:13262)。
- **判定依据**：这是"玩法覆盖面"缺口，不阻塞单机核心流程，故 P2 而非 P0。

### 3.3.2 骨骼动画（M45–M51）

#### M45 压缩与误差度量 —— 明显落后（P1）
- **Maho**：`SampleBoneTrack`(:636-725) 二分(:698-712)、位置/缩放线性、旋转最短路径 slerp(:722)、循环闭合段插值(:682-695)；`HarvestNotifies`(:749)、点事件/状态同构(:509-518)；`ExtractRootMotionDelta`(:786)；压缩 `KSmallestThreeChannelBits = 10`(:146)、`PackSmallestThreeQuat`(:200)/`Unpack`(:242)、`PackFixed32NoW` 11/11/10(:281)/`Unpack`(:307)、`QuantizeUnitToBits`(:129)/`Dequantize`(:139)。
- **UE 5.6**：ACL 引入 `transform_error_metrics.h`/`track_error.h`（`AnimBoneCompressionCodec_ACLBase.cpp:21-24`）、`CompressionLevel = ACLCL_Automatic`(:65)、`SerializeCompressedData`(:33)；`ACLDatabase` 跨片段共享；`AnimCurveCompressionCodec_ACL`。
- **判定依据**：无"误差预算 → 比特分配"的搜索，固定 10bit 对静止/慢速轨道纯浪费。

#### M46 GPU 蒙皮 + 上一帧缓存 —— 代差 2 代+（P0）
- **Maho**：`SkinMeshCpu`(:1727-1823) 单遍 `bSkinPrevious`(:1732)、上一帧分支(:1777-1790)、法线用左上 3×3(:1768-1774)、权重归一修补(:1801-1809)；`IAnimationService::SkinCpu`（`IAnimation.h:124`）→ `AnimationModule.cpp:1141`；`VertexFactory.h:59-60` 只预留语义、`EVertexFactoryPassType` 只有 Default/PositionOnly(:230-234)；RenderKit `BoneIndices|BoneWeights|Skin` 零命中。
- **UE 5.6**：`GpuSkinVertexFactory.ush:526,552,555,593,321,343,506-519,537`；`GpuSkinCommon.ush:30,34,38,113`（布局必须与 `GpuSkinCacheComputeShader.usf` 一致）。
- **判定依据**：无骨骼矩阵纹理、无蒙皮 CS、无上一帧矩阵上传契约。

#### M47 Inertialization / Dead Blending —— 局部落后（P2）
- **Maho**：`BuildInertializationQuintic`(:1026-1080)：抗过冲时长钳制 `-5·x0/v0`(:1043-1051)、抗振铃初加速度钳制(:1054-1059)；求值(:1083)、标量/向量/四元数三形态(:1112,1120,1152)、捕获(:1197)、推进(:1234)、应用(:1258)。
- **UE 5.6**：`CalcInertialFloat`(109)、`IgnoreVelocity` CVar(:26)、参数 ensure(:140)；DeadBlending `ExtrapolateTranslation/Rotation/Scale/Curve`(148/166/184/202)、`InitFrom`(284)、全局开关(:19)。
- **判定依据**：缺历史帧外插，极端速度突变收尾"拉丝"；成本低、收益直观。

#### M48 Control Rig / PBIK / Foot Locking —— 代差 2 代+（P1）
- **Maho**：`SolveTwoBoneIK`(:1338，余弦定理 + 极向量 + 拉伸上限)、`SolveFabrik`(:1501)；图 IR 6 节点（SequencePlayer/BlendSpace1D/TwoWayBlend/LayeredBlend/Inertialize/TwoBoneIK，`AnimGraphIR.h:40-48`）；求值 `AnimationModule.cpp:1331`、IK 节点 `:1218`。
- **UE 5.6**：`PBIKSolver.cpp`（骨骼/约束/effector/拉伸）、`RigUnit_PBIK.cpp`、ControlRig/RigVM、MotionWarping。
- **影响**：脚锁定/双手对齐/爬墙手部对齐缺失；斜坡台阶脚悬空或陷地，3A 观感最容易被抓。

#### M49 PoseSearch / Motion Matching —— 明显落后（P1）
- **Maho**：`FPoseSearchDatabase`(:1868)；MAD 归一化 + `KMinFeatureMeanDeviation = 0.1`(:58,1982，注释解释常数通道会致 1e30 代价 `:1858-1863`)；逐维权重 + 调用期覆盖(:2031)、样本 `CostAddend`(:2068)；`FindNearest`(:2020) 全样本线性扫描(:2052)、有序插入保持严格弱序(:2070-2094)。
- **UE 5.6**：`FKDTree::Construct`(:311)、六种 `FindNeighbors`(:313-322)、`FFilteredKNNMaxHeapResultSet`(:258)；`FVPTree`(:174)、`Construct`(:177)、`FindNeighbors`(:201)、双子树剪枝(:310,331)；`FPoseSearchCost`(:24-31，Notify/ContinuingPose/ContinuingInteraction)；轨迹通道默认 -0.4s/0s/+0.35s/+0.7s 采样(`PoseSearchFeatureChannel_Trajectory.cpp:22-40`)。
- **判定依据**：代价公式正确、归一化稳健、确定性排序正确；缺索引、缺轨迹 schema、缺"继续姿势"惩罚。

#### M50 Montage / Root Motion / Sync / BlendSpace —— 明显落后（P1）
- **Maho**：序列采样 + Notify/状态(:509-518) + 根运动(:786) + 一维混合空间(`AnimGraphIR.h:43`，Y 轴预留 :53)；`AnimGraphIR.h:305` 只有 `MontageSlotIndex` 字段，无 slot/section/淡入淡出实现；无同步标记、无二维混合空间。
- **UE 5.6**：AnimMontage（Section/Slot/BlendIn-Out/MontageBlend）、RootMotionSourceGroup、SyncMarker、BlendSpace1D/2D、NotifyState 与分支点。
- **影响**：连招/上半身覆盖/脚步相位对齐全缺；攻击连段与转身启停滑步。

#### M51 双四元数蒙皮 —— 基本对齐（P3，明确不补）
- **Maho**：LBS（`AnimationTypes.h:1727`）。
- **UE 5.6**：有 `TDualQuat`（`DualQuat.h:18`），但 GPU 蒙皮同为 LBS（`GpuSkinVertexFactory.ush:526-566`），本版本未启用 DQS。
- **判定依据**：这不是 UE 的优势项，误判会导致无效投入。糖果纸应由骨骼影响数、权重质量与 PBIK 修正解决。

### 3.3.3 VFX（M52–M55）

#### M52 GPU 粒子全管线 —— 代差 2 代+（P0）
- **Maho**：CPU 单循环 `IntegrateEmitterUnlocked`(:505-576)：淘汰(:522-530)、重力(:535)、curl(:537-542)、显式阻尼(:513,544)、SDF 碰撞(:548-567)、写状态(:569-573)；`Tick`(:578) 实例推进/取模/爆发(:622-661)；`BuildRenderBatch`(:692-833) 两遍扫描(:702-724,732-825)；上限 `KVfxMaxParticlesPerEmitter = 16384`、`KVfxMaxEmittersPerSystem = 32`、`KVfxMaxLiveInstances = 256`(`IVFX.h:38-42`)。
- **UE 5.6**：`NiagaraGpuComputeDispatch.cpp:182,192-199,205-217,47-50`；`NiagaraSortKeyGen.usf:10-14,30-38`；`NiagaraDrawIndirectArgsGen.usf:10-16,43`；`NiagaraDispatchIndirectArgsGen.usf`；`GPUSortManager.cpp`。
- **判定依据**：无 GPU 模拟/计数压缩/排序/间接参数，规模被 CPU 卡在万级。

#### M53 碰撞 —— 代差 2 代+（P1）
- **Maho**：单 C 函数指针 `FVfxSdfSampleFn`(`IVFX.h:174`)，每粒子每帧一次；命中后沿法线推出 + 只反射内法向分量(`VFXModule.cpp:548-567`，`:562`——这个细节做对了，火花会沿墙滑)。
- **UE 5.6**：`NiagaraAsyncGpuTraceCommon.ush` + `NiagaraAsyncGpuTraceHelper.cpp:292`（Global SDF 判定）、`NiagaraDataInterfaceCollisionQuery.cpp`、`NiagaraDataInterfaceNeighborGrid3D.cpp`、深度缓冲碰撞。
- **影响**：粒子穿墙、贴地不正确；CPU 回调无法并行。

#### M54 渲染器 / 材质 / 软粒子 —— 明显落后（P1）
- **Maho**：仅 `SpriteBillboard`/`Ribbon`(`IVFX.h:81-86`)；材质 64 位 GUID 占位无绑定(:125-126)；Ribbon 每存活粒子一对顶点(:715)、切线取相邻(:762-787)、侧向量固定轴叉乘(:788-793)、U 用发射序数(:795-797)；无 Mesh/Volume/Decal、无软粒子。
- **UE 5.6**：Sprite/Mesh/Ribbon/Volume/Decal/Light 多渲染器；Ribbon GPU 聚合/排序/顶点精简（`NiagaraRibbonAggregationApply.usf`、`NiagaraRibbonSortParticles.usf`、`NiagaraRibbonVertexReduction*.usf`）；软粒子 Depth Fade。
- **影响**：无网格粒子/贴花/体积照明；拖尾 UV 随粒子数拉伸（速度变化贴图被拉长）。

#### M55 Grid 流体 / 邻居网格 —— 代差 2 代+（P2）
- **Maho**：完全无。
- **UE 5.6**：Grid2D/3DCollection DI、NeighborGrid3D、NiagaraFluids 插件。
- **影响**：无流体/体积烟雾/群集邻居查询。

### 3.3.4 音频（M56–M60）

#### M56 设备后端与线程模型 —— 代差 2 代+（P0）
- **Maho**：`AudioModule.cpp:13` 直言"owns no thread and no device"；`MixBlock`(:964) 在 `unique_lock` 下(:972)；`IAudio.h:241-246` 明确遮挡回调不得重入（"deadlocks, by design"）。
- **UE 5.6**：`AudioMixerPlatformXAudio2.cpp:57` 线程亲和；`:105-111` `OnBufferEnd → ReadNextBuffer`；`:261-265` 输出环形缓冲；`:163-183` 设备切换；另有 CoreAudio/WASAPI。
- **判定依据**：当前不出声；持锁混音 + 主线程拉取会爆音/断流。

#### M57 空间化 —— 代差 2 代+（P1）
- **Maho**：`Pan = clamp(dot(方向, Right))`(:1092)、角度映射 cos/sin(:1095-1097)、中心 0.707(:66)；距离衰减反距离 × 线性 taper(:704-725)；监听者基向量每块重正交化(:990-1015)。
- **UE 5.6**：`ITDSpatializer.cpp:36-41`（ILD 开关）、`:51-52`（按头宽/声速算最大延迟）、`:14-30`（声速/头宽/插值时间）；ResonanceAudio HRTF/Ambisonics（SADIE 数据库 + `ambisonic_binaural_decoder.h`）。
- **影响**：只有左右摆动，无前后/仰角线索。

#### M58 遮挡与混响 —— 代差 2 代+（P1）
- **Maho**：一阶低通 20k→500Hz 指数插值(:59-60,1112-1114) + 增益 `1-0.65·Occ`(:1111)；总线直接求和(:1224-1230)，无插入点。
- **UE 5.6**：Submix 效果链；`FConvolutionReverb`(`ConvolutionReverb.h:142`)、`SetSettings`(:163)、`ProcessAudio`(:169-170)、`SetConvolutionAlgorithm`(:224)、`ProcessAudioBlock`(:226)、通道格式转换(:184-207)；AudioModulation；Metasound 图。
- **影响**：室内外无差别，枪声没有空间尾巴。

#### M59 流式与解压缩 —— 代差 2 代+（P1）
- **Maho**：`KMaxClipFrames = 48000*1200`(:55)、`RegisterPcmClip`(:344)；重采样两点线性(:1181-1206)；推进 `Pitch·ClipRate·FrameSeconds`(:1130-1131)；无解码/流式/变速不变调。
- **UE 5.6**：`FDecodeAudioTaskData`/`FDecodeAudioTaskResults`(`AudioMixerSourceDecode.h:50,125`)；Opus/Vorbis/ADPCM/Bink/Rad 解码器；源缓冲预取。
- **影响**：1 小时音乐约 1.3GB float；包体与 IO 双输。

#### M60 并发 / 虚拟化 / 动态范围 —— 局部落后（P2）
- **Maho**：每总线 `MaxVoices` + 三抢占规则(`IAudio.h:91-96`，实现 `AudioModule.cpp:739`)、侧链闪避(:107-114，实现 :1017-1036)、动态处理只有削波计数(:1238-1241)。
- **UE 5.6**：并发组（限额/音量衰减/闪避）、声源虚拟化、优先级、Submix 压缩器/Limiter。
- **影响**：超限声源被硬砍会"突然消失"；峰值只能硬削。

### 3.3.5 UI（M61–M63）

#### M61 布局 —— 代差 2 代+（P1）
- **Maho**：`UIFeatureModule.cpp:6-9` 私有 ImGui 1.91.9；每帧 `NewFrame`(:1146) 重放值树；`FlattenDrawData`(:997)、顶点(:1027)、索引(:1038)、裁剪(:1054-1059)；值树 `IUI.h:362-392,377`；16 控件(:42-60)；无布局容器。
- **UE 5.6**：`SWidget.cpp:669,674,946,1762,1778`；`SInvalidationPanel.cpp:113-115`；`SRetainerWidget.cpp`。
- **判定依据**：立即模式无法跳过未变化子树。

#### M62 字体与文本整形 —— 代差 2 代+（P1）
- **Maho**：`CreateFontTexture`(`UIRenderer.cpp:252-311`)、`GetTexDataAsRGBA32`(:276)、上传 RGBA8(:287)、单采样器(:88)、16B push constant(:42)。
- **UE 5.6**：`SlateTextShaper.cpp:98,109,113-119`；`FontCacheHarfBuzz.cpp`；`SlateFontRenderer.cpp:198,221,240-247`；`msdfgen.h`。
- **影响**：连写语言错误、CJK 豆腐块、缩放发虚。

#### M63 焦点 / 手柄导航 / 数据绑定 —— 代差 2 代+（P1）
- **Maho**：只有 `WantCaptureMouse/WantCaptureKeyboard`(`IUI.h:421-422`)、值树每帧重推(:377)。
- **UE 5.6**：Slate 焦点/导航；`CommonUIActionRouterBase.cpp`（ActionRouter + ActivatableWidget 栈 + 返回键）；`MVVMCompiledBindingLibrary.cpp`。
- **影响**：手柄无法导航 → 主机 SKU 不可用；每帧全量重建。

---

## 3.4 领域四：大世界 / 导航与 AI / 玩法机制栈 / 核心底座

### 3.4.1 WorldPartition（M64–M68）

#### M64 空间划分与流送决策 —— 局部落后（P1）
- **Maho**：层 L 格边长 `CellSize·2^L`、`LevelCount ∈ [1,32]`(`WorldPartitionTypes.h:453-473`)；三档网格 64/128、256/512、1024/2048m(:413-419)；`std::map<FCellKey,FBox3d>` 键序 `(GridIndex,Level,Y,X)` 全序(:488-503)；范围查询逐格逐层 + 每 Y 行 `lower_bound`(`SpatialHash.cpp:104-168`，排序 :167)；Z 直接给 ±1e9(:60-70)；`EvaluateCell` 一次算最近距离与"范围内最近源"(`StreamingStateMachine.cpp:96-132`)、扇区方位角(:46-71)、层天花板压回 Loaded(:172-177)、迟滞(:155-170)；计划全序排序(:334-365)、逐类预算截断(:367-383)；执行顺序"卸载→取消可见→激活→加载"(`WorldPartitionService.cpp:245-318`)；同步回调失败回退(:309-314)。
- **UE 5.6**：`GetCells` 形状驱动枚举 + Z 剔除（`WorldPartitionRuntimeSpatialHash.cpp:336-340,406,418-422`）、Loaded/Activated 双集合分流(:426-429)；排序优先级 = 距离比 × cos 方向角（`WorldPartitionRuntimeCellData.cpp:73-98`）；迟滞 `ExtraRange = max(HysteresisRatio*GridLoadingRange, LocationQuantization)`(`:749-810`，三条保守偏置 :749-763)；`wp.Runtime.UpdateStreamingStateTimeLimit`(`WorldPartitionSubsystem.cpp:214-218`)；`bBlockOnSlowLoading` 与慢流送比例(`WorldPartitionRuntimeCellData.cpp:79-92`)。
- **判定依据**：复杂度 Maho 是 `O(已注册 cell × 源)`，UE 是 `O(源覆盖格)`；缺 Z 剔除、缺时间预算、缺"阻塞式关键源"。
- **事实纠正**：UE 的 `Velocity` **只进入格排序**（`WorldPartitionRuntimeCellData.cpp:73-98`），不扩张加载形状；`InExtraRadius/InExtraAngle`(`WorldPartitionStreamingSource.h:181-210`) 在本机引擎里只被迟滞带使用。**因此结论应表述为"Maho 缺速度感知的排序优先级"，而不是"UE 有速度预加载而 Maho 没有"**——后者会把 P2 排序问题误判成 P0。
- **反向优势**：跨格 AABB 二次复核(`SpatialHash.cpp:154-159`)、重复 key 不覆盖(`:84-85`)——"不可静默覆盖"的纪律值得保留。

#### M65 HLOD —— 代差 2 代+（P1）
- **Maho**：`HLOD` 全目录零命中；`FCellDescriptor` 只有 `InstanceCount/ActionCount`(`WorldPartitionTypes.h:527-528`)；全仓 4 处命中均为无关子串。
- **UE 5.6**：`HLODLayer.h:30,52,59-64`（CellSize/LoadingRange/ParentLayer/Type）；`HLODRuntimeSubsystem.cpp:112,212-223`；HLODBuilder/Modifier。
- **判定依据**：没有远景代理与"代理→真身"切换路径。

#### M66 LevelInstance / 实例化聚合 —— 代差 2 代+（P2）
- **Maho**：`LevelInstance` 零命中；cell 激活逐实例 `CreateEntity`(`WorldStreamingBridge.cpp:334-367`)、销毁逐实体(:371-387)。
- **UE 5.6**：`LevelInstanceActorDesc.cpp`；`PackedLevelActorBuilder.cpp:42`。
- **影响**：500 块石头 = 500 实体 + 500 提交。

#### M67 LWC 与原点重定 —— 基本对齐（P2）
- **Maho**：`ToRelativeFloat` 在 double 域减原点后收窄一次，`ToAbsoluteDouble` 逆运算，顺序有明确注释(`WorldPartitionTypes.h:562-584`，尤其 :570-583)；重定阈值 4096m、吸附 256m(`:566`；`WorldOriginTracker.cpp:16-23,49-72`)；tile 16384m 与精度论证(:29-33)。
- **UE 5.6**：`FVector` 全 double + `SetNewWorldOrigin(FIntVector)`(`World.cpp:8263`)。
- **缺口**：重定未广播给物理/导航/AI/音频；`UpdateWorldOrigin` 只改自身状态(`WorldPartitionService.cpp:349-352`)，跨系统一致性未闭合。

#### M68 DataLayer —— 局部落后（P2）
- **Maho**：父链 min 组合 + EffectiveState 重算(:143-181)、注册环检测与深度上限 64(:34-84)；`LayerBit ∈ [0,63]`(`WorldPartitionTypes.h:551`，校验 `DataLayerEvaluator.cpp:36` 只拦 >63)；但掩码求值显式跳过 `Bit > 31`(`:118`)，桥接只接受 `<32`(`WorldStreamingBridge.cpp:94,517`)；`Epoch` 递增让上层缓存可判定(:133-136,179)。
- **UE 5.6**：三态管理器 + `SetDataLayerInstanceRuntimeState` + 服务器转发(`DataLayerManager.cpp:99,110-137`)。
- **判定依据**：**bit≥32 的层被静默丢弃**，是明确的配置陷阱（建议当 bug 修，代价极小）。

### 3.4.2 导航与 AI（M69–M75）

#### M69 NavMesh 构建 —— 代差 2 代+（P0）
- **Maho**：`FNavTile` 每格 `float Height` + `uint8_t Flags`(`NavigationModule.cpp:88-93`)；逐三角形按 cell 中心采样、`if (Height > ...)` 只留最高面(:426-432)；四遍过滤：坡度(:371-375)、台阶(:437-487)、动态障碍(:489-536)、半径腐蚀(:538-589)；增量重建脏 tile + 保留原始三角形(:616-700)；精度细节 `KNavStepSlack/KNavEdgeSlack`(:79-82)、对角禁切角(:1040-1060)、外插边界不当墙(:568-573)。
- **UE 5.6**：`rcRasterizeTriangles`(`RecastRasterization.cpp:1177,1199,1250`)、`rcBuildCompactHeightfield`(`Recast.cpp:445`)、`rcBuildDistanceField`(`RecastRegion.cpp:956`)、`rcBuildRegions`(:1466，Monotone :1083、Chunky :1221)、`rcBuildContours`(`RecastContour.cpp:606`)、`rcBuildPolyMesh`(`RecastMesh.cpp:904`)、`rcBuildPolyMeshDetail`(`RecastMeshDetail.cpp:955,750,940`)；运行时 tile-cache 路径 `RecastNavMeshGenerator.cpp:3239,3273,3290,3312,1922-1924,2584` → `DetourTileCacheBuilder.cpp:863,2201,2847` → `DetourTileCacheDetail.cpp:925` → `DetourNavMeshBuilder.cpp:279`。
- **判定依据**：多 span 缺失是数据模型级；无区域则无凸多边形、无 portal、无 funnel、无区域代价。

#### M70 查询/路径/代价 —— 代差 2 代+（P0）
- **Maho**：全局格坐标 A*；开集二叉堆按 `(f,cellZ,cellX)` 定序(:120-141,957-976)；`GScore/CameFrom` 是 `std::map`、`Closed` 是 `std::set`(:959-961)；展开上限 65536(:56,998-1001)；端点吸附 2m(:85,775-811)；`PullPath`(:888-910)+`TestWalkableSegment`(:839-886)，回退循环(:903-906)；步进代价常量(:1062)。
- **UE 5.6**：`dtNavMeshQuery::findPath`(:1575)、`findStraightPath`(:2535)、`findNearestPoly`(:1136)/`2D`(:1201)、`queryPolygons`(:1522)/`InTile`(:1412)；`dtQueryFilterData` areaCost 与 lowestCost 剪枝(:70-80)。
- **判定依据**：无代价/无 off-mesh/贪心拉直贴墙；红黑树容器使单次寻路毫秒级 vs UE 几十微秒。

#### M71 动态避障与群体 —— 明显落后（P1）
- **Maho**：候选集 = 偏好 + 32 角 × 2 速 + 停止(:1241-1252)；最近接近时间 `t* = dot(Δ,v_rel)/|v_rel|²`，超窗跳过(:1176-1189)；可行解（MinClearance ≥0）无条件优先(:1268-1283)，不可行退"留最多空间"(:1276-1282)；碰撞权重 250 压过偏移(:64-70)；O(N²) 全对全(:1143)。
- **UE 5.6**：`dtCrowd::update` 八步(`DetourCrowd.cpp:1219-1231，1235/1316/1432/1533/1587/1666/1691`)；`dtObstacleAvoidanceQuery::prepare`(:282，障碍段预处理 :282-322)/`processSample`(:323)、两次调用(:461,526)；`dtProximityGrid` 邻域桶。
- **判定依据**：无墙体/边界段约束 → 贴墙抖/穿角；无 corridor/局部重规划/off-mesh 相位。

#### M72 StateTree —— 代差 2 代+（P1）
- **Maho**：扁平 state 数组 + 根索引(`IAI.h:359-368`)、`FStateTreeStateDesc` 无 children/父(:343-356)；4 种触发(:271-281)；选择 `(priority desc, 授权序 asc)` 稳定排序取首个(:688-734)、per-transition 延迟(:675-679,711-714)；单槽 `PendingEventTag`(:720-723,762-771)；每 tick 都 `stable_sort` + 分配(:688-701)。
- **UE 5.6**：`EnterState`(:2556)/`ExitState`(:2797)/`SelectState`(:5088，内部 :5248)；`TickUpdateTasks`(:1412)/`TickTriggerTransitions`(:1429)/`Tick`(:1394)/`TickTasks`(:3671,3847)/`TriggerTransitions`(:4314)；Evaluator 与 GlobalTask(:3181,3218,3281,3379,3501)；`GetNextScheduledTick`(:199,219-272) + 资产侧 `bScheduledTickAllowed`(`StateTree.cpp:213-220,734-758`)。
- **判定依据**：无层级/无 Evaluator/无 sleep tick。

#### M73 BehaviorTree —— 明显落后（P1）
- **Maho**：7 种节点(`IAI.h:384-400`)；递归 runner 深度 64/预算 4096(`AIModule.cpp:76-79,849-985`)；`Cooldown` 是唯一跨帧状态(:942-961)；`BlackboardCheck` 只当帧求值(:963-966)；每次从根重评估(:844-846)；`Tasks` 查找是 `std::map` 字符串比较(:974)。
- **UE 5.6**：`EBTFlowAbortMode` 三值(`BTCompositeNode.cpp:235-308`)、`CanAbortSelf`(:690)、重新激活(:281-308)；`ConditionalFlowAbort`(`BTDecorator.cpp:88-106`)、三档开关(:12-15)。
- **判定依据**：无 ObserverAborts（反应式行为只能轮询）、无 Service。

#### M74 感知 —— 明显落后（P2）
- **Maho**：单全局配置 `FAIPerceptionConfig`(`IAI.h:446-453`)；`UpdateSight` 逐候选距离→FOV cos→可选 LOS(`AIModule.cpp:1081-1111`)；记忆按 entity key 有序 + 线性衰减(:1013-1050,1139-1153)；LOS 在候选循环内同步调用(:1104)。
- **UE 5.6**：多感官独立（Sight/Hearing/Damage/Prediction/Team/Touch）；`AISense_Sight.cpp:145-147`（`HighImportanceQueryDistanceThreshold = 300`、`MaxQueryImportance = 60`、`SightLimitQueryImportance = 10`）、`CalcQueryImportance:172`、pending 回调(:160-161)。
- **判定依据**：无阵营/无 damage/prediction/全同步 trace。

#### M75 EQS —— 代差 2 代+（P2）
- **Maho**：唯一方形网格生成器(`IAI.h:489-505`)；硬编码 `0.6` 距离 + `0.4` 邻近(`AIModule.cpp:1205-1212`)；候选 4096/每边 31 步(:82-85)；一次算完(:1163-1232)。
- **UE 5.6**：Generator/Test/Context 可组合；`MaxAllowedTestingTime = 0.01`、`bTestQueriesUsingBreadth = true`(`EnvQueryManager.cpp:182-183`)、`Tick` 时间预算(:434-446)；`ExecuteOneStep`(`EnvQueryInstance.cpp:289`)、`CurrentStepTimeLimit`(:314)、`Deadline`(:587)。
- **判定依据**：API 形状锁死了表达力（无 Test 抽象）。

### 3.4.3 玩法机制栈（M76–M84）

#### M76 GAS 属性聚合 / ExecutionCalculation —— 明显落后（P1）
- **Maho**：两层 Base/Current(:84-91,694-777)；Override 短路否则 `Base+AddSum; *= MultiplyProduct;` 再 clamp(:764-767)；`AddSum` 求和、`MultiplyProduct` 逐项 `*= (1+Scaled)`(:740-747)；stacking 只有 None/AggregateBySource(:457-481)、max stacks 截断(:561-576)。
- **UE 5.6**：六通道 `((InlineBase+Additive)*Multiplicitive/Division*CompoundMultiply)+FinalAdd`(`GameplayEffectAggregator.cpp:76-98`)，`AddFinal:89`、`MultiplyCompound:90`、Division 近零保护(:92-96)；`Qualifies()` 标签资格(:62-84)；Execution 捕获快照(`GameplayEffectExecutionCalculation.cpp:16-41,107`)。
- **判定依据**：缺三通道 + 标签资格 + Execution 层；且 `Multiply` 语义不同（逐项连乘 vs 先求和再一次乘）——**移植时最易出错处**。
- **反向优势**：`OwnedTags` 是派生量（每次从 BaseTags ∪ 活 effect 重算，`:665-692`，理由 :16-18），从根上消灭 tag 泄漏；`RecomputeEntityAttributes` 全量重建换"不可能漂移"，在 effect < 50 时是正确取舍。

#### M77 预测与回滚 —— 代差 2 代+（P1）
- **Maho**：无 prediction key/客户端权威/回滚；`TryActivateAbility` 直接改 `BaseValue` 与 `CooldownRemaining`(:1049-1130，代价 :1071-1079)；cue 单向事件流(:485-495)。
- **UE 5.6**：`FPredictionKey` 环形缓冲 + ack + 过期 key 行为（0=CaughtUp/1=Reject/2=Drop）+ 依赖链(`GameplayPrediction.cpp:20-32`)；`EPredictionKeyState`、`FReplicatedPredictionKeyMap::KeyRingBufferSize`；AbilityTask 异步链 + TargetActor。
- **判定依据**：联机化会重写属性求值核心路径；**即使现在不做联机，也应先把"属性变更走可回滚命令队列"的缝留出来**。

#### M78 Input / EnhancedInput —— 局部落后（P2）
- **Maho**：上下文 `(priority desc, 注册序 asc)` 每帧重排(:570-587)；每键消费 rank(:589-607，:789-799)；5 种触发器 `Down/Pressed/Released/Hold/Tap/Pulse`（Hold 的 `bHoldFired` :289-314、Tap 超时只报一次 :316-345、Pulse 每帧一个 :347-378）；修饰器链(:163-216，死区内半径重映射 :181-201)；事件优先级(:118-130)、逐分量取绝对值较大者折叠(:703-715)；"被消费的映射不推进触发器运行时"(:15-17)。
- **UE 5.6**：`UInputTriggerChordAction`(`InputTriggers.cpp:338,341`)、`UInputTriggerCombo`(:350,440)；mapping 级 `bConsumeInput`(`InputAction.h:96`)；`KeyState->bConsumed`(`EnhancedPlayerInput.cpp:654`)。
- **判定依据**：缺 Chord/Combo；消费粒度错一级；W+S 归零语义需显式决策。
- **反向优势**：被消费映射不推进触发器运行时——上下文弹出后 Hold 是"续接"而非重启，这个细节比 UE 的 chord 打断语义更省事。

#### M79 Camera —— 明显落后（P2）
- **Maho**：rig 栈 `(priority asc, 注册序)` 累进(`CameraModule.cpp:563-605`)、零权重跳过(:588-592)；三条曲线含 ExpDecay 端点归一(:129-134)；socket `1-exp(-LagSpeed*Dt)`(:394-406)、命中即缩/线性回伸(:424-434)、`MoveTowards` 不过冲(:198-206)；噪声整数哈希 + smoothstep + 梯形包络(:140-185)；同步 trace(:381-422)。
- **UE 5.6**：节点图 + BlendStack(`BlendStackCameraNode.cpp`、`PersistentBlendStackCameraNode.cpp`)；`CollisionPushCameraNode.cpp:62-63,113-118,413,443-470`（push/pull 双插值器）、`UpdatePushFactor:413`、`DampedPushFactor` 应用(:465)；`CriticalDamperValueInterpolator.h`、`IIRValueInterpolator.h`、`AccelerationDecelerationValueInterpolator.h`；异步 trace(:287,50,289-290)。
- **判定依据**：线性回伸是可见"弹回"；无节点图不可复用/调试/资产化。

#### M80 Sequencer —— 明显落后（P2）
- **Maho**：单时钟绝对秒(:13-16)、每轨二分(:201-231)；Step/Linear/CatmullRom(:139-147)、旋转用缓动参数 slerp + 半球修正(:149-198)；事件窗口 `(Start,End]` + 精确等于 Start 例外(:61-83)、loop 尾/头双窗(:694-703，论证 :52-60)；CameraCut 最后一次切镜(:876-899)；Tick 内全轨遍历(:706-978)；scratch 向量按上限 resize(:992-996)。
- **UE 5.6**：`Compile`(:859)、`CompileHierarchy`(:920,1646)、`CompileTrack`(:949-961,1370)、`CompileTrackTemplateField`(:1006,1209)；`FMovieSceneBlendingAccumulator::Apply`(:13)、令牌栈(:15-29,34)；`MovieSceneSubSection.cpp:181-204,260`（TimeWarp/Custom 曲线）；`MovieSceneCameraCutSection.cpp:63-69`。
- **判定依据**：无预编译/无混合令牌栈/无嵌套子序列。

#### M81 GameplayRuntime —— 基本对齐（P3，机制纪律更严）
- **Maho**：固定步累加器 + 每帧步数上限 256 + 帧 Delta 上限 0.25s(:56-66,652-668)、超限丢 backlog(:670-674)；单步 `timers→pump→behaviors`(:663-668)；消息双缓冲(:418-420)、订阅者快照 + 活性复核(:422-450)；循环定时器 fold-forward(:762-770)、一次性先释放槽再回调(:771-776)；三代际槽表 + 显式 attach order(:249,359,549,811-845)；通道路由精确 id 或 0 通配(:487-490)。
- **UE 5.6**：GameplayMessageSubsystem + TimerManager；无统一"确定性固定步 + 双缓冲 + 显式注册序"骨架。
- **判定依据**：可复现性契约明确为 `(fixed step, step count, call sequence)` 三元组(:25-27)——这是 Maho 在"回归测试友好"轴上的真实领先。

#### M82 GameplayTags —— 局部落后（P3）
- **Maho**：FNV-1a 64 位路径哈希即身份(:68-85，零 ID 重映射到 1)、有序去重(:91-150)、父链 walk ≤64、3 种扁平查询(:156-171)；跨进程一致且无需序列化 tag 表(:11-13 论证)。
- **UE 5.6**：注册表分配 + 重定向/失效表 + `FGameplayTagQuery` 布尔表达式树 + 计数容器。
- **判定依据**：改名即断档且无 redirect；复杂条件需多次调用组合。

#### M83 DataTable / 曲线 —— 局部落后（P3）
- **Maho**：8 种列类型 + 名字有序行 map + Constant/Linear/CubicHermite + Clamp/Cycle/Linear 外插(`IDataTable.h:19-21,57-67`)；JSON 在 DLL 内、导出字节确定。
- **UE 5.6**：UDataTable + FRealCurve/RichCurve（逐键切线 Auto/Break/User/Smart、加权切线、CompositeCurve）+ 导入 + 行结构校验 + 异步。
- **判定依据**：统一切线做不出"进缓出急"；无 schema 校验。

#### M84 GameplaySave —— 基本对齐（P3）
- **Maho**：自实现 SHA-256(:91-248)；canonical 字节序 + 重复检测(:518-612)；读侧全程 bounds-check 且先校验长度再分配(:614-715，:639-643)；迁移取大于当前版本的最小 ToVersion + 锁外重放(:723-791,964-970)；设计陈述(:437-452)。
- **UE 5.6**：USaveGame UObject 图序列化 + FArchive CustomVersion + 异步 SaveGameToSlot。
- **判定依据**：完整性校验与迁移重放强于 UE 默认；差在无反射式增量序列化、无异步写盘。

### 3.4.4 核心底座（M85–M92）

#### M85 ECS Archetype 存储 —— 局部落后（P1）
- **Maho**：16KB 定长 chunk + 64B 对齐(`ArchetypeStorage.h:41,54-55`)、列起始 ≥16B 防共享缓存行(:27-28)；容量先解析上界再逐格递减到精确布局(:199-233)、`ComputeLayout` 逐偏移校验(:160-197)；迁移先拷贝共有列原始 SoA memcpy(:683-701)、写新组件(:703-720)、源行 swap-and-pop(:731-732)、迁移边缓存(:596-616)；查询缓存 + 增量扫描(:871-889)；`WithChanged<T>` 列级 `LastWriteFrames`，整 chunk 跳过(:934-949)、写查询回写戳(:959-967)；`EntityQuery.h:311-317`。
- **UE 5.6**：chunk 可配并 clamp `[1KB,512KB]`(`MassArchetypeData.cpp:18-27`)；查询缓存(`MassEntityQuery.cpp:119`)；CommandBuffer。
- **判定依据**：16KB 写死 → 大 fragment 场景单块实体数跌到个位数；无 fragment 位集/archetype 组切分。
- **反向优势**：`WithChanged<T>` 是 Mass 没有的（Mass 查询无变更过滤）。

#### M86 ECS Observer / Processor 依赖 —— 代差 2 代+（P2）
- **Maho**：无；仅 Archetype 存储 + 查询 + ECB（Plugins/ECS 6 文件）。
- **UE 5.6**：`MassObserverManager.cpp:241,381,398,541`；`MassProcessorDependencySolver.cpp:47` 环检测、`:53-60` 同环只报一次；处理阶段。
- **判定依据**：反应式玩法只能轮询；执行序靠 hardcode。

#### M87 TaskSystem / TaskGraph —— 局部落后（P2）
- **Maho**：per-worker `alignas(64)` deque + 全局队列 + mutex/condvar + 随机受害者窃取(`WorkerPool.cpp:35-46,91-160`，睡眠/唤醒 :113-119)；前置/后继计数（live 奇数 / completed 偶数，`TaskGraph.cpp:100,342-378`）；三模式 + K 帧退役 + 提交线程归属(`TaskSystem.h:1-8,67-90`)；`FMemoryAccessLedger` 点/区间精确重叠 + `DerivePredecessors`(`AccessLedger.h:2-9,34-40`)。
- **UE 5.6**：`FStallingTaskQueue<...,2>`(`TaskGraph.cpp:933-935`；`LockFreeList.h:688`)、两级优先级(`TaskGraphInterfaces.h:92`)、池化事件(:947,953,959)；`FTaskThreadAnyThread`(:982)、PriorityIndex 分档(:985-991)；Pipe(`Pipe.h:39`)。
- **判定依据**：Maho 窃取路径带锁，>16 worker 或亚毫秒任务时成串行点；无优先级分级。
- **反向优势**：声明式内存访问区间自动推导前驱——UE 必须手写 `Prerequisite`，漏写即数据竞争。**注意：Maho 目前并不"无锁"，不要把"无锁"写进架构宣传。**

#### M88 Asset / IoStore —— 代差 2 代+（P0）
- **Maho**：单文件 `.masset`（`MAST` + GUID + 类型 + 依赖边，`IAsset.h:37-41`；`AssetModule.cpp:386,415`）；单一 `FThreadedServer("AssetIO")`(:441)、mailbox 发布、`PumpCompleted` 安全点转正(:367，设计 :18-23)；依赖闭包 BFS(:351)；全模块 `LZ4/Zstd/Compress/Chunk/mmap/Oodle` 零命中。
- **UE 5.6**：`FIoChunkEncoding` 块大小 2^exp、块数 ceil、逐块偏移(`IoChunkEncoding.cpp:21-42,71-73`)；按块解压(`IoStore.cpp:653-681,840-869`)、加密(:230,510)；`OnBatchIssued`(`IoDispatcher.cpp:104`，空实现 :185)、请求池(:311)、解压 worker 数(:355)、多线程(:371-372)。
- **事实纠正**：本机 checkout 无 ZenLoader、无 IoStoreOnDemand；Zen 只有服务端/客户端(`ZenClient.cpp`、`ZenServerHttp.cpp`、`ZenServerInterface.cpp`)。不可对标 ZenLoader。
- **判定依据**：单文件 + 单线程 + 零压缩是结构性上限。

#### M89 RHI PSO / 异步队列 / Breadcrumb —— 明显落后（P1）
- **Maho**：`vkCreateGraphicsPipelines` 传 `VK_NULL_HANDLE`(`VulkanResources.cpp:2002`)；`VkPipelineCache/PipelineCache/AsyncCompute/ComputeQueue/breadcrumb/vkCreateRayTracing` 零命中；单图形队列(`VulkanContext.h:183`)。
- **UE 5.6**：分块 PSO + 预缓存 + 压缩(`VulkanPipeline.cpp:118-152`；`VulkanChunkedPipelineCache.cpp:771,1024,1181`)；异步计算(`VulkanDevice.h:283-301`；`VulkanDevice.cpp:24-25,435`；`VulkanQueue.cpp:98,113-117`)；Breadcrumb(`VulkanRHI.cpp:1215,1286,1342`)；descriptor buffer(`VulkanExtensions.cpp:1432-1461`)。
- **判定依据**：首帧编译尖峰、无法并行后处理/粒子、GPU hang 不可定位。

#### M90 RHI 显存子分配 —— 局部落后（P2）
- **Maho**：VMA 默认配置 + buffer device address(`VulkanContext.cpp:691-701,924`)；无堆预算/逐出/整理。
- **UE 5.6**：`FVulkanResourceHeap` + `FVulkanSubresourceAllocator`(`VulkanMemory.h:90-91`)、`FRange`(:93)、`FVulkanEvictable`(:100-107)、主堆占用驱动逐出(:422)、`EFREEDISCARDED`(:528)、defrag 与尺寸因子 CVar(`VulkanMemory.cpp:116-157`)。
- **判定依据**：VMA 已工业级，"不崩"没问题；差在碎片与峰值不可控。
- **Maho 做对的**：命令录制 lock-free（每 `(slot,worker)` 独立命令池 + 瞬态描述符池，`VulkanCommandList.h:2,27-33`，脏标记延迟 flush :192-194,214）；统一 Synchronization2(`IRHI.h:808-810`；`VulkanTypes.h:410-449`)；Bindless Set 1 全局采样器表 4096 上限(`IRHI.h:146-147,1019-1028`)、释放走 `PendingBindless`/`QuarantineBindless` 隔离期(`VulkanResources.h:439-445`)；延迟销毁队列(`RHIDeferredDestroy.h:2,67`)。

#### M91 脚本绑定 —— 明显落后（P1）
- **Maho**：`KBoundModules = {"World","Input","Physics","UI","Log","Time"}`(`ScriptBindingsModule.cpp:66`)、`UnbindAll` 按表撤销(:350-359)；World 模块本身暴露(:410-708)。
- **UE 5.6**：蓝图/反射自动暴露全部 UCLASS/UFUNCTION；GAS/EnhancedInput/Cameras/Sequencer 有编辑器与调试可视化。
- **判定依据**：11 个机制栈对策划/TA 不可达；机制投入产出比被这一条吃掉。

#### M92 确定性与可重放 —— 架构反超（P3，固化）
- **Maho**：物理 `(State,Input,Config)` 纯函数 + 两次 120 步 memcmp 门禁(`IPhysics.h:304`)；VFX SplitMix32 按 seed 逐粒子可复现(`VFXModule.cpp`)；动画采样 `(keys,time)` 纯函数(`AnimationTypes.h:636-725`)；定步三元组(`GameplayRuntimeModule.cpp:25-27`)；保存 canonical 字节(`GameplaySaveModule.cpp:518-612`)。
- **UE 5.6**：Chaos/CMC 面向网络预测与并行求解，浮点不保证跨平台位一致；Niagara GPU 非位确定。
- **判定依据**：这是可测性/回归测试/录像回放/锁步校验的能力，UE 拿不到；但它不能抵消画面与性能缺口。

---

# 第 4 章 UE 5.6 可直接复用的核心数学与算法移植清单

> 共 **85 项**：`direct-port` **23** 项（照抄算术，含 CPU 孪生可对拍）、`adapt-interface` **39** 项（算法对、接口要改）、`reference-only` **22** 项（架构参考，不宜直接移植）、`already-ported` **1** 项（已在 Maho 中，勿重复造）。
> "落点"指 Maho 侧应落地的模块；"级别"是复用方式，不是优先级（优先级见第 1/6 章）。

## 4.1 direct-port（23 项：纯数学/纯着色器，可直接改写）

| 编号 | 算法 | UE 5.6 路径:行号 | 关键符号 / 公式 | Maho 落点 |
|---|---|---|---|---|
| R01 | Page Marking + page dilation | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:87-142,144-158` | `MarkPage`、`MarkPageClipmap`、`GetBiasedClipmapLevel`、`PageDilationOffset`、`CalcPageOffset` | 新阴影页系统 / `Plugins/GPUDriven` |
| R02 | SMRT 锥步软阴影 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapSMRTTemplate.ush:26-137` | `SampleTime = Pow2(TimeScale*i+TimeBias)`、`DepthSlope*ΔTime+DepthHistory`、`Tol = abs(ΔRef)*1.05`、命中 `abs(Diff+0.5Tol)<0.5Tol` | `Plugins/GameEngine/WorldFX/Atmosphere` |
| R03 | 屏幕射线阴影预判 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapScreenRayTrace.ush:12-61` | `SCREEN_RAY_SAMPLES=4`、返回 `RayLength*max(0, SampleTime-1.5*Step)` | 同上 |
| R04 | Mesh SDF 锥追踪 + 自适应 mip | `Engine/Shaders/Private/Lumen/LumenSoftwareRayTracing.ush:124-260` | `MaxSteps=64`、`MinStepSize=1/(16*MaxSteps)`、`ExpandSurfaceAmount`、`SampleSparseMeshSignedDistanceField` | `Plugins/VoxelSDF` |
| R05 | Diffuse_Chan | `Engine/Shaders/Private/BRDF.ush:234-266` | `g = saturate((1/18)*log2(2*rcp(a2)-1))`、`Fd = lerp(F0, FdV*FdL, saturate(2.2*g-0.5))`、retro 瓣、`min(1,Lobe)` | `Plugins/Material/Private/MaterialShadersCommon.h` |
| R06 | Diffuse_Burley | `Engine/Shaders/Private/BRDF.ush:183-190` | `FD90 = 0.5 + 2*Roughness*VoH*VoH` | 同上（主视图可选漫反射） |
| R07 | 多散射能量补偿 | `Engine/Shaders/Private/BRDF.ush:606-609` | `EnvBRDFApprox(F0,F90,R,NoV)`；`W = 1 + F0*(1-E.x)/E.x` | `Plugins/GPUDriven`（主视图补上） |
| R08 | PostProcessVolume 空间混合 | `Engine/Source/Runtime/Engine/Private/World.cpp:10702-10734,10757-10768`；`Engine/Source/Runtime/Engine/Private/SceneView.cpp:1602,1607,1961-1990` | `LocalWeight *= 1 - d/BlendRadius`、`LERP_PP`、`bOverride_##NAME`、`OverridePostProcessSettings` | `Plugins/GameEngine/WorldFX/PostProcess` |
| R09 | Shading binning 四趟 | `Engine/Shaders/Private/Nanite/NaniteShadeBinning.usf:24-39,194-225` | `COUNT/RESERVE/SCATTER/VALIDATE`、tile 32\|8、`UpdateVRSActiveAndWriteMasks`、`IsFullTile`、`AllocateElements` | `Plugins/GPUDriven`（MaterialTileBinning） |
| R10 | HZB 球-近平面精确裁剪 | `Engine/Shaders/Private/Nanite/NaniteHZBCull.ush:598-638` | `computeSphereScreenBounds` 的 near-plane clip 路径 | `Plugins/GPUDriven/Public/GPUDriven/SphereProjection.h` |
| R11 | VT 各向异性多 tap 采样 | `Engine/Shaders/Private/VirtualTextureCommon.ush:815-860,862-872` | `TextureVirtualSampleAniso`、两级 trilinear 各多 tap | `Plugins/VirtualTexture`（`VTSampleVirtualTextureInternal`） |
| R12 | 页表光栅绘制 | `Engine/Shaders/Private/PageTableUpdate.usf:11,21-105` | `PageTableUpdateVS`、`PS_1/2/4`、`ReverseMortonCode2` | `Plugins/VirtualTexture`（替代 CPU `CopyBufferToTexture`） |
| R13 | Scanline/RectSingle + SW 早深度 | `Engine/Shaders/Private/Nanite/NaniteRasterizer.ush:5,28-200`；`Engine/Shaders/Private/Nanite/NaniteWritePixel.ush:27-31,48-59` | `FRasterTri`、`SetupTriangle`、`RasterizeTri_Rect/RectSingle`、`ImageInterlockedMaxUInt64`、`EarlyDepthTest` | `Plugins/GPUDriven`（SwRaster） |
| R14 | 摩擦锚点流形复用 | `Engine/Source/Runtime/Experimental/Chaos/Private/Chaos/Collision/PBDCollisionConstraint.cpp:35-37,44,1148-1195` | `FrictionExactPositionTolerance`、`FrictionNearPositionTolerance`、`bChaos_Manifold_EnableFrictionRestore`、锚点恢复 | `Plugins/Physics`（有刚体后） |
| R15 | Inertialization + DeadBlending 外插 | `Engine/Source/Runtime/Engine/Private/Animation/AnimNode_Inertialization.cpp:109`；`AnimNode_DeadBlending.cpp:148,166,184,202,284` | `CalcInertialFloat`、`ExtrapolateTranslation/Rotation/Scale/Curve`、`InitFrom` | `Plugins/Animation` |
| R16 | ITD/ILD 双耳空间化 | `Engine/Plugins/Runtime/Spatialization/Source/Spatialization/Private/ITDSpatializer.cpp:14-52` | `SetSpeedOfSound`、`SetHeadWidth`、`SetInterpolationTime`、ILD 开关、最大延迟推导 | `Plugins/Audio` |
| R17 | DetourCrowd 采样式 RVO（含障碍线段） | `Engine/Source/Runtime/Navmesh/Private/DetourCrowd/DetourObstacleAvoidance.cpp:226,282,323` | `init`、`prepare`（障碍段预处理）、`processSample`、penalty 积分 | `Plugins/Navigation` |
| R18 | GAS 六通道聚合公式 | `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/GameplayEffectAggregator.cpp:76-98,101-131,216` | `((Base+Add)*Mult/Div*Compound)+FinalAdd`、`SumMods`、`ReverseEvaluate` | `Plugins/Ability`（必须整段替换） |
| R19 | 相机 push/pull 双插值器 | `Engine/Plugins/Cameras/GameplayCameras/Source/GameplayCameras/Private/Nodes/Collision/CollisionPushCameraNode.cpp:62-63,113-118,413-470` | `PushInterpolator`/`PullInterpolator`、`UpdatePushFactor`、`DampedPushFactor` 应用 | `Plugins/Camera` |
| R20 | IIR / 临界阻尼 / 加减速插值器 | `Engine/Plugins/Cameras/GameplayCameras/Source/GameplayCameras/Public/ValueInterpolators/CriticalDamperValueInterpolator.h`；`IIRValueInterpolator.h`；`AccelerationDecelerationValueInterpolator.h` | `TPopValueInterpolator`、`DoubleIIRValueInterpolator`、ω/ζ 参数化 | `Plugins/Camera`（也可用于 Audio/UI 平滑） |
| R21 | 流送迟滞带的量化下限保护 | `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeSpatialHash.cpp:764-810,780-782` | `ExtraRange = max(HysteresisRatio*LoadingRange, LocationQuantization)` | `Plugins/WorldPartition` |
| R22 | 速度贡献的格排序优先级 | `Engine/Source/Runtime/Engine/Private/WorldPartition/WorldPartitionRuntimeCellData.cpp:59-102` | `SourceAxis`、`SortingPriority = 距离比 × (cos角*0.5+0.5)` | `Plugins/WorldPartition`（**仅排序，不是预加载**） |
| R23 | 无锁两级优先级停滞队列 | `Engine/Source/Runtime/Core/Public/Containers/LockFreeList.h:688`；`Engine/Source/Runtime/Core/Private/Async/TaskGraph.cpp:933-975`；`TaskGraphInterfaces.h:92` | `FStallingTaskQueue<T, CACHE_LINE, 2>`、内嵌 stall event | `Engine/Core`（WorkerPool 本地队列） |

## 4.2 adapt-interface（39 项：算法对，接口/数据布局要改）

| 编号 | 算法 | UE 5.6 路径:行号 | 关键符号 / 公式 | Maho 落点 |
|---|---|---|---|---|
| R24 | VSM 虚拟页表与地址空间 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.h:66-73`；`VirtualShadowMapArray.cpp:1804-2020,1928-1935,2328-2333` | `PageSize=128`、`Level0DimPagesXY=128`、`NumHZBLevels=7`、`PageTableRowShift/Mask`、`BuildPageAllocations`、`PageTableRDG/PageFlagsRDG/PageReceiverMasksRDG` | `Plugins/VirtualTexture`（复制页表管理器） |
| R25 | Receiver Mask（2×2 × 8×8 bit） | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageMarking.usf:76-84`；`VirtualShadowMapPageOverlap.ush:69-72,146-196` | `MarkPageReceiverMask`、`GatherReceiverMask`、`OverlapsAnyValidPage`、`IntersectMask8x8`、`MakeMask4x4` | 新阴影页系统 |
| R26 | HZB 页矩形剔除 | `Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapPageOverlap.ush:200-240` | `SetupPageHZBRect`、`HZBLevelPageSizeShift`、`HZBLevelPageSizeInclusive` | `Plugins/GPUDriven/Public/GPUDriven/Hzb.h` |
| R27 | 方向光 clipmap 级构建与对齐 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapClipmap.cpp:43-58,306,325-377,440-447` | `FirstLevel=6`/`LastLevel=22`、`LevelData`、`SnapSize`、`CenterSnapUnits`、`CornerOffset`、`FReversedZOrthoMatrix` | `Plugins/VoxelSDF`（借环形调度骨架） |
| R28 | 物理页池 LRU + static 页合并 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:1282-1300,1376-1406` | `FAllocateNewPageMappingsCS`、`FSelectPagesToMergeCS`、`FMergeStaticPhysicalPagesIndirectCS` | `Plugins/VirtualTexture` |
| R29 | Lumen 追踪阶梯 | `Engine/Shaders/Private/Lumen/LumenSoftwareRayTracing.ush:811-825,889-895` | `ConeTraceLumenSceneCards/Heightfields/Voxels`、`CalculateVoxelTraceStartDistance` | `Plugins/VoxelSDF` + `Plugins/SurfaceCache` |
| R30 | 辐射缓存 clipmap + 三线性 + 防漏光半径 | `Engine/Shaders/Private/Lumen/LumenRadianceCacheInterpolation.ush:96-122,154-172,197-212,395-396`；`LumenScreenProbeGather.cpp:562-605` | `GetRadianceProbeClipmap`、`TMin`、`MinTraceDistanceBeforeInterpolation = TMin + CellSize*√3` | `Plugins/SurfaceCache`（新增世界空间探针层） |
| R31 | 反射粗糙度自适应追踪 | `Engine/Source/Runtime/Renderer/Private/Lumen/LumenReflections.cpp:64-95,107-179,1227-1269` | `RadianceCacheMin/MaxRoughness`、`Min/MaxTraceDistance`、`RoughnessFadeLength`、`GGXSamplingBias` | `Plugins/SurfaceCache` + 新反射 pass |
| R32 | Radiosity 探针 + SH 多跳 | `Engine/Source/Runtime/Renderer/Private/Lumen/LumenRadiosity.cpp:27-41,59-78,510-542` | `GetRadiosityProbeSpacing`、`ProbePlaneWeighting`、`FLumenRadiosityConvertToSH` | `Plugins/SurfaceCache` |
| R33 | Light Grid 二段 Parent 裁剪 | `Engine/Source/Runtime/Renderer/Private/LightGridInjection.cpp:145-174,1547-1555` | `ParentLightGridFactor`、`ParentLightGridSize`、`FUseParentLightGrid` | `Plugins/GPUDriven/Public/GPUDriven/ClusteredLightGrid.h` |
| R34 | Light Grid 16bit 打包 + 64px tile | `Engine/Source/Runtime/Renderer/Private/LightGridInjection.cpp:67,75,119,539,580,752-755` | `GLightGridPixelSize=64`、`GLightGridSizeZ=32`、`PackRG16(SourceLength, VolumetricScatteringIntensity)`、`CulledLightDataGrid16Bit` | `Plugins/GPUDriven` |
| R35 | Local Exposure 双边网格 | `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessLocalExposure.cpp:31-105` | `FSetupLogLuminanceCS`、`LumBilateralGrid`(Texture3D)、`FApplyLocalExposureCS`、`ExposureFusion.NumLevels` | `Plugins/GameEngine/WorldFX/PostProcess` |
| R36 | Persistent-thread node+cluster 队列 + batch | `Engine/Shaders/Private/Nanite/NaniteHierarchyTraversal.ush:210-260`；`NaniteClusterCulling.usf:603-660` | `PersistentNodeAndClusterCull`、`AddToClusterBatch`、`LoadClusterBatch`、`EmitVisibleCluster`（HW 高地址/SW 低地址） | `Plugins/GPUDriven` |
| R37 | AerialPerspective 相机 3D LUT | `Engine/Shaders/Private/SkyAtmosphereCommon.ush:42-121,123-154` | `GetAerialPerspectiveLuminanceTransmittance`、非线性深度切片、`frac(NonLinSlice)` 抖动 | `Plugins/GameEngine/WorldFX/Atmosphere` |
| R38 | 体积雾时间重投影 + 局域光注入 | `Engine/Shaders/Private/VolumetricFog.usf:123-133,365,382,456-470` | `USE_TEMPORAL_REPROJECTION`、`InjectShadowedLocalLightCommon`、`MaterialSetupCS` | `Plugins/GameEngine/WorldFX/Atmosphere` |
| R39 | Nanite WPO/Spline + Impostor | `Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:12-40`；`NaniteImposter.ush:14-30` | `FNanitePostDeformVertex`、`DeformLocalNaniteVertex`、`SampleAtlas`、`TILE_SIZE/ATLAS_SIZE` | `Plugins/GPUDriven` + `Plugins/GameEngine/WorldFX/Foliage` |
| R40 | Landscape heightfield 碰撞 | `Engine/Source/Runtime/Landscape/Classes/LandscapeComponent.h:512,1287` | `ULandscapeHeightfieldCollisionComponent`、`CollisionComponentRef`、`GetCollisionComponent()` | `Plugins/GameEngine/WorldFX/Terrain` + `Plugins/Physics` |
| R41 | WaterInfoTexture | `Engine/Plugins/Experimental/Water/Shaders/Private/WaterInfoFinalize.usf`；`WaterInfoMerge.usf`；`WaterBrushManager.h:188` | `WaterInfoFinalize`/`WaterInfoMerge`、AWaterZone 重建语义 | `Plugins/GameEngine/WorldFX/Water` |
| R42 | 水体屏幕空间四叉树网格 | `Engine/Plugins/Experimental/Water/Shaders/Private/WaterQuadTree*.usf` | `Build/Common/Draws/Merge/PixelShader/VertexShader` 全套 | `Plugins/GameEngine/WorldFX/Water` |
| R43 | Chaos GJK + EPA | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/GJK.h:147,176-194,1874`；`EPA.h:15,377-443` | `GJKIntersectionSimd`、`VectorSimplexFindClosestToOrigin`、`EPA`、`ComputeEPAResults`、`EEPAResult` | `Plugins/Physics` |
| R44 | SimSweep TOI 与 CCD 触发 | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/Collision/SimSweep.h:17,57,102,199`；`ParticlePairMidPhase.h:104,371,407` | `FSimSweepParticleHit`、`HitTOI`、`TSimSweepSQVisitor::Sweep`、`GenerateCollisionCCD` | `Plugins/Physics` |
| R45 | StepUp 可回滚原子移动 + 栖边 | `Engine/Source/Runtime/Engine/Private/Components/CharacterMovementComponent.cpp:5197,6121,7307,7377-7455` | `FScopedCapsuleMovementUpdate`、步高按 floor dist 修正、`ComputePerchResult`、`GetLedgeMove` | `Plugins/Physics` |
| R46 | GPU 蒙皮 + 上一帧骨骼矩阵 | `Engine/Shaders/Private/GpuSkinVertexFactory.ush:321,343,506-519,526,537,552-555,593`；`GpuSkinCommon.ush:30,34,38,113` | `GetBoneMatrix`、`CalcPreviousBoneMatrix`、`SkinPreviousPosition`、`bIsPreviousFrame`、`PrevFrameLocalToWorld` | `Plugins/Render`（VertexFactory）+ `Projects/DefaultGame/Plugins/RenderKit` |
| R47 | PoseSearch KD/VP 树 + 多维代价 | `Engine/Plugins/Animation/PoseSearch/Source/Runtime/Public/PoseSearch/KDTree.h:258,311-322`；`VPTree.h:174-201,310-331`；`PoseSearchCost.h:24-31` | `FKDTree::Construct/FindNeighbors`、`FVPTree`、`FPoseSearchCost`、`ContinuingPoseCostAddend` | `Plugins/Animation` |
| R48 | Niagara 排序键 + 间接绘制参数 | `Engine/Plugins/FX/Niagara/Shaders/Private/NiagaraSortKeyGen.usf:10-38`；`NiagaraDrawIndirectArgsGen.usf:10-43`；`NiagaraGpuComputeDispatch.cpp:192-217` | `SORT_VIEW_DEPTH/VIEW_DISTANCE/CUSTOM_ASC/DESC`、键打包、`RWInstanceCounts`/`RWDrawIndirectArgs` | `Plugins/VFX`（或 `Plugins/Render` 作通用排序） |
| R49 | XAudio2 回调泵 + 音频线程亲和 | `Engine/Source/Runtime/Windows/AudioMixerXAudio2/Private/AudioMixerPlatformXAudio2.cpp:57,105-111,163-183,261-265` | `OnBufferEnd → ReadNextBuffer`、输出环形缓冲、设备切换 | `Plugins/Audio` + `Plugins/Platform` |
| R50 | HarfBuzz 整形 + 回退链 + MSDF | `Engine/Source/Runtime/SlateCore/Private/Fonts/SlateTextShaper.cpp:98,109-122`；`SlateFontRenderer.cpp:198,221`；`FontCacheHarfBuzz.cpp`；`msdfgen.h` | `ShapeBidirectionalText`、BiDi 分段、字素簇断行、`GetFontFaceForCodepoint` | `Plugins/UI` + `Projects/DefaultGame/Plugins/UIFeature` |
| R51 | Recast 多 span 紧凑高度场 | `Engine/Source/Runtime/Navmesh/Private/Recast/Recast.cpp:445` | `rcBuildCompactHeightfield`、`rcCompactHeightfield`、`rcCompactSpan`、`rcCompactCell` | `Plugins/Navigation` |
| R52 | Recast 距离场 + 分水岭区域 | `Engine/Source/Runtime/Navmesh/Private/Recast/RecastRegion.cpp:956,1083,1221,1466` | `rcBuildDistanceField`、`rcBuildRegions`/`Monotone`/`Chunky` | `Plugins/Navigation` |
| R53 | Detour tile-cache 分帧烘焙 | `Engine/Source/Runtime/Navmesh/Private/DetourTileCache/DetourTileCacheBuilder.cpp:863,2201,2847`；`DetourTileCacheDetail.cpp:925`；`RecastNavMeshGenerator.cpp:1922-1924` | `dtBuildTileCacheLayer/Contours/PolyMesh/PolyMeshDetail`、时间切片状态机 | `Plugins/Navigation` |
| R54 | GAS ExecutionCalculation 快照 | `Engine/Plugins/Runtime/GameplayAbilities/Source/GameplayAbilities/Private/GameplayEffectExecutionCalculation.cpp:16-41,107` | `FGameplayEffectCustomExecutionParameters`、`AttemptCalculateCapturedAttributeMagnitude` | `Plugins/Ability` |
| R55 | Chorded Action / Combo | `Engine/Plugins/EnhancedInput/Source/EnhancedInput/Private/InputTriggers.cpp:338-350,440` | `UInputTriggerChordAction::UpdateState_Implementation`、`UInputTriggerCombo`、终止条件校验 | `Plugins/Input` |
| R56 | IoChunkEncoding 分块压缩 | `Engine/Source/Runtime/Core/Private/IO/IoChunkEncoding.cpp:21-42,71-73` | `GetBlockSize=1<<exp`、`GetBlockCount=ceil(Raw/Block)`、`GetBlocks`、`Encode` | `Plugins/Asset` |
| R57 | IoDispatcher 批量 + 多解压 worker | `Engine/Source/Runtime/Core/Private/IO/IoDispatcher.cpp:104,185,311,355,371-372` | `OnBatchIssued`、`AllocRequest`、`DecompressionWorkerCount`、`bMultithreaded` | `Plugins/Asset` |
| R58 | 分块 PSO 缓存 + 预缓存 + 压缩 | `Engine/Source/Runtime/VulkanRHI/Private/VulkanChunkedPipelineCache.cpp:771,1024,1181`；`VulkanPipeline.cpp:118-152` | `FVulkanChunkedPipelineCache` 状态机、`ManagerImpl`、pending chunk、CVar | `Plugins/RHI` |
| R59 | Vulkan 资源堆 + 子分配 + 逐出 + 整理 | `Engine/Source/Runtime/VulkanRHI/Private/VulkanMemory.h:90-107,422,528`；`VulkanMemory.cpp:116-157` | `FVulkanSubresourceAllocator`、`FVulkanResourceHeap`、`FRange`、`FVulkanEvictable`、`EFREEDISCARDED` | `Plugins/RHI` |
| R60 | StateTree 可调度睡眠 tick | `Engine/Plugins/Runtime/StateTree/Source/StateTreeModule/Private/StateTreeExecutionContext.cpp:199-272`；`StateTree.cpp:213-220,734-758` | `GetNextScheduledTick`、`MakeSleep`/`MakeEveryFrames`、`bScheduledTickAllowed` | `Plugins/AI` |
| R61 | EQS 分步执行 + 时间预算 | `Engine/Source/Runtime/AIModule/Private/EnvironmentQuery/EnvQueryInstance.cpp:289,314,587`；`EnvQueryManager.cpp:182-183,434-446` | `ExecuteOneStep`、`CurrentStepTimeLimit`、`Deadline`、`MaxAllowedTestingTime=0.01` | `Plugins/AI` |
| R62 | HLODLayer 层级链 | `Engine/Source/Runtime/Engine/Public/WorldPartition/HLOD/HLODLayer.h:30,59-64`；`HLODRuntimeSubsystem.cpp:212-223` | `EHLODLayerType`、`GetCellSize`、`GetLoadingRange`、`GetParentLayer`、`GetRuntimeGridName` | `Plugins/WorldPartition` |

## 4.3 reference-only（22 项：架构参考，不要逐行移植）

| 编号 | 算法 | UE 5.6 路径:行号 | 关键符号 / 公式 | Maho 落点与理由 |
|---|---|---|---|---|
| R63 | 静态/动态页缓存 + GPU 失效队列 | `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapCacheManager.cpp:82-108,528-548,1589-1666,1671-1805` | `FramesStaticThreshold`、`CachePrimitiveAsDynamic`、`VSM_INVALIDATION_PAYLOAD_FLAG_FORCE_STATIC`、`FInvalidatingPrimitiveCollector` | 新阴影页系统；先做简版（页年龄 + 阈值 + CPU 包围盒失效），GPU 队列二期 |
| R64 | TSR 速度加权历史钳制 | `Engine/Source/Runtime/Renderer/Private/PostProcess/TemporalSuperResolution.cpp:285-303,1191-1194` | `WeightClampingSampleCount=4.0`、`WeightClampingPixelSpeed=1.0`、`InputToHistoryFactor` | `Plugins/GameEngine/WorldFX/PostProcess`；做 TAA 时照此实现 |
| R65 | TSR 着色拒绝 / 闪烁 / 薄几何 | `TemporalSuperResolution.cpp:121-198,979-1050,1588-1600`；`TSRRejectShading.usf`；`TSRDetectThinGeometry.usf` | `ShadingRejection.Flickering`(Period 2/Parallax 10/TileOverscan 3)、`FTSRDetectThinGeometryCS` | 同上；TAA 第二阶段 |
| R66 | TSR 深度/速度分析（disocclusion） | `Engine/Shaders/Private/TemporalSuperResolution/TSRDepthVelocityAnalysis.ush`；`TSRClosestOccluder.ush` | `TSRDepthVelocityAnalysis`、`ClosestOccluder` | 同上；做 TAA 必须实现 |
| R67 | Diaphragm DOF（散景） | `Engine/Source/Runtime/Renderer/Private/PostProcess/DiaphragmDOF.cpp` | scatter-as-gather、bokeh blade、half-res tile、`CocRadius` | 同上；参考 tile 结构而非逐行 |
| R68 | Motion Blur 重建滤波 | `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessMotionBlur.cpp`；`FMotionBlurDirectionsDim` | tile 速度范围 + 重建核 | 同上；需先有速度缓冲 |
| R69 | MegaLights 随机可见光采样 | `Engine/Source/Runtime/Renderer/Private/MegaLights/MegaLights.cpp`；`Engine/Shaders/Private/MegaLights/MegaLightsVisibleLightHash.usf` | `VisibleLightHash`、`MegaLightsSampling`、`DenoiserSpatial/Temporal`、`VSMTracing` | `Plugins/GPUDriven`；依赖 VSM |
| R70 | PCG GPU compute 图 | `Engine/Plugins/PCG/Source/PCG/Private/PCGComputeGraph.cpp`；`PCGComputeKernel.cpp`；`PCGDataForGPU.cpp` | `PCGComputeGraph`、`PCGComputeKernel`、`PCGComputeDataInterface`、`PCGDataForGPU` | `Plugins/GameEngine/PCG/PCGScatter`；只借"数据接口 + kernel 绑定"分层，不搬 UObject |
| R71 | Landscape 逐组件 weightmap 分配 | `Engine/Source/Runtime/Landscape/Classes/LandscapeComponent.h:776`；`Landscape.h:483`；`LandscapeSettings.h:86` | `NumWeightmapLayerAllocations`、`IsMaxLayersReached()`、`MaxNumberOfLayers=8` | `Plugins/GameEngine/WorldFX/Terrain`；用于纠正"UE 16 层"的误判，并为 >8 层预留结构 |
| R72 | 凸特征流形裁剪 | `Engine/Source/Runtime/Experimental/Chaos/Public/Chaos/Collision/ConvexContactPoint.h:10,62`；`ConvexFeature.h` | `FConvexContactPoint`、`FConvexFeature Features[2]`、面-面/边-边配对 | `Plugins/Physics`；作自研多点接触的架构参考 |
| R73 | XPBD 约束 / PBD 关节 | `Chaos/Public/Chaos/XPBDCorotatedConstraints.h:19-49`；`PBDJointConstraints.h`；`XPBDSpringConstraints.h` | `FXPBDCorotatedConstraints`、λ/μ 预计算、measure/Dm 逆 | `Plugins/Physics`；二期，先做最小刚体 |
| R74 | Mover 模块化移动库 | `Engine/Plugins/Experimental/Mover/Source/Mover/Public/MoveLibrary/GroundMovementUtils.h:85-124`；`FloorQueryUtils.h:22`；`MovementModeStateMachine.h`；`LayeredMove.h` | `ComputeControlledGroundMove`、`TryMoveToStepUp`、`TryMoveToAdjustHeightAboveFloor`、`FFloorCheckResult` | `Plugins/Physics` + `Plugins/GameplayRuntime`；借"无状态函数库 + 模式状态机 + 分层位移"架构 |
| R75 | ACL 误差度量驱动压缩 | `Engine/Plugins/Animation/ACLPlugin/Source/ACLPlugin/Private/AnimBoneCompressionCodec_ACLBase.cpp:21-33,65` | `transform_error_metrics.h`、`track_error.h`、`ACLCL_Automatic`、`SerializeCompressedData` | `Plugins/Animation`；保留现有量化原语，把"配比特"换成误差搜索 |
| R76 | PBIK 全身 IK | `Engine/Plugins/Experimental/FullBodyIK/Source/PBIK/Private/Core/PBIKSolver.cpp`；`RigUnit_PBIK.cpp` | 骨骼/约束/effector/拉伸、根骨保持 | `Plugins/Animation`；先做 FABRIK 脚锁，PBIK 二期 |
| R77 | 分区 FFT 卷积混响 | `Engine/Plugins/Runtime/Synthesis/Source/Synthesis/Public/ConvolutionReverb.h:142,163-170,224-226` | `FConvolutionReverb`、`SetConvolutionAlgorithm`、`ProcessAudioBlock` | `Plugins/Audio`；先有总线效果链再谈 |
| R78 | Slate 两趟布局 + 失效缓存 | `Engine/Source/Runtime/SlateCore/Private/Widgets/SWidget.cpp:669,674,946,1762,1778`；`SInvalidationPanel.cpp:113-115`；`SRetainerWidget.cpp` | `SlatePrepass`、`CacheDesiredSize`、`ArrangeChildren`、`GetCanCache` | `Plugins/UI`；只借"DesiredSize 缓存 + 静态面板 RT"两层思想 |
| R79 | CommonUI 动作路由 | `Engine/Plugins/Runtime/CommonUI/Source/CommonUI/Private/Input/CommonUIActionRouterBase.cpp`；`UIActionRouterTypes.cpp` | ActionRouter、ActivatableWidget 栈、返回键语义 | `Plugins/UI`；蓝本，需在值树新增焦点状态 |
| R80 | MVVM 编译期绑定 | `Engine/Plugins/Runtime/ModelViewViewModel/Source/ModelViewViewModel/Private/MVVMCompiledBindingLibrary.cpp`；`MVVMBindingSubsystem.cpp` | 编译期绑定库、脏标记更新 | `Plugins/UI`；方向性参考，不做反射 |
| R81 | 轮廓提取 + 凸多边形 | `RecastContour.cpp:606`；`RecastMesh.cpp:904` | `rcBuildContours`、`rcBuildPolyMesh`、Douglas-Peucker 变体、Hertel-Mehlhorn | `Plugins/Navigation`；强依赖 contour set，理解"Why 贪心不够"即可 |
| R82 | 细节网格 3D 贴合 | `RecastMeshDetail.cpp:750,940,955` | `rcBuildPolyMeshDetail`、`getHeightData`、`getTriFlags` | `Plugins/Navigation`；Maho 2.5D 语义暂不需要 |
| R83 | Detour funnel | `DetourNavMeshQuery.cpp:1575,2535` | apex/left/right 三指针、portal 收窄 | `Plugins/Navigation`；输入必须是 portal 序列 |
| R84 | Mass 可配置 chunk | `Engine/Source/Runtime/MassEntity/Private/MassArchetypeData.cpp:18-27,37` | `Min/MaxChunkMemorySize`、`SanitizeChunkMemorySize`、`EntityListOffsetWithinChunk` | `Plugins/ECS`；把 `ComputeCapacity` 的输入改成 chunk 尺寸，不搬 fragment 位集 |

## 4.4 already-ported（1 项：勿重复造）

| 编号 | 算法 | UE 5.6 路径:行号 | 关键符号 | 说明 |
|---|---|---|---|---|
| R85 | 卡片长宽比偏置与 OBB 变换 | `Engine/Source/Runtime/Renderer/Private/Lumen/LumenMeshCards.cpp:1235-1287`；`MeshCardRepresentation.h:114-141` | `ResLevelToResLevelXYBias`、`GetMipMapDesc`、`TransformCardObb` | Maho 已在 `ISurfaceCache.h:217-269,1756-1806` 移植，并保留 2500 距离惩罚 |

---

# 第 5 章 Maho 的结构性反向优势（哪些绝不能学 UE）

> 这一章的作用是**给追赶设边界**。上文列了 37 项"代差 2 代+"，但如果为了追这些而引入 UE 的架构包袱，会把 Maho 真正稀缺的东西赔进去。
> 判断标准只有一条：**这项改动是否破坏了"确定性 / 可测性 / 零反射 / 显式所有权"四者之一。** 破坏者一律拒绝，哪怕它能让某个模块"更像 UE"。

## 5.1 全链条构造确定性：不是补丁，是一等契约

**证据**：
- 物理是 `(State, Input, Config)` 纯函数，且断言"两次 120 步 memcmp==0"（`IPhysics.h:304`）；配置入口 `MakeCharacterStepContext` 对 NaN/负值全部钳制（`PhysicsModule.cpp:931-965`）。
- VFX 用 SplitMix32 按 seed 逐粒子可复现（`VFXModule.cpp`）。
- 动画采样是 `(keys, time)` 纯函数（`AnimationTypes.h:636-725`）。
- 定步骨架把可复现性写成三元组 `(fixed step, step count, call sequence)`（`GameplayRuntimeModule.cpp:25-27,636-679`）。
- 保存容器 canonical 字节序 + 显式迁移边 + 锁外重放（`GameplaySaveModule.cpp:518-612,723-791,964-970`）。
- 全链路用有序容器 + 全序键 + 稳定排序（`WorldPartitionTypes.h:488-503`；`SpatialHash.cpp:166-167`；`StreamingStateMachine.cpp:334-365`；`NavigationModule.cpp:120-141`）。

**为什么不能学 UE**：Chaos/CMC 面向网络预测与并行求解，浮点结果不保证跨平台位一致；Niagara GPU 非位确定；UE 的 TaskGraph 并行度与调度顺序会影响浮点归约顺序。**一旦把"并行优先于确定"引进来，回归测试、录像回放、锁步校验、百 Agent 回放全部失效。**

**边界**：确定性不等于"单线程"。可以在**确定性的归约顺序**下并行（固定分块、固定合并树），但不能让调度顺序影响结果。

## 5.2 零 UObject / 零反射 / 零 GC：能在无窗口 CLI 里装起来

**证据**：
- 插件导入表只有核心库 + CRT + 系统库（`INavigation.h:7-20`；`IAI.h:5-20`；`IAsset.h:45-48`）。
- 资产是纯数据文件 + 显式依赖边，`ScanContentRoot` 只读头（`IAsset.h:37-41`）。
- 脚本绑定是显式表，不是反射扫描（`ScriptBindingsModule.cpp:66`）。

**为什么不能学 UE**：UObject/GC/反射会带来：启动期类注册、序列化版本魔法、编辑器依赖、跨模块二进制耦合、以及"看不见的全局状态"。这些直接摧毁"headless 可装、可断言、可并行跑一百个 Agent"的能力。

**边界**：需要"数据驱动"时，用显式 schema（如 `IDataTable.h` 的列类型表）而不是反射；需要"编辑器"时，用外部工具读写同一份纯数据格式，不要把编辑器塞进运行时。

## 5.3 零跨插件 `.lib`：接口即边界

**证据**：`MeshFeatureModule.cpp:333-339` 注释自述"这些是同一套公式的重写，因为本特性不能链接 Atmosphere.Interfaces"。这是一条**用重复代码换解耦**的自觉决策，不是懒。

**为什么不能学 UE**：UE 的模块依赖图与静态库导出是编译期耦合，改一个头文件会引发大规模重编；Maho 的插件是运行期接口（纯虚 + POD），可以独立装卸、独立测试、独立热更。

**边界**：重复代码要有"单一事实源"的注释与对拍测试（Maho 用 CPU 孪生 + memcmp 做到了）。允许重复，禁止漂移。

## 5.4 AI-Native 控制面：确定性 + headless + mailbox 才使得"百 Agent"成立

**架构层判断（非源码行号证据，明确标注）**：Maho 的定位是"可被 Agent 驱动"的引擎。它成立的前提正是前三条：

1. **确定性** → 同一输入序列产生同一世界状态，Agent 的决策可回放、可归因、可并行试错；
2. **零 UObject/GC + headless** → 一个进程可以在无窗口、无显卡、无编辑器的环境里装起插件并步进世界，因此可以起 N 个实例；
3. **显式所有权 + mailbox**（`IPhysics.h` 的 const 查询、`AssetModule.cpp:367` 的安全点转正、`FScriptBindings` 的显式表）→ 跨进程/跨 Agent 的状态变更没有隐式副作用，冲突可分类（`WorldPartitionTypes.h:437-443` 的 lease+revision，冲突含 `StaleRevision`）。

MCP/MASP 这类控制面之所以能挂在 Maho 上，而不是挂在 UE 上，根因不是"协议实现"，而是**UE 的世界状态无法在无编辑器进程里确定性步进**。**这条优势不能用来给渲染落后开脱**，但它是"为什么不能用 UE 替换 Maho"的正面理由。

## 5.5 派生量而非增量计数：从根上消灭一类 bug

**证据**：`OwnedTags` 每次变更都从 `BaseTags ∪ 所有活 effect` 重算（`AbilityModule.cpp:665-692`），注释明确"naive add/remove 计数必漏"（`:16-18`）；`RecomputeEntityAttributes` 全量重建而非增量（`:694-777`）。

**为什么不能学 UE**：GAS 的 tag 计数/移除路径在历史上反复出泄漏 bug；UE 用"更多回调 + 更多校验"弥补，Maho 用"不存储派生量"从根上消除。代价是 O(attributes × effects)，在 effect < 50 时是正确取舍。

**边界**：effect 数量上千时要重新评估（可加脏标记 + 增量重算，但**重算结果必须与全量一致**，并用对拍测试守住）。

## 5.6 声明式内存访问 → 自动任务前驱

**证据**：`FMemoryAccessLedger` 支持点/区间、区间/区间的精确重叠检测，`DerivePredecessors/Commit/Record`（`AccessLedger.h:2-9,34-40`）。

**为什么不能学 UE**：UE 的 TaskGraph 依赖必须手写 `Prerequisite`，漏写就是数据竞争，且这类 bug 在压力测试下才偶发。Maho 让依赖从"声明的读写区间"自动推导，是**大团队防错**的真实领先。

**边界**：需要精确的区间声明；过度保守会串行化。应提供"声明检查"工具（未声明访问即断言失败）。

## 5.7 列级变更过滤（ECS）

**证据**：`WithChanged<T>` 按 chunk/列 `LastWriteFrames` 过滤，整 chunk 跳过（`ArchetypeStorage.cpp:934-949`），写查询回写戳（`:959-967`）；`EntityQuery.h:311-317`。Mass 查询无此能力。

**价值**：增量同步、增量上传 GPU、增量网络复制都直接受益。

## 5.8 显式所有权 + 乐观并发 + 禁止静默覆盖

**证据**：lease + revision（`WorldPartitionTypes.h:437-443`）；冲突分类含 `StaleRevision`（`WorldPartitionService.cpp:424-471`）；`CSpatialHash` 重复 key 不覆盖，注释明确"覆盖必须走 Revision"（`SpatialHash.cpp:83-85`）。

**为什么不能学 UE**：UE 的 Actor 生命周期与 GC 引用让"谁拥有这个对象"长期模糊；Maho 把所有权写进类型与 API，冲突显式失败而不是静默丢失。

## 5.9 单一 LWC 转换点

**证据**：`ToRelativeFloat` 在 double 域减原点后**只收窄一次**，顺序有注释警告"顺序反了就是精度全丢"（`WorldPartitionTypes.h:562-584`）。

**价值**：UE 的 double 散落在 `FVector` 各处，容易出现"某处提前转 float"的精度泄漏；Maho 用纪律换取可审计性。

## 5.10 定步骨架与可复现副作用

**证据**：单步顺序显式 `timers→pump→behaviors`（`GameplayRuntimeModule.cpp:663-668`）；消息双缓冲（`:418-420`）；订阅者快照 + 活性复核（`:422-450`）；循环定时器 fold-forward 保相位（`:762-770`）；一次性定时器先释放槽再回调（`:771-776`，避免 UAF）；三代际槽表 + 显式 attach order（`:811-845`）。

**为什么不能学 UE**：UE 的 TimerManager / MessageRouter / Subsystem 各自为政，步长由引擎帧驱动，副作用顺序不可复现。

## 5.11 Bindless 释放隔离期 + 每 worker 独立命令池

**证据**：`PendingBindless`/`QuarantineBindless` 两段隔离（`VulkanResources.h:439-445`）；每 `(slot, worker)` 独立 `VkCommandPool` + 瞬态 `VkDescriptorPool`，池满退休换新（`VulkanCommandList.h:2,27-33`）；descriptor 脏标记延迟 flush（`:192-194,214`）；统一 Synchronization2（`IRHI.h:808-810`；`VulkanTypes.h:410-449`）；延迟销毁队列一等机制（`RHIDeferredDestroy.h:2,67`）。

**价值**：在飞帧误用是自研 RHI 最常见的崩溃源，Maho 用隔离期从机制上消除。

## 5.12 必须纠正的三处"自我美化"（否则会拿错药）

| 说法 | 事实 | 正确表述 |
|---|---|---|
| "Maho 是数据驱动无锁 TaskGraph" | `FWorkerPool` 的窃取路径是 `std::mutex` + `condition_variable`（`WorkerPool.cpp:113-160`），不是无锁 | "Maho 的 TaskGraph 是**声明式依赖**（AccessLedger），但窃取队列**仍有锁**；去锁化（R23）是一项 P2 优化，不是现状" |
| "Maho 的虚拟几何已对标 Nanite" | 只能表达不透明静态硬表面（M25），v3 载荷未接线（M20） | "Maho 的虚拟几何在**簇层次与软光栅**上对标 Nanite，在**可编程光栅与材质表达**上落后两代" |
| "Maho 的物理是确定性的，所以够用" | 确定性是优势，但无刚体/无 CCD/无流形（M38/M39/M41） | "确定性让它**可测**，但不能让它**可玩**；缺的能力必须补，补的时候不能丢确定性" |

## 5.13 明确"不要学"的清单（架构宪法级）

1. **不要引入 UObject / GC / 反射驱动的资产与脚本。**
2. **不要为了复用而让插件互相链接静态库**；接口用纯虚 + POD，重复代码用对拍测试守住。
3. **不要用"并行求解"替换"确定性归约"**；并行必须在固定归约顺序下进行。
4. **不要把 UI 改成必须带编辑器的保留树**；拿走 Slate 的"DesiredSize 缓存 + 静态面板 RT"两个思想即可。
5. **不要让 TaskGraph 依赖退回手写 `Prerequisite`**；AccessLedger 是资产，不是过渡方案。
6. **不要用 tag 计数替代派生量**；如果必须增量，必须保留"全量重算对拍"。
7. **不要为了"像 UE"而引入 PostProcessVolume 式的隐式全局状态**；空间混合应是显式数据 + 显式求值。
8. **不要把"跨平台浮点一致"降级为"尽力而为"**；这是 Maho 可回放能力的根。

---

# 第 6 章 分波次算法追赶路线图

## 6.1 排序原则

按 **"视觉/可玩 ROI × Maho 底座复用度"** 排序，而不是按"代差大小"排序。三个硬约束：

1. **先接线，再算法**：已建好但未接的能力（M05/M10/M20/M29/M91）零新算法，收益立现；
2. **先数据模型，再上层算法**：导航多 span（M69）、资产容器（M88）一旦有内容产出就改不动；
3. **先红线，再画质**：地形碰撞（M33）、音频设备（M56）、GPU 蒙皮（M46）、刚体最小闭环（M41）不解决，画质投入无法验收。

规模标记：**S** ≤ 1 人周；**M** 2–4 人周；**L** 1–3 人月；**XL** > 3 人月（按单模块估算，不含联调）。

## 6.2 Wave 0：接线周（零新算法，S 级为主）

**目标**：把"已经写好但没接"的能力全部接上，用最小成本换最大可见收益。

| 序 | 项 | 编号 | 规模 | 前置 | 验收指标 |
|---|---|---|---|---|---|
| 0.1 | Clustered Light Grid 接进着色 | M05 | M | 无（需先腾 Set 0 slot） | 室内 64 灯场景像素着色成本降 ≥ 5×；第 97 灯不再静默消失 |
| 0.2 | SurfaceCache G1（卡片 GI 上线） | M10 | M | 无 | 室内暗部出现色彩渗透；与常量路径可 A/B |
| 0.3 | v3 页载荷接进流式 | M20 | M | 无 | 读盘字节与 VRAM 回到 `GpuBytes` 预算；v2 路径删除 |
| 0.4 | VT 各向异性多 tap | M29 | S | 无 | 掠射角地面拉丝消失；采样成本增幅 < 15% |
| 0.5 | 脚本绑定补齐 11 模块 | M91 | M | 无 | 策划可用脚本创建 Ability/Camera/Sequencer/Nav/WP 对象 |
| 0.6 | DataLayer 32/64 位不一致 | M68 | S | 无 | bit≥32 的层要么被拒绝注册，要么被正确求值（不得静默丢弃） |
| 0.7 | 默认游戏后处理统一 | M12/M15 | S | 无 | 默认游戏走 PostProcess 完整链，删除 RenderKit 重复 FXAA |

**Wave 0 的 ROI 逻辑**：这七项合计约 12–18 人周，却能让"室内光照、间接光、磁盘带宽、贴图锐度、内容可编排、配置正确性、后处理一致性"同时改善。**任何其他顺序都会把这些收益推迟一个季度以上。**

## 6.3 Wave 1：地基月（P0 红线 + 不可 retrofit）

**目标**：先解决四件红线（1.1–1.4），同时启动三条长链（1.5 TAA、1.7/1.8 数据模型、1.9 VSM）。

| 序 | 项 | 编号 | 规模 | 前置 | 验收指标 |
|---|---|---|---|---|---|
| 1.1 | 地形 heightfield 碰撞 + trace | M33 | L | 无 | 角色可在任意地形站立/行走；射线命中误差 < 1cm；植被可贴地 |
| 1.2 | 音频设备后端 + 音频线程 + 无锁命令队列 | M56 | L | 无 | 连续播放 1 小时无爆音；主线程卡顿 100ms 不破音 |
| 1.3 | GPU 蒙皮（当前帧 + 上一帧矩阵） | M46 | L | 1.5 速度缓冲 | 10 万顶点角色 CPU 蒙皮归零；快速挥臂 TSR 无拖影 |
| 1.4 | 物理最小刚体（质量/惯量/冲量/休眠） | M41 | L | 1.6 | 可推箱、可堆叠、可击飞；静置 10s 无抖动 |
| 1.5 | TAA 基础（速度缓冲 + jitter + 历史 + 邻域钳制 + disocclusion） | M12 | L | 无 | 细几何无爬行；高光闪烁消失；1080p→4K 可用 |
| 1.6 | GJK + EPA + 多点流形 + 通道矩阵 | M38/M40 | XL | 无 | 凸-凸稳定；箱堆接触点 > 1；Block/Overlap/Ignore 三态可用 |
| 1.7 | 导航多 span 数据模型（N1） | M69 | XL | 无 | 桥下/二层可分别寻路；旧 tile 可迁移 |
| 1.8 | 资产容器 v1（分块压缩 + 多 worker + 批量请求） | M88 | XL | 无 | 冷启动 open/seek 次数降 10×；包体降 ≥ 40% |
| 1.9 | VSM S1–S4（页表 + clipmap + marking + HZB 页剔除） | M01 | XL | 无（独立于物理链） | 静止画面页分配 < 30% 常驻；远景阴影不再 400m 截断 |

**Wave 1 的顺序理由**：1.1–1.4 是"可玩性红线"，必须先做；1.5 是"所有像素受益"，且为 1.3 的上一帧蒙皮提供消费方；1.6 是 1.4 的前置（没有正确的窄相，刚体会抖）；1.7/1.8 是不可逆数据模型，越早越好；1.9 依赖 1.5 的速度缓冲做 SMRT 才完整，但 S1–S4 可独立先行。

## 6.4 Wave 2：画面上限（GI / VSM 完整 / 虚拟几何 / UI）

| 序 | 项 | 编号 | 规模 | 前置 | 验收指标 |
|---|---|---|---|---|---|
| 2.1 | VSM S5–S7（receiver mask / 页缓存 / SMRT） | M01/M02/M03/M04 | XL | 1.9 | 局域光首次投影；静止 60 帧后阴影 pass 降 ≥ 70%；半影随距离单调 |
| 2.2 | GI G2–G3（屏幕探针 + 反射分级） | M10/M11 | XL | 0.2 | 角落变暗/天花板反光出现；湿地面有可信反射；探针 4 帧收敛 |
| 2.3 | 体积雾三件套（时间重投影 + 局域光注入 + 空间滤波） | M18 | L | 2.1（有 VSM 才能逐体素阴影） | 火把在雾中发光；切片边界不可见；噪点收敛 |
| 2.4 | Niagara 式 GPU 粒子（CS + 排序 + 间接绘制） | M52/M53 | XL | 无 | 单发射器 100 万粒子 16.6ms；半透明无穿插 |
| 2.5 | 虚拟几何闭环（Masked + WPO + cluster batch + 四趟 binning） | M25/M24/M22/M23 | XL | 0.3 | 树叶/草/风场进入虚拟几何；远场成本曲线压平 |
| 2.6 | UI（DesiredSize 缓存 + 静态面板 RT + HarfBuzz/MSDF + 手柄导航） | M61/M62/M63 | L | 无 | 10k 控件 < 2ms；多语言正确；手柄可导航 |
| 2.7 | Recast N2–N4（区域 + 凸多边形 + funnel） | M69/M70 | XL | 1.7 | 路径不贴墙；A* 展开节点降 ≥ 50%；支持代价区 |
| 2.8 | HLOD + LevelInstance 聚合 | M65/M66 | L | 1.8 | 5km 视距可站；密集城区提交数降 ≥ 5× |
| 2.9 | PSO 缓存 + 异步计算队列 | M89 | M | 无 | 首帧卡顿消失；后处理可与图形并行 |
| 2.10 | VT 物理池压缩（BC1/BC5） | M28 | M | RHI 支持 BC | VT 显存降 4–8×；可驻留页数上升 |
| 2.11 | 水体四叉树 + WaterInfoTexture | M34 | L | 无 | 近处浪形足够、远处不浪费；岸线信息可被植被/角色复用 |

## 6.5 Wave 3：规模化与表达力

| 序 | 项 | 编号 | 规模 | 前置 | 验收指标 |
|---|---|---|---|---|---|
| 3.1 | TSR 高级（着色拒绝 + 薄几何 + 重投影场） | M12 | XL | 1.5 | 细薄几何无闪烁；优于纯 TAA 的清晰度 |
| 3.2 | MegaLights 式随机采样 | M06 | XL | 2.1 | 千灯场景可跑；无静默丢失 |
| 3.3 | 着色模型分层（先收口一套，再评估 Substrate 式） | M08 | L | 2.2 | 单套枚举/单套 GLSL；多层材质可表达 |
| 3.4 | Adaptive VT / RVT 全链路 | M30/M31 | L | 2.10 | 超大贴图页表内存降一个量级；贴花/植被可读写 RVT |
| 3.5 | 植被 LOD/Impostor + 每实例剔除 | M35 | L | 2.5 | 远景不空不爆；大地图植被规模 ×5 |
| 3.6 | PCG 图化（采样器/过滤/抑制/实例化可组合） | M36 | XL | 无 | 美术可组合新规则；支持运行时分区 |
| 3.7 | StateTree 层级 + sleep tick；BT ObserverAborts + Service；EQS Test 抽象 | M72/M73/M75 | XL | 无 | 百 AI 同屏 CPU 可控；反应式行为无轮询 |
| 3.8 | ECS Observer + Processor 依赖求解 | M86 | L | 无 | 反应式玩法；系统顺序自动求解 |
| 3.9 | TaskGraph 去锁化 + 优先级分级 | M87 | M | 无 | >16 worker 窃取不成串行点 |
| 3.10 | 音频 ITD + 效果链 + 卷积混响 + 流式解码 | M57/M58/M59 | XL | 1.2 | 可分辨前后；室内外有混响差；内存与时长解耦 |
| 3.11 | RHI 显存逐出/整理 | M90 | L | 2.9 | 8GB 卡长时间流送峰值可控 |
| 3.12 | Sequencer 预编译 + 混合令牌栈 | M80 | L | 无 | 数百轨每帧成本不随轨数线性涨；支持权重混合 |

## 6.6 Wave 4：固化（防止回退）

| 项 | 内容 | 验收 |
|---|---|---|
| 4.1 确定性回归门禁 | 每模块的 `(State,Input,Config)` 对拍 + 120 步 memcmp；新增模块必须接入 | CI 阻断式 |
| 4.2 架构宪法检查 | 第 5.13 的八条"不要学"变成 PR checklist | 每条有反例测试 |
| 4.3 证据账本更新 | 每季度重跑本审计，行号随源码漂移更新 | 报告版本化 |
| 4.4 性能基线 | 每个 Wave 结束固化一组场景（室内 64 灯 / 大世界 5km / 100 万粒子 / 百 AI） | 帧时间与显存双指标 |

## 6.7 依赖关系图（关键路径）

```
Wave0: 0.1 0.2 0.3 0.4 0.5 0.6 0.7   （互不依赖，可并行）
          │
Wave1: 1.5(TAA/速度缓冲) ──► 1.3(GPU蒙皮) ──► 3.1(TSR高级)
       1.6(GJK/流形/通道) ──► 1.4(刚体) ──► 1.1? 否（1.1 独立）
       1.7(导航多span) ──► 2.7(Recast全流水线)
       1.8(资产容器) ──► 2.8(HLOD/LevelInstance)
       1.9(VSM S1-S4) ──► 2.1(VSM S5-S7) ──► 3.2(MegaLights)
       0.2(GI G1) ──► 2.2(GI G2-G3)
       2.1 ──► 2.3(体积雾局域光)
       0.3(v3) ──► 2.5(虚拟几何闭环)
Wave2/3 其余项按表内前置执行
```

**关键路径判定**：最长链是 `1.6 → 1.4 → (物理玩法) → 3.x`，其次是 `1.9 → 2.1 → 3.2`。因此 **Wave 1 必须同时启动 1.6 与 1.9**，否则两条长链会串行化整个路线图。

## 6.8 资源与风险

| 风险 | 表现 | 对策 |
|---|---|---|
| VSM 只做页表不做缓存 | 帧率不升反降 | S6 必须与 S1–S5 同批排期，不可拆卖 |
| GI 一上来做全量 Lumen | 帧率崩、噪声大 | 强制 G1→G2→G3 分级；低端只走卡片 + 天光 SH |
| 导航多 span 改造拖成"重写导航" | 数月无产出 | 先只扩"每格 N span + 区域号"，A* 与 funnel 后补 |
| 资产容器与热更/工具链耦合 | 迁移失控 | 先做"容器格式 + 分块压缩"，保持 `.masset` 逻辑视图不变 |
| 音频后端平台差异 | 某平台无声/爆音 | 先做一个平台跑通，抽象 `IAudioDeviceType` 再扩 |
| 为了像 UE 引入反射 | 确定性/headless 能力受损 | 第 5.13 条作为 PR 阻断项 |

---

# 附录 A 证据强度与不确定性声明

## A.1 高置信（已实读、可直接引用）

- Maho 侧：Atmosphere / PostProcess / Water / GPUDriven / Material / VoxelSDF / SurfaceCache / VirtualTexture / MeshFeature / RenderKit / NanoMesh / SpatialAccel / StreamingCore / Terrain / VolumetricCloud / Foliage / PCGScatter / Physics / Animation / VFX / Audio / UI / WorldPartition / Navigation / AI / Ability / Input / Camera / Sequencer / GameplayRuntime / GameplayTags / DataTable / GameplaySave / ECS / Task / Asset / RHI 的头文件与核心实现；行号来自 `read`/`grep` 实读输出。
- UE 侧：VSM 全链路（页表/clipmap/marking/receiver mask/HZB 页剔除/SMRT/屏幕射线/页缓存）、LightGridInjection、BRDF.ush、Lumen 追踪阶梯/屏幕探针/辐射缓存/反射/Radiosity、TSR 五 pass、Local Exposure、PostProcessVolume 混合、Nanite（剔除/层次/光栅/binning/流式/解码/WPO/Impostor）、VT（反馈压缩/页表光栅/各向异性/Adaptive）、SkyAtmosphere/VolumetricFog/VolumetricCloud、Landscape、Water、Foliage、PCG、Chaos（GJK/EPA/SimSweep/MidPhase/XPBD/PBD）、CharacterMovement/Mover、GpuSkin/ACL/PoseSearch/Inertialization/DeadBlending/PBIK、Niagara（dispatch/sort/indirect/NeighborGrid/AsyncTrace）、AudioMixer/ITD/ConvolutionReverb、Slate/CommonUI/MVVM、Recast/Detour/DetourCrowd/DetourTileCache、StateTree/BT/EQS/Perception、GAS/EnhancedInput/Cameras/MovieScene、TaskGraph/Mass/IoStore/VulkanRHI。

## A.2 存在不确定性（已在正文标注）

1. **`VSM_PAGE_SIZE` 的宏定义位置**：`VirtualShadowMapArray.h:69` 引用该宏，但宏本体未在 `Renderer/` 与 `Shaders/Private/` 下检索到（估计在 ShaderParameterStruct 或 RenderCore 侧）。结论"页 128 / 16k²"依据的是同文件 `:66` 的注释文字"128x128 = 16k"，有直接文字依据，仅宏定义位置未定位。
2. **Maho 主视图 BRDF 的"实际生效版本"**：`MaterialGlslEmitter.cpp:724,1014` 会发射 `MahoEvaluateDefaultLit`，`GPUDrivenShaders.h:2002-2043` 另有一份内联分支。判定依据是 `MeshFeatureModule.cpp:1419-1426` 的静态断言与 RenderKit 的 pass 装配，**未做运行时验证**。若实际走 Material 发射路径，"主视图没有多散射补偿"需修正，但"两套并存"结论仍成立。
3. **`bEnableLodDither` 默认值**：`MaterialTileBinning.h` 注释称默认关闭，字段实际定义位置未逐一定位。
4. **Atmosphere 的 `R8_UNorm` 阴影图集是否在任何路径真正创建**：`AtmosphereModule.cpp:582-592` 声明了它，默认路径由 host 提供 D32 图集（`MeshFeatureModule.cpp:1710-1712`），故标注为"潜在隐患"而非"当前缺陷"。
5. **所有性能表述均为结构性推断**（如"每像素最多 96 次 GGX 求值"来自 `KGDMaxLocalLights = 96` 与循环结构），**不含任何实测帧时间**。
6. **未逐行覆盖**：Substrate 完整 slab 树（仅确认存在与位置）；MegaLights 完整采样/去噪（仅确认入口）；UE VolumetricFog/SkyAtmosphere 完整实现（Maho 侧判基本对齐，未逐行对账）；各模块单元测试与回归基线。

## A.3 事实纠正（防止把 P2 误判成 P0，或把非代差当缺口）

| 原表述 | 实际 | 影响 |
|---|---|---|
| "UE 有流送源速度预加载，Maho 没有" | UE 的 `Velocity` 只进格排序（`WorldPartitionRuntimeCellData.cpp:73-98`），不扩张加载形状；`InExtraRadius/InExtraAngle` 只被迟滞带使用 | Maho 缺的是**排序优先级**（P2），不是预加载（P0） |
| "UE 地形默认 16 层，Maho 只有 8 层" | UE 默认 `MaxNumberOfLayers = 8`（`LandscapeSettings.h:86`，可配） | **不是代差**；Maho 与 UE 默认同级 |
| "UE 用双四元数蒙皮抗糖果纸" | UE 5.6 GPU 蒙皮同为 LBS（`GpuSkinVertexFactory.ush:526-566`），`TDualQuat` 只是数学类型 | **不构成代差，不应补** |
| "Maho 的 TaskGraph 是无锁的" | 窃取路径用 `std::mutex` + `condition_variable`（`WorkerPool.cpp:113-160`） | 反向优势应表述为**声明式依赖**，不是无锁 |
| "UE 有 ZenLoader 可对标" | 本机 checkout 无 ZenLoader、无 IoStoreOnDemand；Zen 只有服务端/客户端 | 可对标的是 Core 的 IoStore/IoDispatcher |

# 附录 B 复核方法（供下一轮审计复用）

1. **缺口判定用"目录内全量 grep 零命中"**，不用印象。示例：`HLOD`、`LevelInstance`、`Collision|Physics|Raycast|Trace`、`BoneIndices|BoneWeights|Skin`、`VkPipelineCache`。
2. **行号必须来自实读**；引用区间时给"起-止 + 关键符号"，避免只给单行导致上下文丢失。
3. **同一算法在多个模块重复实现时，全部列出并标注"权威版/实际版/采样版"**（如 CSM 三份）。
4. **判定"基本对齐"时要给出反证**（如 DQS、Landscape 8 层），否则容易把行业默认当成 UE 优势。
5. **性能结论只做结构性推断**，不写实测数字；若未来有 profiler 数据，另开附录而非改写本文。

# 附录 C 术语与缩写

| 缩写 | 含义 |
|---|---|
| VSM | Virtual Shadow Maps（虚拟阴影图） |
| CSM | Cascaded Shadow Maps（级联阴影） |
| SMRT | Shadow Map Ray Tracing（阴影图射线追踪，VSM 的软阴影方案） |
| SPG | Screen Probe Gather（Lumen 屏幕探针收集） |
| TSR / TAA | Temporal Super Resolution / Temporal Anti-Aliasing |
| HZB | Hierarchical Z-Buffer（层次 Z 缓冲） |
| VT / RVT / SVT | Virtual Texture / Runtime Virtual Texture / Sparse Virtual Texture |
| CDLOD | Continuous Distance-Dependent Level of Detail |
| DAG | Directed Acyclic Graph（NanoMesh 簇层次） |
| QEM | Quadric Error Metric（二次误差度量） |
| GJK / EPA | Gilbert-Johnson-Keerthi / Expanding Polytope Algorithm |
| TOI | Time of Impact |
| XPBD | Extended Position Based Dynamics |
| MSDF | Multi-channel Signed Distance Field |
| PSO | Pipeline State Object |
| LWC | Large World Coordinates |
| ROI | Return on Investment（本报告指"视觉/可玩收益 ÷ 成本"） |

---

**报告结束。**

> 本报告的全部结论可被源码复核；所有"缺失"均可用对应目录的全量检索复现。若发现行号漂移，以源码为准并更新本报告版本，而不是修改结论措辞。






