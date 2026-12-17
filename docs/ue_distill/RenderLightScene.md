# GPU 场景的光表、更新和单位

只读核对 UE 5.6.1 CL 44394996。路径从 `Engine/` 起算，R 为 `Source/Runtime/Renderer/Private/`，C 为 `Source/Runtime/Engine/Private/Components/`，S 为 `Shaders/Private/`。本文补充[光源剔除](RenderLightCulling.md)与[GPU 场景](RenderGpuScene.md)中从稳定身份到消费者的上游链路。

## 数据所有权和时序

| 源码位置 | 观察及移植边界 |
| --- | --- |
| R/RendererScene.cpp:2185–2192、3488、3565、4751–4804 | 场景以稀疏数组分配 LightSceneInfo.Id。图内持有变更集，先收集曾经分配过的删除项与掩码，为预更新回调提供旧号，再从数组移除。无号已删除的创建请求不会产生新槽。只保留裸数组下标无法区分前后两次分配。 |
| R/RendererScene.cpp:4806–4865 | 然后处理存活灯的变换、颜色、间接和体积参数，合并新增时的移动，最后分配新灯号，广播带有新上界和新增号的变更集，再调用 GPUScene。未移动的灯也会因强度等变化而失效。 |
| R/GPUScene.cpp:2280–2283、742–785、809–827 | OnPostLightSceneInfoUpdate 触发独立的 UpdateGPULights。容量从稀疏数组最大索引和可表示的上限求得。只为新增和修改生成按灯号寻址的散写。依赖上次设置任务，支持异步调整和上传，空批仍校核长度。Maho 如无法表示整个表应在发布前报告预算不足。 |
| R/GPUScene.cpp:786–808 | 校验配置对每个已分配槽重新取值比较。空洞的清理在该调试镜像中，不能据此断言 GPU 已清空所有删除项。Maho 若按槽扫描，必须明确写无效记录或有独立且完整的存活索引。 |
| R/GPUScene.cpp:830–858、1054–1074，S/SceneData.ush:1424–1453 | 独立池化缓冲被图注册为只读视图。InitLightData 取得高低位位置和代理形状参数。GetLightSceneData 按灯号乘步长从字节缓冲读出对应字段。它没有完整颜色、单位、投影身份。R/LightGridInjection.cpp:495–533 还会写入按视图打包的颜色和场景编号。单查场景缓冲的绑定不能证明像素着色实际取到了光表。 |
| R/RendererScene.cpp:2334–2378 | 天空光走 SetSkyLight 与 DisableSkyLight 的独立栈。不能把天空标志并入方向光数量或当成间接光结果。 |

对于 Maho，应将部署稳定标识和运行时的表会话、槽、槽代次及内容修订区分开。每份提交记录其所见版本与实际图资源。更新用同图有序写读，或者为在途的读者保留独立版本。失败提交不能提前发布或推进脏游标，已提交但反馈读取失败也不能当作未提交而重用尚未完成的资源。消费者查表先判存活与代次。清除失效项、跨帧作业的退休和同号复配需在设备上分别观察，详见[提交依据](RenderSubmission.md)。

## 方位和形状

- C/DirectionalLightComponent.cpp:401–415、1463 以照度 Lux 表达强度，方向取发光轴反向，即受光点指向光。没有有限影响球，半径字段在该代理中表示光源半角的正弦。
- C/SpotLightComponent.cpp:47–71、140–145、205–215 用发光方向构造包围球，给着色器的是反向。分开给出位置、影响半径倒数、光源半径、外半角余弦和内外余弦差倒数。UE 代理先限制角度并使内外角错开。若采用允许相等的原生半角，必须另行定义硬边，处理余弦经舍入相等和灯位与采样点重合，不能直接照搬除法。
- C/RectLightComponent.cpp:353–371 需要矩形切轴、源宽高、遮扉角和长度，光色也涉及面积。项目只有球形源半径，无法用它还原上述参数。

## 量纲和可用输入

C/PointLightComponent.cpp:199–229 与 C/SpotLightComponent.cpp:237–267 的逆平方分支使用厘米距离。Candelas 系数乘 100²，Lumens 另除发射立体角，点光为 4π，聚光为 2π(1 − cos θ)，θ 为外半角。若距离用米，去掉厘米换算因子。极窄角可用恒等式 4π sin²(θ/2) 求立体角。EV 经 `Source/Runtime/RenderCore/Public/RenderUtils.h:664–673` 的 EV100ToLuminance 求 2 的 EV 次幂，零和负数都有效。UE 的旧无单位模式在厘米路径乘 16。以上是 UE 的数值语义。项目对旧无单位模式另有约定。

项目路径相对 `Projects/DefaultGame/Plugins/ProjectImporter/`，P 表示 `Public/ProjectImporter/`。

- P/ProjectImporterTypes.h:491–559、P/RenderSceneIndexFields.h:105–121、P/RenderSceneIndexValidation.h:58–70。项目以米提供位置与两个不同半径。局部灯影响半径须正，发光体半径允许为零。方向、聚光、矩形的方向须非零，聚光内外角以度给出，满足 0 ≤ 内 ≤ 外 < 90 且外 > 0。矩形仅有项目已声明的点光兼容语义，保留原类型。天空为单独类型，另有世界天空参数。不要以强度或几何筛选丢失源记录。
- Private/ManifestParser.cpp:1235–1283 将原值、阴影请求、体积散射和单位是否写明等传给索引。P/ProjectImporterTypes.h:526–558 定义单位编号依次为 Lumens、Candelas、Unitless、Ev、Lux。缺省单位字段是 Lumens，方向光按 Lux 解释，保留原值和显式标志。原生 Unitless 是原样传递。局部灯的 Lux 在没有参考距离时不能物理换算。Private/WorldEnvironment.cpp:864–875 旧路径按无单位处理，新的消费者应明确标记这类不兼容条件。MSI1 不含 Nits。原始作者单位和着色换算结果需可分别追踪。
- Private/WorldEnvironment.cpp:185–207、766–801 确认部署方向为发光轴，太阳的受光方向取反，聚光按原轴。旧路径会改写地平线以下的方向、缩减灯数、改变半径和半角。`Plugins/WorldFX/Atmosphere/Public/Atmosphere/IAtmosphere.h:508–538` 的点光辅助函数也会将非正 EV 排除。新的光表应从部署逐项保留，光锥判定用从光源指向受光点的向量与发光轴比对。
- 三件 A7 部署检查的 scene.environment.lights 只有 Sun，一盏显式 Lux 方向光。仅在此样本上无法证明任何局部灯裁剪、负 EV、空集或删除复用行为。需由同一部署链提供独立变体，比较 GPU 的最终覆盖像素、完整候选和读取到的各源项。阴影请求标志仅表示需要投影，验证阴影和间接光仍需真实生产与消费。
