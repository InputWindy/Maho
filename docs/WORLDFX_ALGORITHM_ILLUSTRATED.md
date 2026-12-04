# WorldFX 六大插件算法图解

> 范围：`Plugins/GameEngine/WorldFX/` 下 6 个兄弟插件（Atmosphere / PostProcess / Terrain / Water / Foliage / VolumetricCloud）。
> 读法：每个模块都在同一套约束下被写出来——**匿名 DLL、只依赖 Math + RHI/Render/Log 接口、对外只收裸 `FRHITextureHandle`、CPU 侧保留一份可判分的参考实现**。
> 本文说明的是「代码真正在算什么」，所有公式都标了源码行号；与注释不一致的地方单独列在第 9 节，没有替代码掩饰。

---

## 0. 十秒版

| 模块 | 一句话算法 | 每帧成本的主要形状 |
|---|---|---|
| **Atmosphere** | Bruneton/Hillaire 的 LUT 分解：透射率只与 `(半径, 天顶角余弦)` 有关，天光只与视线方向有关 → 3 张小 LUT + 一次全屏采样 | 3 次小 dispatch（脏了才重烘）+ 1 次全屏 + froxel 两条 compute |
| **VolumetricCloud** | 可平铺 Perlin-Worley 噪声烘焙成 3 张 3D/2D 图，运行时用壳层求交 + 自适应步进 + 4×4 Bayer 摊销（每帧只步 1/16 像素）+ 历史重投影 | 一次烘焙（永久）+ 1/16 像素的 64 步 raymarch |
| **Terrain** | CDLOD 四叉树：节点按「到相机距离 < 节点边长」分裂，叶节点顶点向父级偶数格点 morph，缝在几何里被消掉 | CPU 选节点 + 每 patch 一次 `DrawIndexed` |
| **Water** | 8 列 Gerstner 叠加（`ΣSteepness ≤ 0.95` 保证雅可比恒正）+ 7 步屏幕空间光学（反投影→折射→焦散→吸收→泡沫→菲涅尔） | 1 次 Draw（无顶点/索引缓冲，网格由 `gl_VertexIndex` 生成） |
| **Foliage** | 三层环形密度网格 + 确定性哈希抖动 + 六道筛选 → `atomicAdd` 压缩写入 → 一次 indirect draw | 1 次 compute dispatch + 1 次 indirect draw |
| **PostProcess** | 5 级 Jimenez Bloom 金字塔 + 64 bin 对数亮度直方图 + 全 GPU 闭环曝光 + AgX/ACES 曲线 | 10 次左右满屏/半屏 pass |

![图 1　六个模块与共享契约](images/worldfx/fig01_worldfx_overview.png)

---

## 1. 这六个模块共享的四个工程决定

看算法之前先看约束，否则很多"奇怪"的写法无法解释。

**① 一个模块 = 一个匿名 DLL，接口只有头文件。**
`MAHO_IMPLEMENT_MODULE(FAtmosphereModule, "Atmosphere", KAtmosphereDependencies)`，依赖表是 `{ nullptr }`（`AtmosphereModule.cpp:1809`）。`dumpbin /DEPENDENTS` 只会看到 `MahoCore.dll + CRT + KERNEL32.dll`。**没装 DLL 时，消费方完全退回自己的路径**（解析高度雾、直绘地形、CPU 摆草、无云阴影）。

**② 跨模块只交换裸纹理句柄，不交换类型。**
Terrain 不认识 Foliage，Foliage 不认识 Terrain：高度图、密度遮罩、场景色、Reverse-Z 深度、天空 cube、云阴影表，全部以 `FRHITextureHandle` 传入。所以"少装一个插件世界还能跑"，代价是**没人替你检查单位与坐标约定**（第 9 节列了几处踩过的坑）。

**③ 每个公式都有第二份实现：CPU 参考 + GLSL 文本。**
`KAtmosphereLutGlsl` / `KTerrainSurfaceGlsl` / `KWaterGlsl` / `KPostProcessMathGlsl` 这些公共片段被 shader 以**文本方式**拼接，C++ 侧逐行镜像（`EvaluateGerstnerCpu` vs `WaterGerstnerSum`、`EvaluateTerrainSurfaceCpu` vs `FS`）。于是沙盒可以在**没有 GPU 的进程**里断言物理性质（`T(天顶) > T(地平线)`、臭氧绿谷、`∫HG = 1`、水平光线雾极限、AgX 在 `[0,100]` 严格单调）。

**④ 一切"按需"：能不变就不重算，能摊销就摊销。**
LUT 用 `bLutDirty` 门控；云用 1/16 摊销 + 历史；草用容量预算（plan 阶段就把格子数压到缓冲容量以下）；地形用距离阈值而不是屏幕空间误差。这是这批代码里最一致的工程取向。

---

## 2. Atmosphere

