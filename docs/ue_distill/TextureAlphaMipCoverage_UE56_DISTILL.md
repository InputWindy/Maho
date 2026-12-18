# UE 5.6 Alpha Mip Coverage Preservation（TextureCompressor / ImageCore）蒸馏报告

- 任务编号：P1（Alpha Mip Coverage Preservation）
- 源码版本：UE 5.6 参考源码
- 读取范围：`Engine/Source`、`Engine/Plugins`、`Engine/Shaders`
- 约束：本报告仅记录只读源码调研结论并落盘到 `docs/ue_distill/`。
- 引用约定：路径统一写成 `Engine/...`；同一小节内后续引用可能用文件名简写；行号以本次实际读取的 UE 5.6 源码为准。

---

## 0. 结论速览

1. **5.6 中不存在名为 `bPreserveAlphaCoverage` 或 `ScaleAlphaForCoverage` 的符号。** 实际对外开关是 `FTextureBuildSettings::bDoScaleMipsForAlphaCoverage`，阈值是 `AlphaCoverageThresholds`（`FVector4f`，每通道独立，0 表示关闭该通道）。实际函数是 `ComputeAlphaCoverage` 与 `ComputeAlphaScale`。全量检索 `Engine/Source`、`Engine/Plugins`、`Engine/Shaders` 均未命中前述两个名字。依据：`Engine/Source/Developer/TextureCompressor/Public/TextureCompressorModule.h:139-142`、`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:449-604`。
2. **核心实现不在 ImageCore，而在 TextureCompressor。** ImageCore 只有通用 `FImageCore::ResizeImage`，它提供可选 `Flag_AlphaWeighted`（按 A 加权过滤 RGB），但 5.6 中该标志没有任何调用者，更未接入 Mip 生成链。依据：`Engine/Source/Runtime/ImageCore/Public/ImageCore.h:1049`、`Engine/Source/Runtime/ImageCore/Private/ImageCore.cpp:2193-2197`。
3. **覆盖率的参考目标在 Mip 链开始时从 Mip0（已做顶图处理后的顶图）计算一次；** 每一级在**父图**上求解一个每通道 `AlphaScale`，然后先做滤波、再乘该 `AlphaScale` 得到子级。覆盖率不是在子级下采样结果上复核，也没有对压缩后结果做二次补偿。依据：`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:1899-1909,977-981`。
4. **Mip0 覆盖率是硬阈值计数，不是超采样/双线性子像素评估，也不是按覆盖率面积积分。** 判定式是逐通道 `pixel >= threshold`（缩放后写成 `pixel >= DetermineScaledThreshold(threshold, scale)`），未命中像素计 0、命中计 1。依据：`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:449-548`（比较在 `478` 与 `526`）。
5. **每级 Scale 求解是 8 轮共享向量二分搜索**：每通道独立更新 `[Min=0, Max=4]`，初值 1；误差容忍 `KINDA_SMALL_NUMBER = 1e-4`；4 通道同时收敛才提前退出；8 轮耗尽后返回的可能是**从未测试过的中点**。源码注释明确承认这不是好办法，建议改用直方图并记住最接近值。依据：`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:550-604`、`Engine/Source/Runtime/Core/Public/Math/Vector4.h:820-823`、`Engine/Source/Runtime/Core/Public/Math/UnrealMathUtility.h:130`。
6. **Alpha 是线性量。** Mip 链在 `RGBA32F + Linear` 工作图上运行；sRGB 只解码 RGB，A 保持 `A/255` 线性值。因此阈值与覆盖率都定义在线性 Alpha 上，不是 sRGB 编码值。依据：`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:1817`、`Engine/Source/Runtime/Core/Public/Math/Color.h:790-796`、`Engine/Source/Runtime/ImageCore/Private/ImageCore.cpp:1837`。
7. **RGB 没有 Alpha-weighted 下采样。** 2x2 箱式滤波直接对 RGBA 四通道等权求和，不做预乘；`AlphaScale` 对四通道是同一个向量乘法，但默认场景下 RGB 的阈值是 0、Scale 恒为 1。5.6 不做防黑边渗色的 Alpha 加权。依据：`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:690-698`。
8. **顺序：Mip 下采样（含覆盖率缩放）在压缩之前。** `BuildTextureMips` 先生成含覆盖率的 Mip 链，随后 `CompressMipChain` 才把 Mip 交给 BC7/BC3 等格式编码器；覆盖率不会在 BC 压缩后重算。依据：`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:3941,4091`。
9. **无 1x1 / 2x2 特殊覆盖率分支。** 统一走同一套二分；小到 1x1 时覆盖率只有 0 或 1 两档，目标值可能根本不可达，此时只能返回边界附近的尺度。非 2 次幂时地址模式切到 Clamp，且 2x2 降采样只采样源图左上 2x2、不会对最后一列/行做面积平均。依据：`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:952-953,1195-1208,687-693`。
10. **对 Maho TextureBuilder 的结论**：复用 UE“Mip0 定目标、阈值硬比较、每级在父图重解”的语义，并吸收 `DetermineScaledThreshold` 的浮点边界思想；**不要照搬 UE 的 8 轮二分**（UE 自己也承认其缺陷），保留 Maho 现有的“对量化 RGBA8 做直方图穷举可达覆盖率阶梯、量化后应用”的精确解更优。UE 的 2x2 非 2 次幂行为、Alpha 加权缺失、压缩后不补偿等都应作为已知偏差显式记录，而不是悄悄复制。

