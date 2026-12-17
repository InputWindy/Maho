# 材质前的环境间接照度和合成

A19c 在[胜出表面](RENDER_SURFACE_RESOLVE.md)与[逐灯阴影](RENDER_SHADOW_VISIBILITY.md)完成后，分别计算环境照度、合成材质前入射照度。来源和公式见 [UE 5.6.1 天光蒸馏](ue_distill/RenderSkyIrradiance.md)和[漫反射积分](ue_distill/RenderIndirectReception.md)。服务为 `IGpuSceneV12`。深度保持 v2，光格、表面、直接照度和间接照度为 v1。

## 项目如何提供环境

原生场景索引 MSI1 的完整 SHA-256 覆盖环境存在位和已解析参数。项目用 `Environment.bHasSkyLight` 区分缺失和存在。只在存在时从 `WorldFx` 读取两种线性 RGB 和强度。上半球辐亮度 U 为 `SkyLightColor * SkyIntensityScale`，下半球 D 为 `SkyLowerHemisphereColor`。颜色分量与强度必须有限、非负。未给天光块时没有这一路能量。已给天光块但未填子项时沿用项目解析值，索引只记块的存在性。合法零强度仍可有地面辐亮度。光表中的天空类型不重复贡献。

`FSceneViewBudget.IndirectLighting` 要求启用 `ShadowVisibility`。同一注册内，项目用默认部署或 `FSceneRequest.Sky` 给出整份输入。外部提供值的修订字段须为零。项目从 1 开始分配内容修订，存在位或七个原始参数字变化才推进，入队成功后才记住新内容。灯表修订独立。每个在途提交保存自己的输入。重录逐个核对实际图、相机和上游发布，回执按设备、提交和帧槽匹配。失败代不能确认深度历史或驱动流送。没有跨视图或跨代缓存。

## 设备计算

1. `Indirect.Evaluate` 读取整幅胜出表面及其报告。世界上轴为 +Y，镜像已在光栅绕序处理。双面背向时法线取负一次。对单位法线 N，积分为 E = π [U (1 + N.y)/2 + D (1 − N.y)/2]。这是两片常值半球辐亮度对截余弦核的解析积分。弱侧权重用 (N.x² + N.z²) / [2 (1 + |N.y|)] 求得，先将该侧辐亮度分别乘入横向分量再做第二次乘法，保留近极方向的小贡献。强侧权为 1 减弱侧权。
2. `Indirect.Compose` 独立读取第一步的 RGB 和 `FDirectFrame.ShadowPixels` 的受影 RGB。逐像素核对来源、修订和覆盖标志，按线性量直接相加。保留 A19a 的未遮挡直接照度、A19b 的受影直接照度、当前间接照度和合成照度四份可分查的图资源。`FSceneRequest.IndirectConsumers` 在同图 VT 反馈压实前借用结果。
3. 背景全零。无效法线的胜者保留覆盖，照度为零。天光缺失或有效黑色均可使合成值等于受影直接照度，报告可区分来源。输入、积分、合成任一步发生非有限值时标记故障，丢弃此帧反馈。没有额外颜色倍率、材质求值、朗伯除 π、曝光或最终显示变换。项目的混合光源单位与环境没有一致测光标定，不能把结果整体当作实测 Lux。
4. 此处是未遮蔽的环境漫反射照度。逐灯阴影只影响直接光。局部天空遮蔽需要有方向的可见性输入。这里没有实时天空捕获、局部间接反弹或多跳全局光照。

## 布局、容量与读回

见 [IIndirectLighting.h](../Plugins/Rendering/GpuScene/Public/GpuScene/IIndirectLighting.h)。84 字节推送常量保存三个快照、灯修订、视图与尺寸、天光修订、存在位及七个浮点原始字。每组 64 线程，按行主序连续读写，工作组二维派发。每个并发视图增加四个缓冲预算（含回读）和四个图操作。N 个位置的图内新增量为 128 + 32N 字节。上游表面单缓冲 128 MiB 限制 N 至多 4,194,304，阴影还受灯槽高水位限制。生产仅异步读 128 字节报告。检查额外读 32N 字节。检查环按在途帧数与允许的最大尺寸预留。检查窗口只影响上游表面详细行，整图照度仍会生产和消费。