文件：[IAtmosphere.h](../Plugins/GameEngine/WorldFX/Atmosphere/Public/Atmosphere/IAtmosphere.h)（契约 + 公共 GLSL）、[AtmosphereMath.h](../Plugins/GameEngine/WorldFX/Atmosphere/Private/AtmosphereMath.h)（CPU 参考）、[AtmosphereShaders.h](../Plugins/GameEngine/WorldFX/Atmosphere/Private/AtmosphereShaders.h)（7 个 stage）、[AtmosphereModule.cpp](../Plugins/GameEngine/WorldFX/Atmosphere/Private/AtmosphereModule.cpp)（资源与录制）。

![图 2　Atmosphere 管线与几何约定](images/worldfx/fig02_atmosphere_pipeline.png)

### 2.1 为什么是 LUT，而不是逐像素积分

大气单次散射本质是一条沿视线的积分，每一步还要再沿太阳方向积一次——**双重积分**，逐像素做不起。Bruneton 的分解抓的是两件不变量：

* 透射率 `T` 只依赖「该点到地心的距离 `r`」和「光线与天顶的夹角余弦 `μ`」，与方位角无关 → 一张 256×64 的 2D 表就够（`AtmosphereMath.h:202`）。
* 单次散射只依赖「视线方向」（外加太阳方向，作为每帧常量）→ 一张 192×108 的球面参数化表（`AtmosphereMath.h:213`）。

于是每帧只剩：太阳/海拔变了就重烘 3 张小表，然后一次全屏采样。

### 2.2 三个 LUT 的数据流

```
TransmittanceLUT(256×64) ──┐
   ↑ 32 步中点积分          ├─→ MultiScatteringLUT(32×32) ──┐
   ↑ 光线-球求交（先撞地）  │    64 方向 Fibonacci + 几何级数 │
                            └────────────────────────────────┴─→ SkyViewLUT(192×108) ─→ SkyPass
```

* **Transmittance**：`L = −B + √(B²−(r²−Rt²))`，若光线向下且与地面有交，取更近的根（`AtmosphereMath.h:45-61`）。32 步中点法累加 `σR·e^(−h/8) + σM·e^(−h/1.2) + σO·tent(h)`（`AtmosphereShaders.h:61-75`）。
* **MultiScattering**：对每个 `(r, μ)` texel，用 64 个 Fibonacci 方向各做一次"无相位"的单次散射积分，得到二阶能量 `L₂`；再用 `f_ms = luma(L₂)/luma(L₁)` 把无穷阶几何级数收成 `Ψ = L₂/(1−f_ms)`（`AtmosphereShaders.h:167-188`）。**这一项缺了，地平线会有一道黑边**——这正是多数自制天空看起来"假"的第一个原因。
* **SkyView**：对每个方向积 32 步，每步 `(σR·P_R + σM·P_HG)·T_sun + Ψ·σs`（`AtmosphereShaders.h:240-275`）。太阳圆盘**故意不画**（1 个 texel 的圆盘在 192×108 上会闪烁成萤火虫），留给宿主的 sprite。

### 2.3 体积雾与级联阴影

* **Froxel**：`80×45×64` 的 `Texture3D`，深度切片按 `z(s) = Near·(Far/Near)^(s/Slices)` 指数分布（`AtmosphereMath.h:192`）。Scatter pass 每 voxel 存 `(σs·L, σt)`，Integrate pass 每条视线列扫 64 层做前向 Beer-Lambert：
  `L += T·(1−e^(−σt·dz))·σs·L/σt`，`T *= e^(−σt·dz)`（`AtmosphereShaders.h:377-383`）。
  把 `σs·L` 与 `σt` 分开存，是让第二个 pass 变成解析扫描而不是再猜一次光照。
* **解析高度雾**：密度 `ρ₀·e^(−k(y−y_ref))` 沿线段有闭式解 `τ = ρ₀·d·(1−e^(−kΔy))/(kΔy)`。代码里分三段：`|kΔy|<1e−4` 用 `1−x/2+x²/6`、`<1e−2` 用四项级数、否则闭式（`AtmosphereMath.h:123-150`）。**这不是洁癖**：玩家平视时 `Δy≡0`，没有 Taylor 分支就是 0/0，整屏 NaN。
* **CSM**：`Split_i = λ·Near·(Max/Near)^(i/N) + (1−λ)·线性`，λ=0.72（`AtmosphereMath.h:330-341`）。关键在 **texel snapping**：把光空间中心量化到整 texel（`floor(c/texel + 0.5)·texel`），使亚像素相机移动时矩阵**逐位不变**——这是"阴影不游泳"和"阴影游泳"的分界线（`AtmosphereMath.h:378-402`）。

### 2.4 默认参数