---

## 1. 模块入口索引与调用链

### 1.1 名称纠偏

| 任务中提到的名字 | 5.6 实际情况 |
|---|---|
| `bPreserveAlphaCoverage` | 不存在。开关为 `bDoScaleMipsForAlphaCoverage`（`Engine/Source/Developer/TextureCompressor/Public/TextureCompressorModule.h:139-140`；`Engine/Source/Runtime/Engine/Classes/Engine/Texture.h:1328-1330`） |
| `ScaleAlphaForCoverage` | 不存在。求尺度函数为 `ComputeAlphaScale`（`Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:550-604`） |
| `AlphaCoverageThresholds` | 存在，`FVector4f` / `FVector4`，逐通道阈值，0 禁用该通道（`.../Public/TextureCompressorModule.h:141-142`；`.../Classes/Engine/Texture.h:1332-1334`） |
| `ComputeAlphaCoverage` | 存在（`.../Private/TextureCompressorModule.cpp:449-548`） |

### 1.2 配置入口与构建设置流

| 层 | 位置 | 作用 |
|---|---|---|
| Texture 资产 | `Engine/Source/Runtime/Engine/Classes/Engine/Texture.h:1328-1334` | 暴露 `bDoScaleMipsForAlphaCoverage` 与 `AlphaCoverageThresholds`；注释明确“0 means disable channel”，建议 0.5–0.9、不要用 1.0 |
| Texture 工厂 | `Engine/Source/Editor/UnrealEd/Classes/Factories/TextureFactory.h:115-125` | 编辑器默认：开关 false，阈值 `(0,0,0,0.75)` |
| Texture 载入修补 | `Engine/Source/Runtime/Engine/Private/Texture.cpp:226-230` | 若开关 false 且阈值全 0，则把 A 阈值置 0.75（开关仍 false） |
| 旧版兼容 | `Engine/Source/Runtime/Engine/Private/Texture.cpp:1094-1111` | 旧包未传开关时，用阈值推断是否启用；`(0,0,0,1)` 视为历史误默认，可按 config 保留旧行为 |
| 构建设置生成 | `Engine/Source/Runtime/Engine/Private/TextureDerivedData.cpp:1298-1309` | 仅当 `bDoScaleMipsForAlphaCoverage && Thresholds != (0,0,0,0)` 才打开构建开关，否则强制关闭并清零阈值 |
| DDC 序列化 | `Engine/Source/Runtime/Engine/Private/TextureDerivedData.cpp:329-333` | 开启时阈值写入 key；`442-449` 另加版本 Guid 避免缓存串用 |
| 构建命令 | `Engine/Source/Runtime/Engine/Private/TextureDerivedDataBuildUtils.cpp:120-125` | 仅当开关为真才写入 `AlphaCoverageThresholds` 字段 |
| 构建 Worker 读取 | `Engine/Source/Developer/TextureBuild/Private/TextureBuildFunction.cpp:105-106` | 将 CB 字段回填到 `FTextureBuildSettings` |
| 构建设置定义 | `Engine/Source/Developer/TextureCompressor/Public/TextureCompressorModule.h:139-142,346-348` | 字段与默认值（开关 false、阈值全 0） |

### 1.3 调用链

```
Texture.bDoScaleMipsForAlphaCoverage / AlphaCoverageThresholds
        │  TextureDerivedData.cpp:1298-1309（双条件门控）
        ▼
FTextureBuildSettings
        │  ITextureCompressorModule::BuildTexture
        ▼
BuildTextureMips(...)                         TextureCompressorModule.cpp:3941（定义 4145）
  ├─ LinearizeToWorkingColorSpace(...)        1725-1797，转到 RGBA32F/Linear
  ├─ GenerateMipChain(Settings, BaseMip, ...) 1799
  │    ├─ Mip0 目标覆盖：ComputeAlphaCoverage(Thresholds, Scales=(1,1,1,1), BaseMip)
  │    │                                    1900-1909, 449-548
  │    └─ 逐级：
  │        GenerateSharpenedMipB8G8R8A8(...) 1979-1993
  │          ├─ AlphaScale = ComputeAlphaScale(Target, Thresholds, parent)
  │          │                              977-981, 550-604
  │          ├─ Filter(parent)              2x2:690-695；大核:795-805 / 842-848 / 889-923
  │          └─ child = Filter(parent) * AlphaScale   663,698,836,844,917
  ├─ 顶图颜色调整 / Bokeh / FlipGreen 等       4604-4625
  ├─ 再次 GenerateMipChain 补齐剩余 Mip        4653-4662
  ▼
CompressMipChain(...)                        TextureCompressorModule.cpp:4091（定义 3481）
  └─ TextureFormat->CompressImageEx(...)     3562-3574（BC7/BC3/... 编码）
```