| 位置 | 32 位字内容 |
| --- | --- |
| 报告 0–11 | 版本、视图、宽高、场景、几何、纹理快照与灯表修订，双字低位在前 |
| 报告 12–22 | 天光修订低高字、存在位、故障、上色 RGB、下色 RGB、强度 |
| 报告 23–31 | 覆盖、有效法线、间接受光、消费、合成受光、直接受光、求值位置、合成位置、保留零 |
| Irradiance | 每位置 RGB 与覆盖、正面、遮罩、镜像、有效法线标志 |
| Pixels | 每位置合成 RGB 与逐灯遮挡后直接照度原标志 |

## 独立部署复验

在已发布的三件原生场景目录运行。检查输出的 `views[].indirectLight` 包含报告及两段缓冲的字节偏移和字数。可在有天光的部署上加 `--cycle-sky` 复验移除、拒交重试及恢复。

```powershell
$root = 'Saved/RenderPipeline/a7/review/final-scene'
$revision = 'f5c5acfc43ac2276f2e3f8e3d29c898c547dc589b4b7503ba91c3d2d9d58279b'
$dump = "Saved/irradiance-$([guid]::NewGuid()).bin"
$env:VK_LAYER_VALIDATE_SYNC = '1'
& ./build/runtime/bin/Release/MahoGamePlayer.exe `
    --inspect-view-culling --stream-views --raster-depth --occlusion --light-grid `
    --raster-type=hybrid --resolve-surface --direct-light --shadow-visibility --indirect-light `
    "--scene-dir=$root" "--scene-revision=$revision" '--cameras=grain,field,landscape,bastion' `
    --views-per-frame=2 --width=640 --height=360 --pixel-error=0 --io-workers=4 `
    --io-pages=128 --batch-pages=64 --trim "--gpu-dump=$dump"
```


## 设备结果与独立复算

本轮记录位于 `Saved/RenderPipeline/a19c/review`。发布同一组三件场景的原版和五个光照变体，保持 11 个资源键不变。按上面的四台相机逐点对照，原版共 11,586 个胜出点，其中 115 个有直接贡献且逐灯全部被挡，仍收到环境照度。下表统计 RGB 至少一个分量变动的位置数，见 `native-revisions.json` 和 `n1-native-proof.json`。

| 单独改变的输入 | 受影直接照度 | 环境间接照度 | 合成照度 |
| --- | ---: | ---: | ---: |
| 上半球强度减半 | 0 | 11,586 | 11,586 |
| 移除天光 | 0 | 11,586 | 11,586 |
| 改上半球颜色 | 0 | 11,586 | 11,586 |
| 下半球置黑 | 0 | 11,579 | 11,577 |
| 移除太阳 | 10,802 | 0 | 10,802 |

下半球置黑时，两个位置的间接变化在加上较亮的直接光后舍入到同一个浮点数。原法线、两路输入和结果见 `n1-ground-rounding.json`。另在独立控制场景移动投射者和移除蓝灯，分别改变了 4,920 和 13,358 个点，环境项均未变。旋转接收面使正反两侧的照度交换，镜像不重复翻面。近极位置的法线纵分量已舍入至 −1，亮上半球仍产生 23.909729 的红色贡献，见 `e1-causes.json`。

Release 混合路径的 215 个导出视图共 30,331,871 个位置。复核 24,043,194 个背景、13,600 个无有效法线的胜者和 6,275,077 个有效接收点。后者中 1,503,749 个点的直接照度被完全挡住，间接照度仍为正。用双精度独立求法线倾角 θ，以 cos²(θ/2) 和 sin²(θ/2) 为两侧投影面积占比。每通道绝对误差除以 max(1, 参考值)，环境项最大 5.053 × 10⁻⁷，合成项最大 4.773 × 10⁻⁷。以设备实际的两路输入做单精度加法，逐字复现全部合成 RGB。见 `skycheck.py`、`r1-sky.json`。这些测量只适用于上述样本，全岛联调另验。