| 项 | 值 | 位置 |
|---|---|---|
| Rg / Rt | 6360 / 6460 km | `IAtmosphere.h:57,60` |
| Rayleigh 散射 | (5.802, 13.558, 33.1)e−3 /km | :111 |
| Mie 散射 / 消光 / g | 3.996e−3 / 4.40e−3 / 0.8 | :116-120 |
| 臭氧吸收 / 中心 / 半宽 | (0.650, 1.881, 0.085)e−3 / 25 km / 15 km | :128,69,72 |
| 太阳照度 | (18.0, 15.5, 12.5) | :133 |
| Froxel | 80×45×64，0.5–2000 m | :195-203 |
| CSM | 4 级 / 1024² / λ=0.72 / 400 m / fade 0.1 | :216-224 |

### 2.5 值得学的技巧
`HG` 的分母与 `g` 都夹了边界（`g∈[±0.999]`），所有 `sqrt/exp` 的入参先 `max(…,0)`；LUT 的 `u` 用 `√(h/100)`、`v` 用 `0.5+0.5·sign(μ)√|μ|` —— 两个平方根映射把采样密度堆在地平线和低空，这是 256×64 这种小尺寸还能用的前提。

---

## 3. VolumetricCloud

文件：[IVolumetricCloud.h](../Plugins/GameEngine/WorldFX/VolumetricCloud/Public/VolumetricCloud/IVolumetricCloud.h)、[VolumetricCloudMath.h](../Plugins/GameEngine/WorldFX/VolumetricCloud/Private/VolumetricCloudMath.h)、[VolumetricCloudShaders.h](../Plugins/GameEngine/WorldFX/VolumetricCloud/Private/VolumetricCloudShaders.h)、[VolumetricCloudModule.cpp](../Plugins/GameEngine/WorldFX/VolumetricCloud/Private/VolumetricCloudModule.cpp)。

![图 3　云：噪声烘焙 → 步进 → 摊销](images/worldfx/fig03_volumetric_cloud.png)

### 3.1 可平铺噪声：`mod(cell, period)` 放在哈希之前

3D 噪声要平铺，常见的错法是"平铺 UV 再采样"，接缝处导数不连续。这里的做法是**在哈希之前把整数格点包回 `[0, period)`**：`CloudWrapCell(c,p) = ((c % p) + p) % p`（`VolumetricCloudMath.h:83`）。于是 `Perlin(0) ≡ Perlin(period)`，Worley 在 `period−ε` 与 `0` 处看到同一批 cell——构造上就是环面，不需要任何边缘混合。

* **Perlin**：五次 fade `t³(6t²−15t+10)`，8 角点，12 条**不归一化**的边梯度（`Math.h:145`）。不归一化是为了避开 `inversesqrt` 与 `1/sqrt` 的位差，让 CPU 参考与 GPU 位级一致。
* **Worley**：27 邻域 F1，`Blob = 1 − clamp(F1,0,1)`（:185）。
* **Perlin-Worley 组合**（Schneider 的 dilate）：`Shape = remap(Perlin1, Fbm−1, 1, 0, 1)`，FBM 权重 `0.625/0.25/0.125`（:289-308）。R 存外形，G/B/A 存 4/8/16 cells 的三层 Worley，供运行时做侵蚀。

### 3.2 密度链（每步只有几行，但顺序是设计过的）

```
ShapeFbm = G·0.625 + B·0.25 + A·0.125
Shape    = remap(R, ShapeFbm − 1, 1, 0, 1)          ← dilate 发生在采样期
Profile  = smoothstep(0, bottom, h) · (1 − smoothstep(top, top+width, h))   ← 云型
D        = ThresholdRemap(Shape · Profile, 1 − Coverage)
ErosionMod = mix(E, 1 − E, clamp(h·4,0,1))          ← 底部反向侵蚀
D        = ThresholdRemap(D, ErosionMod · DetailErosionStrength)
return D · DensityScale · (1 + Weather.g·1.6)
```

（`VolumetricCloudShaders.h:297-336`，CPU 镜像 `Math.h:654-686`。）

`ThresholdRemap(v,t) = saturate((v − saturate(t)) / max(1 − saturate(t), 1e−4))`（`IVolumetricCloud.h:424`）——这是"用覆盖率当阈值"的标准写法，比 `v > 1−C` 多了柔软的边缘。

**云型**只改三个数：`stratus (0.06, 0.85, 0.15)`、`cumulus (0.10, 0.40, 0.60)`、`tower (0.04, 0.88, 0.12)`（`IVolumetricCloud.h:521-563`）。同一个 shape 噪声乘不同包络就是三种云——这是整个模块最"便宜"的设计。

### 3.3 光照：Beer-Powder + 三阶多次散射