关键入口与行号：

- 构建入口：`TextureCompressorModule.cpp:3883`（`BuildTexture`），生成 Mip 在 `3941`，压缩在 `4091`。
- Mip 链主函数：`ITextureCompressorModule::GenerateMipChain`，`TextureCompressorModule.cpp:1799-2040+`。
- Mip0 目标覆盖计算：`1900-1909`；每级生成调用：`1977-1994`（传入 `AlphaCoverages`、`AlphaCoverageThresholds`）。
- 压缩器入口：`CompressMipChain` `3481-3586`，逐 Mip `TextureFormat->CompressImageEx` `3562-3574`。
- 相机：`bDoScaleMipsForAlphaCoverage` 在 `BuildTextureMips` 局部可见：`1916`，并传给 `GenerateSharpenedMipB8G8R8A8` `1985`。

### 1.4 工作空间、时机与通道语义

**线性域（确凿）**

- `GenerateMipChain` 硬断言输入为 `RGBA32F` 且 `EGammaSpace::Linear`（`TextureCompressorModule.cpp:1817`）。
- 只要需要生成新 Mip，`BuildTextureMips` 会强制线性化：`bLinearize = bNeedLinearize || (GenerateCount > 0) || ...`（`4518-4521`）；顶图走 `LinearizeToWorkingColorSpace`：`4565-4571`，内部 `FImage::Init(..., RGBA32F, Linear)`：`1725-1730`。
- 8 位 sRGB 转线性时，RGB 走 sRGB 查表，**A 直接是 `A * (1/255)`**：`Engine/Source/Runtime/Core/Public/Math/Color.h:790-796`（`FColor` 构造 `FLinearColor`）。`FromSRGBColor` 只是调用该构造：`Color.h:123-126`。
- STBIR 路径同样注明 sRGB 布局下 `A is linear`：`Engine/Source/Runtime/ImageCore/Private/ImageCore.cpp:1837`。
- 因此覆盖率统计与阈值比较都发生在线性 Alpha（线性光域）上；若给 RGB 通道设置阈值，也是在 sRGB 解码后的线性 RGB 上比较，而不是原始 sRGB 码值。

**覆盖率计算的时机（覆盖目标 vs. 每级求解）**

- Mip0 目标在链开始时算一次，输入是传入的 `BaseMip`（正常路径是已完成线性化、颜色调整、Bokeh 等的顶图）：`1900-1909`；顶图处理在 `4604-4625`，随后 `4660-4662` 调 `GenerateMipChain`。
- 每级的 `AlphaScale` 是对**父图**求解的：`GenerateSharpenedMipB8G8R8A8Templ` 在 `978-981` 调 `ComputeAlphaScale(AlphaCoverages, AlphaThresholds, SourceImageData)`，其中 `SourceImageData` 是当前父图。然后才执行滤波并把 `AlphaScale` 乘到结果上（`663/698/836/844/917`）。
- 因此“覆盖是在下采样前还是后算”的精确回答是：**目标覆盖率在下采样前由 Mip0 固定；每级尺度在父图上、滤波之前求解；实际生成的子图上不再重新统计覆盖率**。输出子图是否真的达到目标没有验证循环。

**压缩前后**

- 先生成完整 Mip 链（含 Alpha 缩放），再 `CompressMipChain` 编码压缩格式：`3941` → `4091`。BC7/BC3 编码发生在 Alpha 覆盖处理之后。
- 压缩器可能把浮点 Alpha 量化/拟合到块编码，UE 不会在压缩后重新检查或补偿覆盖率；`bDoScaleMipsForAlphaCoverage` 也不改变 `CompressImageEx` 的接口。

---

## 2. 核心算法与精确数学

### 2.1 把“缩放后比较”改写成“缩放阈值”（`DetermineScaledThreshold`）

源码：`TextureCompressorModule.cpp:391-446`。

原判定式是 `x * Scale >= Threshold`。为了在逐级覆盖率统计时不再对每个像素乘 Scale（且保持与旧结果逐位一致），UE 求最小浮点数 `ScaledThreshold` 使：

```
x * Scale >= Threshold   <=>   x >= ScaledThreshold
```

实现要点：

1. 先算 `ScaledThreshold = Threshold / Scale`（`422`）。
2. 用 `std::nextafter(ScaledThreshold, 0.f)` 得到下一个更小可表示浮点数 `SteppedDown`（`423`）。
3. 若 `SteppedDown * Scale >= Threshold`，说明当前值偏大，下调 1 ULP（`430-434`）。
4. 否则若 `ScaledThreshold * Scale < Threshold`，上调 1 ULP（`435-439`）。
5. 末尾断言“该值够大，且下一个更小浮点数不够大”（`442-443`）。
6. 前置条件：`Threshold > 0 && Scale > 0`（`393`）。

这是纯 C++ 浮点运算（`std::nextafter`），不依赖 UObject/UArchive，可直接移植；其价值是处理“先乘后比较”与“先除阈值再比较”之间的 1 ULP 舍入差异，保证不同路径上对同一个像素得出相同覆盖计数。

### 2.2 Mip0 参考覆盖率（`ComputeAlphaCoverage`）

源码：`TextureCompressorModule.cpp:449-548`。

**本质：逐像素硬阈值、按通道独立计数、最后除以总像素数。**

- 一条快速路径：当 R/G/B 阈值全为 0（只有 A 启用）时，只走单通道 A 计数：`458-489`；`Thresholds[3]` 必须非 0（`462`）；用 `DetermineScaledThreshold(Thresholds[3], Scales[3])`（`464`），逐行并行，`LocalCoverage += (RowPixels[x].A >= ThresholdScaled)`（`473-480`），原子累加（`482-485`），最后 `Coverage[3] = CommonResult / (SizeX * SizeY)`（`485`）。
- 通用路径：对 4 个通道分别处理（`490-545`）。阈值为 0 的通道把缩放阈值设为 `FLT_MAX`（`497-501`），因此永远不通过，覆盖率恒为 0；非 0 通道用 `DetermineScaledThreshold(Thresholds[i], Scales[i])`（`504-506`）。逐像素对 4 通道做 `PixelValue.Component(i) >= ThresholdsScaled[i]`（`524-527`），整数原子累加（`531-535`），最后每通道除以总像素数（`538-540`）。
- 阈值比较统一是 **`>=`**（`478` 与 `526`）。
- 它是硬阈值：命中就是 1，不命中就是 0；没有双线性/超采样/覆盖率面积积分，也没有对半透明像素做连续贡献。

**Mip0 参考值**在 `GenerateMipChain` 中按 `Thresholds` 与 `Scales=(1,1,1,1)` 计算：

```cpp
// TextureCompressorModule.cpp:1899-1909
FVector4f AlphaCoverages(0, 0, 0, 0);
if ( Settings.bDoScaleMipsForAlphaCoverage )
{
    check(Settings.AlphaCoverageThresholds != FVector4f(0,0,0,0));
    ...
    const FVector4f AlphaScales(1, 1, 1, 1);
    AlphaCoverages = ComputeAlphaCoverage(Settings.AlphaCoverageThresholds, AlphaScales, IntermediateSrcView);
}
```

**每通道语义**：`AlphaCoverageThresholds[i] == 0` 表示完全关闭该通道的覆盖保持；非 0 时该通道有自己的目标覆盖率和独立的 `AlphaScale[i]`。虽然名字叫“Alpha Coverage”，实现上 4 个通道对等（`GenerateMipChain:1903` 只检查阈值向量非全 0）。

### 2.3 每级 Alpha Scale 求解（`ComputeAlphaScale`）

源码：`TextureCompressorModule.cpp:550-604`。

**算法：固定 8 轮的向量二分搜索，每通道独立上下界，共享迭代。**

初始状态（`561-563`）：

```
MinAlphaScales = (0, 0, 0, 0)
MaxAlphaScales = (4, 4, 4, 4)
AlphaScales    = (1, 1, 1, 1)
```

循环体（`567-599`）：

```
for i in 0..7:
    computed = ComputeAlphaCoverage(Thresholds, AlphaScales, SourceImage)
    for j in 0..3:
        if Thresholds[j] == 0: continue
        if |computed[j] - target[j]| < KINDA_SMALL_NUMBER: continue   // 1e-4
        if computed[j] < target[j]: Min[j] = AlphaScales[j]
        elif computed[j] > target[j]: Max[j] = AlphaScales[j]
        AlphaScales[j] = (Min[j] + Max[j]) * 0.5
    if computed.Equals(target): break     // 默认容差同样为 1e-4
return AlphaScales
```

精确约束与含义：