* **Schneider 的 Beer-Powder**：`2e^(−d)(1−e^(−2d))`，峰值 `4/(3√3) = 0.7698` 在 `d = ln3/2 ≈ 0.549`（`Shaders.h:549`）。它把"稀薄处透光被低估、浓厚处粉末感增强"这两件事一次做完，让云的边缘亮起来。
* **Wrenninge 三阶 MS**：`Σ_{n=0}^{2} A^n·e^(−d·B^n)·DualLobeHG(cos, G0·C^n, G1·C^n)`，`A=B=C=0.5`（`Shaders.h:1135-1157`）。n=0 就是单次散射，各项为正 → 恒 ≥ 单散射，实现里不需要额外 max。
* **双叶 HG**：`W·HG(g=0.8) + (1−W)·HG(g=−0.3)`，`W=0.65`（`Shaders.h:1118`）。前叶给银边，后叶给包裹感。

### 3.4 1/16 摊销 + 历史重投影

```
每帧: bMarch = (Reproject.Mode > 0.5) || (BayerRank(pixel) == Frame % 16)
      步进者：T0..T1 自适应步长（空样本 ×1.6，最多 6 倍；命中回落到 base），T<0.01 提前退出
      其余：World = Cam + ViewRay·4000；PrevUv = PrevViewProj·World → 半 texel clamp
            取历史 3×3 邻域 min/max，把历史夹回邻域（strength 可调）
合成: oColor = vec4(1 − e^(−L·Exposure), clamp(a,0,1))，PremultipliedAlpha
```

（`Shaders.h:569-604`、`Shaders.h:633-639`。）

**注意三点**（都是读代码才看得出、注释没骗人但容易误解）：
1. **没有半分辨率缓冲**。history 与 composite 都在全分辨率，`1/16` 是"每帧只步 1/16 的像素"，不是降采样。
2. **没有显式时间混合权重**。未步进像素直接复制 clamp 后的历史，不存在 `mix(current, history, α)`。所以"拖影"只由 clamp 强度一个旋钮控制。
3. **重投影用的是固定 4 km 深度代理**（`Shaders.h:571`），不是真实深度。云很远，这个近似省掉了深度重建，但云与地形交叠处会有轻微错位。

### 3.5 云阴影

`256² R8_UNorm`，地面点 `(center.x + (uv.x−0.5)·WorldSize, 0, …)` 沿太阳方向走 `ShadowStepCount=20` 步，累加密度得光学深度，`Transmittance = e^(−Depth)`（`Shaders.h:400-423`）。`WorldSize=9000 m`。这张表是给地形/水/草用的——**但本插件不认识它们**，只提供句柄。

---

## 4. Terrain

文件：[ITerrain.h](../Plugins/GameEngine/WorldFX/Terrain/Public/Terrain/ITerrain.h)、[TerrainCdlod.h](../Plugins/GameEngine/WorldFX/Terrain/Private/TerrainCdlod.h)、[TerrainShaders.h](../Plugins/GameEngine/WorldFX/Terrain/Private/TerrainShaders.h)、[TerrainModule.cpp](../Plugins/GameEngine/WorldFX/Terrain/Private/TerrainModule.cpp)。

![图 4　CDLOD 与顶点 morph](images/worldfx/fig04_terrain_cdlod.png)

### 4.1 节点选择的三个判据

DFS 遍历显式栈（`std::vector<FCdlodStackEntry>`），每个节点按顺序过三关（`TerrainCdlod.h:655-714`）：

1. **世界矩形裁剪**：根 patch 是 `RootSize = max(Wx,Wz)` 的正方形，比非正方形世界大，先切掉"幽灵补丁"。
2. **视锥 AABB**：6 个平面 × 正顶点（`Px = n.x ≥ 0 ? MaxX : MinX`），只有**确定完全在外**才剔除——保守，不会闪。
3. **距离 vs SplitRadius**：`d(相机, 节点XZ矩形) < SplitRadius(L)` 就分裂成 4 个象限。**纯水平距离，忽略相机高度。**

`SplitRadius(L) = MorphEnd(L+1) = RootSize·LodSplitRatio·2^(−(L+1))`。默认 `RootSize=2048`、6 级、`LodSplitRatio=2.0` → `SplitRadius = [2048, 1024, 512, 256, 128, 64]` m，最细节点 64 m、cell 4 m。

**没有屏幕空间误差估计**。注释的说法是"在 60° FOV 下近似恒定像素误差"——这是 CDLOD 的经典取舍：用距离阈值换掉误差估计，一致性由 morph 窗口保证，而不是靠误差度量。

### 4.2 顶点 morph：缝为什么消失了

```hlsl
Grid    = aLocalXZ * PatchGridSize;          // 格点空间 0..16
Snapped = floor(Grid*0.5 + 0.5) * 2;         // 最近的偶数格点（父级格点）
Factor  = clamp((d − MorphStart)/(MorphEnd − MorphStart), 0, 1);
Morphed = mix(Grid, Snapped, Factor) / PatchGridSize;
```

（`TerrainShaders.h:74-78`，CPU 等价 `TerrainCdlod.h:728-752`。）

关键在 `Factor` **只依赖未变形的世界 XZ 距离**——它是顶点格点位置的纯函数，所以共享边两侧算出同一个 `t`；`t=1` 时边上的顶点成对重合到偶数格点，折线恰好经过父级顶点序列，两侧同位置、同高度（高度用双线性重采样，不是插值顶点属性）。代价是 `t=1` 处出现零面积三角形。

### 4.3 八层 Height-Lerp

```
B_i = S_i + bias_i·contrast_i          S_i 来自两张 RGBA8 splat，手写 texelFetch 双线性
M   = max_i B_i
E_i = max(B_i − (M − BlendDepth), 0)   ← 只有接近胜者的层才留下
W_i = E_i / ΣE_i
```

（`TerrainCdlod.h:554-618`，GLSL `ITerrain.h:982-1032`。）

这不是 alpha 混合：胜者被严格保留 `BlendDepth`（默认 0.15）的带宽，所以草/土/岩的边界是"硬边 + 窄过渡"，而不是糊成一团。`ΣE ≈ 0` 的退化分支把 raw splat 最大的那层置 1。

### 4.4 陡坡 triplanar

`b = clamp((1 − N.y − θ)/(1 − θ), 0, 1)`（θ=0.35），`T = |N|^4 / Σ|N|^4`，细节 `D(u,v) = 0.86 + 0.09sin(0.83u+1.27v) + 0.05sin(2.41u−1.73v+1.7)`，最终 `D = mix(D(x,z), T.y·D(x,z)+T.x·D(z,y)+T.z·D(x,y), clamp(b·strength,0,1))`（`TerrainShaders.h:1050-1065`）。正面看是贴图，侧面看是岩石。

### 4.5 两条渲染路径
* **DirectDraw**：`uHeightmap + Splat0 + Splat1`，每 patch `64 B push constant` + 一次 `DrawIndexed`（共享一份 289 顶点 / 1536 索引网格）。
* **RvtAtlas**：读页表 `usampler2D`（`PhysTileX = e & 0xFFF`、`PhysTileY = (e>>12) & 0xFFF`、`ResidentMip = (e>>24) & 0x7F`、`bValid = e>>31`）+ 物理图集，一次采样出 `rgb + roughness`。烘焙走 `IVirtualTextureBakeProvider`，`128²` 页 + 4 px 边界（`TerrainShaders.h:258-299`）。

---

## 5. Water

文件：[IWater.h](../Plugins/GameEngine/WorldFX/Water/Public/Water/IWater.h)、[WaterMath.h](../Plugins/GameEngine/WorldFX/Water/Private/WaterMath.h)、[WaterShaders.h](../Plugins/GameEngine/WorldFX/Water/Private/WaterShaders.h)、[WaterModule.cpp](../Plugins/GameEngine/WorldFX/Water/Private/WaterModule.cpp)。

![图 5　Gerstner 波堆与 7 步光学](images/worldfx/fig05_water.png)

### 5.1 Gerstner：`ΣSteepness` 就是雅可比预算

单列 Gerstner（`A = S/k`，`f = k·d·x − ωt`）：

```
D  += (A·dx·cos f,  A·sin f,  A·dz·cos f)
T  += (−S·dx·dx·sin f,  S·dx·cos f,  −S·dx·dz·sin f)
B  += (−S·dx·dz·sin f,  S·dz·cos f,  −S·dz·dz·sin f)
J   = T.x·B.z − B.x·T.z            （= det of the horizontal Jacobian）
n   = normalize(B × T)
```

（`IWater.h:485-540`，GLSL `IWater.h:990-1029`。）

因为 `A·k == S`，水平导数的每一项系数恰好就是陡度本身——所以 `ΣS < 1` 直接就是"水平映射雅可比不为零"的充分条件。这正是 `WaterClampWaves` 敢按**比例缩放**（而不是丢列）的理由：形状不变，预算回界内（`IWater.h:404-446`）。默认 8 列共 `ΣS = 0.83`，不触发夹取。

`ω = √(g·k)·Speed`（深水色散），所以长波快、短波慢，天然不会同步。

### 5.2 七步光学（顺序即物理顺序）

| 步 | 在算什么 | 关键点 |
|---|---|---|
| 1 | Reverse-Z 反投影 | `world = InvViewProj·(uv*2−1, depth, 1)`，`depth=0` 即天空 → 不需要 near/far |
| 2 | 法线 | Gerstner 基法线 + Vlachos 双相位 flowmap 细节，`mix(base, detail, strength·0.5)` |
| 3 | 折射 | 偏移按水深缩放；**深度门控**：偏移后若重建出的世界点高于水面，说明撞到前景物体 → 退回原 uv（消鬼影） |
| 4 | 焦散 | 双层反向 Voronoi，`1 − smoothstep(0, 0.55, F2−F1)`，先乘到**海底色**上 |
| 5 | 吸收 | `T = e^(−A·d)`，`色 = 底·T + 散射·(1−T)`，逐通道 |
| 6 | 泡沫 | `max(水深源, 岸线 SDF 源) × 噪声`，再补 `smoothstep(0.95,0.55,J)` 的波峰聚集 |
| 7 | 反射 | Schlick `F0=0.02` + 天空 cube + GGX 太阳闪 |