- **迭代次数**：最多 8 轮，不是 8 次有效区间折半之后的精确收敛；`567` 的循环写死 8。
- **求解域**：每通道 `[0, 4]`（`561-562`），初值 1（`563`）。因此 Alpha 可以被放大（最高可到 4）也可以被压到接近 0；没有在 `ComputeAlphaScale` 内对最终输出做 `[0,1]` clamp。
- **终止条件**：`ComputedCoverages.Equals(Coverages)`（`595`），即 4 个通道逐通道绝对误差均不超过 `KINDA_SMALL_NUMBER`（`Vector4.h:820-823`；值 `1.e-4f`，`UnrealMathUtility.h:130`）。注意它是整向量相等才提前退出；单通道收敛只是不再更新该通道。
- **误差带**：`575` 的跳过条件同样是 `< KINDA_SMALL_NUMBER`。对 `W*H` 像素的图，1e-4 覆盖误差相当于允许约 `0.0001 * W * H` 个像素不一致；1024² 约 105 像素、2048² 约 419 像素（这是本报告由公式推导出的量级，源码未写出该解释）。
- **返回未测值**：源码注释 `554-559` 明确说这个函数不是好办法，若用二分也应记住哪个值最接近；以及“guess alphascale is best at next midpoint ... we wind up returning an alphascale value we have never tested”（`589-591`）。当 8 轮没有触发 `Equals` 提前退出时，`591` 计算的新中点没有在下一轮被评估，函数直接返回它。**因此返回的 Scale 不保证是测试过的、也不保证是覆盖误差最小的**。
- **0/1 退化**：算法没有单独的“全透明/全不透明”分支。行为完全由“初值 1 的第一轮评估是否已在容差内”决定：
  - 全透明且目标覆盖为 0：`scale=1` 时覆盖为 0，与目标相等，第一轮 `Equals` 即 break，返回 1；Alpha 0 保持 0。
  - 全不透明且目标覆盖为 1：`scale=1` 时覆盖为 1，第一轮 break，返回 1。
  - 目标为 1 但存在低于阈值的像素：`computed < target` 不断抬高 `Min`，`Max` 固定上限 4；8 轮后返回接近 4 的值，但仍可能达不到 1。因为 `Max` 不随最小步长收缩到 4 以外，这只是上限夹持，不是可解性判断。
  - 目标为 0 但存在高于阈值的像素：`computed > target` 不断压低 `Max`，`Min` 固定在 0；若 8 轮内覆盖仍未降到 0，返回的是接近 0 的未测中点（如从 1 开始连续折半时为约 1/256），未必真正达到 0。
  - 单通道阈值为 0：该通道 `continue`（`575`），`AlphaScales[j]` 始终是初值 1。
- **Solves on parent, not child**：`ComputeAlphaScale` 的第三参数是 `SourceImageData`，调用处传的是当前父图（`980` 与 `GenerateSharpenedMipB8G8R8A8Templ:942-981`），不是滤波之后的子图。因此它解的是“父图在缩放后满足目标硬阈值覆盖率”的尺度，并把这个尺度施加到滤波器输出上。
- **尺度可累积 >1**：缩放直接写入子级浮点像素，且下一级继续把上一级（已缩放）图当作父图；没有在链内对中间 Alpha 做 clamp。超出 1 的值到压缩/量化阶段才被格式截断。

### 2.4 AlphaScale 的应用方式与通道行为

Scale 是一个 `FVector4f`，在滤波后被直接按分量乘到 RGBA 上：

- 2x2 路径：先对四通道做 `(A+B+C+D)*0.25`（`690-695`），再 `FilteredColor = FilteredColor * AlphaScaleV`（`697-698`）。
- 大核非可分离路径：累加核权重（`795-805`），普通分支 `Color *= AlphaScaleV`（`843-844`）；`bSharpenWithoutColorShift` 分支在 `836` 做同样乘法。
- 可分离新滤波路径：分离卷积后 `Color *= AlphaScaleV`（`916-917`）。
- 非过滤（点采样）路径：采样后 `FilteredColor *= AlphaScaleV`（`662-663`）。
- 2x2 Simple 快路径（不启用覆盖、非 unfiltered、恰好 2 倍）完全不做缩放：`965-975`；`AllocateTempForMips` 也据此跳过临时缓冲（`728-737`）。**开启覆盖率会禁用该快路径**。

由于 `AlphaScale` 只在 `AlphaThresholds[j] != 0` 的通道上被更新（`575` 的 `continue`），默认只设 A 时 `Scale.R=Scale.G=Scale.B=1`，实际只缩放 A。若把 R/G/B 阈值也设上，则对应通道会被独立缩放——这是“逐通道覆盖保持”，不是 RGB 的 Alpha 加权。

### 2.5 小 Mip、非 2 次幂、体积与边界保护

**尺寸与循环**

- 每级尺寸：`DstSizeX = max(1, SrcSizeX >> 1)`，`DstSizeY = max(1, SrcSizeY >> 1)`（`1942-1943`）。
- 到 1x1 后停止：生成 1x1 后 `break`（`2029-2032`）；若调用时已经是 1x1 则 `check(0)` 并退出（`1935-1940`）。
- 生成函数的维度断言允许 `DestSize == 1` 这种“源不是恰好 2 倍”的退化情况：`(Source/ScaleFactor) == Dest || Dest == 1`（`952-953`）。
- **没有针对 1x1、2x2 的专用覆盖率逻辑**，仍是同一套 `ComputeAlphaScale`。1x1 时覆盖率只可能是 0 或 1，目标若是中间值（例如来自大图 Mip0 的 0.5）便不可达；算法仍会跑 8 轮并返回某个尺度。2x2 同理。
- 上限 4 的 Scale 对 1x1 的主要作用是把原本低于阈值的单像素“顶过”阈值，但只能产生 0/1 两种覆盖，无法命中中间目标。

**非 2 次幂**