（`WaterShaders.h:136-213`。）

**Vlachos 双相位**（`IWater.h:546-568`）：`blend = |2·phase0 − 1|`，`w0 = 1−blend`、`w1 = blend`。三角波的全部意义在于——正在 wrap 的那一层，权重刚好降到 0，所以流动细节永远不会"跳回起点"。

**焦散取 F2−F1 而不是 F1**：光聚集在单元格**边界**（细亮网线）而不是中心（一团亮斑）。两层反向、不同尺度叠加，才有"时而汇聚、时而抵消"的干涉感（`IWater.h:694-704`）。

### 5.3 一个 Draw，零缓冲
顶点网格由 `gl_VertexIndex` 解码：`Quad = idx/6`、`Corner = idx%6`，相机跟随（`BaseXZ = cam.xz + (local−0.5)·size`），所以"无限海面"不需要每帧上传，也不需要顶点/索引缓冲。4 个片元变体 `Variant = (bShoreSdf?1:0) | (bSkyCube?2:0)` 是因为**未绑定的 sampler 是校验错误，而"没有这个声明"是合法管线**（`WaterShaders.h:9-14`）。

---

## 6. Foliage

文件：[IFoliage.h](../Plugins/GameEngine/WorldFX/Foliage/Public/Foliage/IFoliage.h)、[FoliageMath.h](../Plugins/GameEngine/WorldFX/Foliage/Private/FoliageMath.h)、[FoliageShaders.h](../Plugins/GameEngine/WorldFX/Foliage/Private/FoliageShaders.h)、[FoliageModule.cpp](../Plugins/GameEngine/WorldFX/Foliage/Private/FoliageModule.cpp)。

![图 6　GPU 草海生成与风场](images/worldfx/fig06_foliage.png)

### 6.1 预算是"前置"的
`PlanLayers` 把 3 层环形（0–15 m @0.25 / 15–45 @0.75 / 45–110 @2.0）展开成以相机 XZ 为中心的正方形网格：`Cells = clamp(ceil(2·OuterRadius/Spacing), 1, 1024)`。若 `Σ(CountX·CountZ) > MaxVisibleBlades`，先整体缩格距（`√(Cap/Total)·0.995`），再从最大层逐格减 1（`FoliageMath.h:115-202`）。

**意义**：dispatch 的格点数永远 ≤ 缓冲容量，所以 compute 里的 `atomicAdd` 不需要第二道闸——这是一个"在 CPU 上花 1 ms，省掉 GPU 上一次分支"的典型取舍。

### 6.2 六道筛选（顺序 = 拒绝码顺序）
环带 → 陡坡（`1−N.y > 0.42`）→ 湖床（`h < 水位+0.05`）→ 密度（`hash.x > mask·ρ`）→ 距离淡出（`hash.y > Fade`）→ 六平面球测试（`dot(n,p)+d < −R`）。越靠前越便宜，这是所有 GPU 散布草地的标准排法。

### 6.3 `bend·h²`
```
gust = 0.5 + 0.5·sin(dot(d,xz)·GustFreq − t·GustSpeed)   再乘 (0.60 + 0.40·oct)
sway = 0.5 + 0.5·sin(dot(p,xz)·SwayFreq + t·SwaySpeed)
A    = GustAmp·gust + SwayAmp·sway
bend = (d.x·A + p.x·Lateral, −A·Droop, d.y·A + p.y·Lateral) · h²
```
（`IFoliage.h:702-734`。）`h²` 是**最后一步**乘子：`h=0` 精确为 0（根不动），`h=0.5` 恰好是 `h=1` 的 1/4。这比 `smoothstep` 便宜，也比线性更像植物。

### 6.4 交互弯曲场：128²、弹性、整像素
每 texel 存一个 `(x,z)` 弯曲向量（`R16G16_SFloat`）。每帧：`Bend *= exp(−dt·RecoverySpeed)`（`dy/dt = −k·y` 的离散解，k=3.5）→ 对每个 interactor 加径向推挤 `(1 − T²(3−2T))·Strength` → 按 `MaxBend` 保向钳制长度 → 整像素重投影（`Source = Texel + int(scroll)`，越界读 0）。

"整像素"很重要：中心吸附到 `floor(C/Texel − Res/2)`，所以只有跨过一个 texel 才滚动，脚印不会蠕动。

### 6.5 两个"假"把草钉在地上
* **接缝配色**：`vRootColor = mix(Ground, RootTint, 1 − GroundBlend)`（默认 0.55）——草根用地面色，草就不会"浮"在土上。
* **逆光透射**：`Back = pow(clamp(dot(−V,Sun),0,1), 4)`，`Lit += Translucency·Back·Strength·(0.35+0.65·Tip)`——叶尖更透，逆光时整片草会发光。

---

## 7. PostProcess

文件：[IPostProcess.h](../Plugins/GameEngine/WorldFX/PostProcess/Public/PostProcess/IPostProcess.h)、[PostProcessMath.h](../Plugins/GameEngine/WorldFX/PostProcess/Private/PostProcessMath.h)、[PostProcessShaders.h](../Plugins/GameEngine/WorldFX/PostProcess/Private/PostProcessShaders.h)、[PostProcessModule.cpp](../Plugins/GameEngine/WorldFX/PostProcess/Private/PostProcessModule.cpp)。

![图 7　Bloom 金字塔、直方图曝光与 resolve](images/worldfx/fig07_postprocess.png)

### 7.1 Bloom：13-tap 降 / 9-tap 升
* **Prefilter**（半分辨）：4 次双线性采样 = 4 个 2×2 块，权重 `1/(1+luma)` 的 **Karis 平均**——这是防"萤火虫"的关键：一个 10 000 nit 的亚像素高光不会因为越过 texel 中心而闪烁。
* **Downsample**：Jimenez 13-tap，权重之和恰为 1；4 个 `±0.5` texel 的 tap 各 `0.125`（双线性 2×2 平均），12 个 `±1.0` 的 tap 折成 4 组 `0.03125`。
* **Upsample**：9-tap tent（`4,2,2,2,2,1,1,1,1)/16`），读两张写第三张——**从不在同一次 dispatch 里读写同一张图**，于是每张 Bloom 纹理都能保持自己的 layout，而不是整图 `GENERAL`。

### 7.2 曝光：全 GPU 闭环
```
LumHistogram：16×16 线程块覆盖 256 像素 → shared uint[64] 内 atomic → 只刷 64 次全局原子
ExposureAdapt：invocation 0 走 64 bin，按“像素数”划 [low%, high%]
              Target = key / 2^avgLog × compensation
              LogAdapted = mix(LogPrev, LogTarget, 1 − e^(−dt·speed))   ← 升/降不同速
              顺手把 64 个 bin 清零（下一帧直方图只做加法）
```
（`PostProcessShaders.h:134-286`。）

两个细节值得记：
1. **分位窗口按像素数、不按 bin 数**，边界 bin 只贡献窗口内的那部分像素。所以 40 像素的 10 000 nit 太阳，不会把 2 MP 的夜景均值拉高一档。
2. **自适应在 log 空间做**：曝光翻倍永远是"一档"，不管场景是 0.001 还是 1000 nit。这是"人眼适应"该有的形状。

### 7.3 三条曲线 + 一次 resolve
`PostProcessResolve` 的顺序：曝光 → 加 Bloom → 白平衡 → 色调曲线 → LGG → 饱和/对比 → 暗角 → sRGB → IGN 抖动（`IPostProcess.h:610-626`）。

![图 8　三条曲线的真实形状](images/worldfx/fig08_tonemap_curves.png)

* **AgX**：`inset 矩阵 → log2 编码（20 档）→ 6 次多项式 → outset 矩阵 → 高光肩部`。inset 把饱和色**先混进另外两个通道**，所以 50 nit 的纯红不会变成荧光黄，而是走向白——这就是 AgX 那种"高级灰"的来源。
* **ACES**：Hill 的 RRT+ODT 分段有理拟合 `(v(v+0.0246)−9.05e−5)/(v(0.9837v+0.4329)+0.2381)`。
* **肩部**共用：`Y ≤ 0.95` 原样，`Y > 0.95` 走 `1 − 0.0025/(Y−0.95+0.05)`。这条式子保证 `f(0.95)=0.95`、`f'=1`、`f(∞)→1`，且严格单调——**硬 clamp 会在这里断掉单调性和 `[0,1)` 的界**。
* **FXAA 3.11 Quality**：`luma` 由上一步写进 alpha 通道，所以它只取 9 个 alpha，从不碰 RGB；边缘方向由二阶差分能量定，再沿法线双向 12 步找端点，最后加 `|局部均值−中心|` 的次像素项。

---

## 8. 横向对比：六个模块其实是同一套六种手法

| 手法 | Atmosphere | Cloud | Terrain | Water | Foliage | PostProcess |
|---|---|---|---|---|---|---|
| **CPU 镜像 / 可判分** | `ComputeTransmittance` 等 5 个 | `EvaluateDensityCpu` | `EvaluateTerrainSurfaceCpu` | `EvaluateGerstnerCpu` | `FoliageEvaluateBladePlacementCpu` | `EvaluateAgx/Aces/Reinhard` |
| **预算前置钳制** | LUT 分辨率 clamp | 步数/厚度 clamp | `CullBoundsPadding` | `ΣSteepness ≤ 0.95` | `Σcells ≤ MaxBlades` | `[1e−4, 1e4]` 曝光 |
| **空间换时间** | 3 张 LUT | 3 张噪声图 | 高度图 + splat | 无（纯解析） | 密度网格 | Bloom 金字塔 |
| **按需重算** | `bLutDirty` | 一次烘焙 | 每帧选节点 | 每帧一次 draw | 每帧一次 dispatch | 每帧固定链 |
| **时间摊销** | 无 | 1/16 + 历史 | 无 | 无 | 交互场滚动 | 无 |
| **可选降级** | 无 froxel / 无阴影 | 无 R8 storage → 全日照 | 无 RVT → 直绘 | 无 SDF/cube → 变体 | Mobile → CPU 摆放 | 手动曝光 |