- `ComputeAddressMode` 检查 `IsPowerOfTwo(SizeX) && IsPowerOfTwo(SizeY)`；非 2 次幂回退到 `MGTAM_Clamp`（`1195-1208`）。
- `LookupSourceMip<MGTAM_Clamp>` 对 X/Y 做 clamp（`116-120`）；Wrap 用位与，且 `checkSlow` 要求 2 次幂（`106-115`）。
- 2x2 核只取 `(SourceX+0/1, SourceY+0/1)` 四个样本（`687-693`），对 3→1、5→2 这类非 2 倍尺寸没有按覆盖面积加权（例如 3x3→1x1 只采样左上 2x2，第 2 行/列被丢弃）。这是 5.6 TextureCompressor 的既有行为，不是覆盖率特例。
- 4 通道值域：没有被 clamp；非 2 次幂与 clamp 只影响空间采样。

**体积纹理**

- 2D 覆盖率目标是**只用第 0 个 slice** 计算的：`FImageView2D IntermediateSrcView = ConstructConst(*IntermediateSrcPtr, 0)`（`1905`）；然后在循环中对每个 slice 复用同一 `AlphaCoverages`（`1964-1973`），每片各自在父 slice 上求 Scale。体积 Z 方向的混合另在 `1074-1100` 处理（两片结果求平均），且不参与 Alpha 覆盖目标。

**边界保色**

- `bPreserveBorder` 时会在滤波与 Alpha 缩放之后重新绘制 border：`GenerateSharpenedMipB8G8R8A8` 末尾 `if (bReDrawBorder) GenerateMipBorder(...)`（`1103-1106`）。因此最终子图的 border 像素覆盖率可能被重绘覆盖，不服从严格覆盖目标；主路径也有同样的先后关系。
- `bPreserveBorder` 还影响地址模式（`1182-1185`）。

**MaxTextureResolution 路径的特别说明**

- 当源图超过 `MaxTextureResolution` 时，旧路径在裁剪阶段直接调用 `GenerateMipChain`（`4431` 与 `4445`）；源码注释明确承认“this is not exactly the same if AlphaCoverage processing is on”（`4441-4442`），因为逐级 Mip 生成会分别重算覆盖率目标。正常最终链还会在 `4660-4662` 重新从最终顶图生成。涉及最大尺寸裁剪 + 覆盖率时需要按此检查结果差异。
- `bUseNewMipFilter` 且满足附加条件时，MaxTextureResolution 裁剪走 `ResizeImage` 而不是 `GenerateMipChain`（`4378-4410`），该分支被显式排除在 `bDoScaleMipsForAlphaCoverage` 之外（`4379`），所以不会丢覆盖处理。

---

## 3. RGB 是否 Alpha-weighted（防黑边）与 ImageCore 的关系

结论：**5.6 的 Mip 生成链不做 Alpha-weighted RGB 下采样，也不把预乘/反预乘接进覆盖保持链路。**

依据：

- 2x2 核直接对 RGBA 四通道等权相加再乘 0.25：`TextureCompressorModule.cpp:687-698`；没有任何 `RGB * A` 或按 `sum(A)` 归一化的步骤。
- 大核与可分离核同样把 A 当普通通道参与权重求和：`795-805`、`889-923`。
- `AlphaScale` 是四个通道共享的同一个向量乘法（`663/698/836/844/917`），仅当某通道阈值为 0 时该通道的 Scale 保持 1；这不是按 Alpha 对 RGB 加权。
- ImageCore 确实定义了 `EResizeImageFilter::Flag_AlphaWeighted = 256`，注释说“weight RGB by A ... then convert back”：`Engine/Source/Runtime/ImageCore/Public/ImageCore.h:1017-1050`（定义在 `1049`）。
- 实现通过去掉 STBIR layout 的 `_PM` 标志让 STBIR 做 alpha-weighted 过滤：`ImageCore.cpp:1880-1898`，并在 `ResizeImage` 中当该标志存在且 4 通道时切换 `SourceLayout/DestLayout`：`2193-2197`。
- 全量检索 `Engine/Source` 只有上述定义与实现两处命中，`Engine/Plugins` 与 `Engine/Shaders` 无命中；5.6 中该标志**没有调用者**，TextureCompressor 的 Mip 链也不使用 `FImageCore::ResizeImage` 来生成普通 Mip（仅在超大图裁剪的新路径 `4378-4410` 使用默认 filter，且该分支明确排除了 alpha coverage）。因此不能声称“UE 5.6 在同链路做了 Alpha 加权防渗色”。

工程含义：如果 Maho 要解决透明边缘 RGB 黑边，需要把“Alpha-weighted 过滤”当成独立机制设计（例如预乘后再箱式滤波、或参考 ImageCore 的 STBIR 开关），不要把它当作 `bDoScaleMipsForAlphaCoverage` 的等价效果。UE 的覆盖率机制只调整尺度，不改变滤波权重。

---

## 4. 可复用数学/算法清单

| 名称 | UE 位置（符号） | 复用级别 | 说明 |
|---|---|---|---|
| `DetermineScaledThreshold` | `Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp:391-446` | **direct-port** | 纯浮点 + `std::nextafter` ULP 校正；无 UE 运行时依赖。用于保持 `x*Scale >= threshold` 与 `x >= scaledThreshold` 的等价性。若 Maho 改用直方图比较，可作为边界语义的校验工具。 |
| 硬阈值覆盖率 `ComputeAlphaCoverage` 语义 | 同文件 `449-548` | **adapt-interface** | 去掉 `FImageView2D`、`ParallelFor`、原子累加即可；核心是 4 通道独立 `>=` 计数 / 总像素数。若只对 RGBA8 量化图做，Maho 可用 `unsigned` 直方图直接得到等价计数。 |
| 每级目标语义（Mip0 定目标 + 每级重解） | 同文件 `1900-1909`、`977-981`、`978-981` 与调用 `1979-1993` | **adapt-interface** | 重要架构语义：目标只算一次且来自顶图；尺度在父图上求解后施加于滤波输出。Maho 已有 `FCoverage` 以 Mip0 为目标，对应此语义。 |
| `ComputeAlphaScale` 8 轮向量二分 | 同文件 `550-604` | **reference-only**（不建议直接移植） | UE 注释自认有缺陷：返回未测中点、无最接近点保证、无 0/1 专门处理、固定 8 轮、误差容忍 1e-4。若必须与 UE 烘焙结果逐位对齐，才做 parity 模式的 adapt-interface 版本。 |
| Scale 应用（每通道乘到滤波结果） | 同文件 `663/698/836/844/917` | **direct-port** | 简单逐分量乘法；关键是“只更新阈值非 0 的通道”和“先滤波后缩放”。 |
| 2x2 箱式核 / 核权重累加 | 同文件 `672-705`、`762-924` | **reference-only** | Maho 的精确面积盒滤波（覆盖奇数维）优于 UE 的固定 2x2；不要回退成 UE 的非 2 次幂行为。 |
| 2x2 Simple 快路径条件 | 同文件 `928-991`、`728-737` | **reference-only** | 仅作为“为什么开启覆盖率后性能路径会切换”的说明。 |
| Alpha-weighted resize 开关 | `Engine/Source/Runtime/ImageCore/Public/ImageCore.h:1049`、`Private/ImageCore.cpp:1880-1898,2193-2197` | **reference-only / adapt-interface** | 5.6 未接入 Mip 链；若 Maho 单独实现防黑边，可参考其“预乘 RGB→过滤→反预乘”的接口约定，但需自行决定是否使用。 |
| 线性 Alpha 转换约定 | `Engine/Source/Runtime/Core/Public/Math/Color.h:790-796` | **direct-port** | sRGB 只解码 RGB，A 保持线性；阈值在线性光域比较。Maho 的 alpha 处理必须保持同样的线性语义。 |
| 旧版兼容与双条件门控 | `Engine/Source/Runtime/Engine/Private/TextureDerivedData.cpp:1298-1309`；`Texture.cpp:226-230,1094-1111` | **reference-only** | 仅提示“开关和阈值是两个独立状态、全 0 阈值必须关闭”的防御式设计，Maho 无 UObject 版本迁移负担，不必照搬。 |

---

## 5. 对 Maho `TextureBuilder` 的落地裁剪建议

Maho 现有实现（仅作落地对照，不属于 UE 蒸馏结论）：

- `Plugins/Rendering/TextureBuilder/Public/TextureBuilder/TextureFormat.h:20-25`：`FLayer` 只有单个 `float AlphaThreshold` 与 RGBA8 输入，阈值为 0 禁用，正阈值用 `>=`。
- `Plugins/Rendering/TextureBuilder/Public/TextureBuilder/TextureBuilder.h:109-169`：`FCoverage` 已采用“对 Mip0 的量化 alpha 直方图穷举可达覆盖率阶梯、选最小覆盖误差并以最小变化破平”的方案；`EncodeMip` 在量化后应用（`171-183`）；`Reduce` 的下一级工作像素不包含上一级的覆盖缩放（`50-84` 的注释与 `205-228` 的调用顺序）。
- `TextureBuilder.h:27-48`：`FBoxAxis` 覆盖奇数大小的精确面积权重。

建议：