**最值得复用的三个模式**：
1. **"可判分的 CPU 镜像"**——把公式写成两份、用文本拼装保证一致，是这批代码里质量最高的工程决定。它让"没有设备"的 CI 也能验证物理与颜色。
2. **"texel/格点级吸附"**——阴影 snapping（Atmosphere）、交互场整像素滚动（Foliage）解决的是同一个问题：不要让亚像素抖动变成可见的蠕动。
3. **"把不变量做成预算"**——`ΣSteepness < 1` 之于 Gerstner、`Σcells ≤ capacity` 之于草，都是把"运行时判断"提前成"构造时保证"。

---

## 9. 已知不一致 / 阅读陷阱

这些是我对照源码核实过的，**不是 bug 结论**，但读代码时会被注释误导：

| 模块 | 现象 | 位置 |
|---|---|---|
| Atmosphere | `MultiScattering.x` 注释写 `1/(1−f_ms)`，实际填的是方向数 64，且 GLSL 只读 `.y/.z`（`.x` 是死参数） | `AtmosphereModule.cpp:981-983` |
| Atmosphere | `Geometry.w` 注释是地面反照率，实际硬编码 `0.2`，`Params.GroundAlbedo` 被 `(void)` 丢弃 | `AtmosphereModule.cpp:977-984` |
| Atmosphere | Froxel scatter 调 `AtmosphereCsmShadow(atlas, World, SunDirection, ZCenter)`，把**太阳方向当法线**传入 → 法线偏移退化成"沿太阳 1 texel" | `AtmosphereShaders.h:329` |
| VolumetricCloud | `FCloudConfig::Absorption` 上传为 `uScatterParams.w` 但 GLSL 从不读（注释明确"再乘吸收会双重计费"）→ 死参数 | `VolumetricCloudShaders.h:339-341` |
| VolumetricCloud | 重投影用固定 4 km 深度代理，不是真实深度 | `VolumetricCloudShaders.h:571` |
| Terrain | `FTerrainDrawDesc::bCullBackFaces` 在录制代码里**从未被读取**，PSO 恒双面 | `TerrainModule.cpp:659` |
| Terrain | 高度生成器格点用 `I/(Resolution−1)`，采样约定隐含 `WorldSize/Res` → 约 4‰ 的整体尺度偏差（257 分辨率下） | `TerrainCdlod.h:150-205` |
| Terrain | 没有"按节点的索引裁剪"：经典 CDLOD 里的 8 种 (index,vertex) 组合在本实现中不存在，顶点/索引缓冲全局共享一份，裁剪只有世界矩形 / 视锥 AABB / 高度范围三项 | `TerrainModule.cpp:476-504` |
| Foliage | GLSL 注释称帧块 1392 B，`static_assert` 与实际布局都是 1408 B | `IFoliage.h:450` vs `:1419` |
| Foliage | `Droop` 复用 `uTintTip.w` 通道，读代码时容易误认为颜色参数 | `IFoliage.h:1558` |

---

## 10. 文件索引

| 模块 | 公共契约 | CPU 参考 | GLSL | 录制/资源 |
|---|---|---|---|---|
| Atmosphere | `IAtmosphere.h` (1035) | `AtmosphereMath.h` (431) | `AtmosphereShaders.h` (487) | `AtmosphereModule.cpp` (1811) |
| PostProcess | `IPostProcess.h` (755) | `PostProcessMath.h` (344) | `PostProcessShaders.h` (436) | `PostProcessModule.cpp` (1223) |
| Terrain | `ITerrain.h` (1110) | `TerrainCdlod.h` (754) | `TerrainShaders.h` (303) | `TerrainModule.cpp` (1101) |
| Water | `IWater.h` (1194) | `WaterMath.h` (146) | `WaterShaders.h` (217) | `WaterModule.cpp` (469) |
| Foliage | `IFoliage.h` (1608) | `FoliageMath.h` (356) | `FoliageShaders.h` (405) | `FoliageModule.cpp` (1206) |
| VolumetricCloud | `IVolumetricCloud.h` (1214) | `VolumetricCloudMath.h` (723) | `VolumetricCloudShaders.h` (643) | `VolumetricCloudModule.cpp` (1126) |

> 图源脚本：`Saved/WorldFX_FigSrc/fig0*.py`（matplotlib，可重跑）。图片输出：`docs/images/worldfx/`。