1. **把 UE 的“逐通道阈值向量”作为可选扩展，而不是立即改动现有单 A 阈值契约。** 若后续要支持 RGB 通道覆盖保持或全通道阈值，可引入 `std::array<float,4>`（或保留单 A 默认），语义必须与 UE 对齐：`0` 关闭该通道；硬阈值 `>=`；只在非 0 通道更新 Scale；Scale 在量化/打包前或后应用要明确选择。变更会进入缓存 key 与格式版本（`TextureFormat.h:146-147`），需同步更新版本与验证用例。
2. **保留 Maho 的直方图精确算法，不移植 UE 的 8 轮二分。** UE 自己在 `TextureCompressorModule.cpp:554-559` 承认二分法有“返回未测值、应记住最接近值”的问题。Maho 的 `FCoverage` 对最终 RGBA8 可达阶梯穷举，更符合“覆盖率保持”目标；若要兼容 UE 的 parity，建议做成显式的内部模式并通过测试固定，而不是替换主路径。
3. **固定覆盖率目标的方式要与 UE 的语义一致并写清差量：目标固定来自 Mip0（已处理后的顶图），每级独立调整而不累计。** UE 会把 `AlphaScale` 写回子级再作为下一级父图（`836/844/917` 结合 `1979-1993` 的链式调用），因此 UE 的缩放会跨级累计；Maho 目前 `Reduce` 下一级使用未缩放工作值、仅打包结果应用覆盖（`TextureBuilder.h:50-52` 的约定），不存在 UE 的跨级累计。两者都会保持每级对 Mip0 目标的对齐，但对半透明区域 P1/P2 级数值可能不同。建议在文档和回归用例中明确这是有意设计，避免以后被误判为回归。
4. **不要引入 Alpha-weighted RGB 来冒充 UE 覆盖保持。** UE 5.6 的覆盖率不改变滤波权重，也不做预乘；若 Maho 需要防黑边，应单列为“预乘 Alpha 滤波/分通道过滤”机制，并单独验证；不要与 `AlphaThreshold` 参数混用语义。
5. **保持 Maho 的精确面积盒滤波（含非 2 次幂），不要回退到 UE 的固定 2x2 采样。** UE 的 `GenerateMip2x2` 仅从父图取 2x2，非 2 倍降级时丢弃边缘（证据 `687-693` 与 `952-953`）；Maho `FBoxAxis`（`TextureBuilder.h:27-48`）已经覆盖奇数维度。该差异是改进项，不应为了“像 UE”而回退。
6. **小 Mip 与边界要有契约测试。** 覆盖保持对 1x1/2x2 时目标不可达（只能 0/1 或少量阶梯）、以及 `AlphaThreshold` 接近 `(k+0.5)/255` 的浮点边界，是 UE 源码中实际存在而未被特殊处理的点；Maho 的直方图实现天然更适合处理这类离散可达性问题，建议把以下行为固化为单测：全透明、全不透明、目标 0/1、阈值 0 禁用、单像素 1x1、奇数尺寸降级、常量 Alpha 图在每级目标下不产生无意义缩放、以及打包后重新统计覆盖率满足 `>=` 语义。
7. **线性域约束必须保持。** UE 的 Mip 生成硬断言 `RGBA32F/Linear`（`1817`），sRGB 只处理 RGB；Maho 的 `ToWorkingValue`/`Decode` 已有自己的 sRGB 工作空间约定（`TextureBuilder.h:13-22`、`86-91`），落地时继续保证 Alpha 在线性空间比较，RGB 阈值（若启用）在解码后的线性空间比较，而不是直接比较 sRGB 字节。
8. **压缩顺序与缓存键。** Maho 不做 UE 的 BC7/BC3 压缩；但“覆盖在最终量化/打包之后，且 Mip0 源、阈值和语义都进入身份键”的约束要保留：当前 `FCoverage` 基于输入 Mip0、`Key` 包含阈值与语义（`TextureFormat.h:137-148`），若新增通道阈值或改变应用顺序，必须同步 key 版本，否则会出现缓存返回旧像素的静默错误。
9. **不建议复制 UE 的 `bPreserveBorder` 与 `MaxTextureResolution` 交互。** UE 的 border 重绘发生在缩放之后（`1103-1106`），且最大尺寸裁剪路径对覆盖率有“not exactly the same if AlphaCoverage processing is on”的注释（`4441-4442`）；Maho 的虚拟纹理瓦片边界在打包阶段独立处理，若未来增加 border/裁剪，需明确覆盖率目标是在裁剪前还是裁剪后固定，避免继承这个历史歧义。

---

## 6. 引用文件清单（本次实际读取）

UE 源码参考文件（相对 `Engine/`）：

- `Engine/Source/Developer/TextureCompressor/Private/TextureCompressorModule.cpp`
- `Engine/Source/Developer/TextureCompressor/Public/TextureCompressorModule.h`
- `Engine/Source/Runtime/Engine/Classes/Engine/Texture.h`
- `Engine/Source/Runtime/Engine/Private/Texture.cpp`
- `Engine/Source/Runtime/Engine/Private/TextureDerivedData.cpp`
- `Engine/Source/Runtime/Engine/Private/TextureDerivedDataBuildUtils.cpp`
- `Engine/Source/Developer/TextureBuild/Private/TextureBuildFunction.cpp`
- `Engine/Source/Editor/UnrealEd/Classes/Factories/TextureFactory.h`
- `Engine/Source/Runtime/ImageCore/Public/ImageCore.h`
- `Engine/Source/Runtime/ImageCore/Private/ImageCore.cpp`
- `Engine/Source/Runtime/Core/Public/Math/Color.h`
- `Engine/Source/Runtime/Core/Public/Math/Vector4.h`
- `Engine/Source/Runtime/Core/Public/Math/UnrealMathUtility.h`

项目侧仅用于落地对照（不属于 UE 事实）：

- `Plugins/Rendering/TextureBuilder/Public/TextureBuilder/TextureBuilder.h`
- `Plugins/Rendering/TextureBuilder/Public/TextureBuilder/TextureFormat.h`
- `docs/ue_distill/TextureDerivation.md`
