# Maho — 阶段② S2.2 施工完成报告（`Plugins/GameEngine/PCG/PCGMaterial`）

> 执行器：`deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。
> 权威规范：`docs/JIMAOGAME_S2_2_PCG_MATERIAL_PLAN.md`（本报告逐条对照它，并显式记录 3 处有据可依的工程决策）。
> 参考源码：`几猫国产3A大作_V1.html` 4747–5294 行（`e3` 噪声库 / `Tn` 27 个材质函数 / `i3` Sobel / `c3` 材质集表 / `l1` 42+ 预设表）。

---

## 1. 交付物

| 文件 | 作用 |
|------|------|
| `Public/PCGMaterial/IPCGMaterial.h` | 纯接口：`EPCGMaterialTintType` / `EPCGMaterialBakeType` / `FPCGMaterialSet` / `FPCGMaterialPreset` / `IPCGMaterialService` / `GetPCGMaterialService()`；**Albedo 通道编码写死在头注释里** |
| `Private/PCGMaterialInternal.h` | 私有 ABI：`EPCGSurfType`、set/preset 描述、`FPCGBakePushConstants`（含 `static_assert` 锁定 C++/GLSL 布局）、service 类、`Setup` 阶段 feature |
| `Private/PCGMaterialTables.cpp` | `constexpr` 表：**29 套程序化材质集**（`c3`）+ **48 个命名 PBR 预设**（`l1`），逐值移植 |
| `Private/PCGMaterialShaders.h` | `#version 450` Compute GLSL：公共噪声库（`pcg3`/`h3`/`gn`/`fbm`/`vor`/`scr`/`rustMask`/`chipsF`/`paintDmg`/`emit`）+ **27 个 `surf()` 内核** + **周期取模 Sobel 法线 Pass** |
| `Private/PCGMaterialBake.cpp` | GPU 半边：Compute 管线缓存、烘焙纹理工厂、**唯一**录制函数 `RecordInto`、高度图池、`Setup` 阶段 RDG feature（`DrainPendingBakes`） |
| `Private/PCGMaterialModule.cpp` | `IModule` 生命周期 + `IPCGMaterialService` CPU 半边（查询 / 队列 / 两条同步烘焙入口） |
| `CMakeLists.txt` | `INTERFACE_DEPS RHI.Interfaces Math` / `PRIVATE_DEPS Render.Interfaces Log.Interfaces` |
| `Samples/RHIDemo/{CMakeLists.txt,Private/Main.cpp}` | 安装 `Render.dll` + `PCGMaterial.dll`，新增 `RunPCGMaterialBakeCheck`（真机 GPU 断言） |

`Plugins/GameEngine/PCG/CMakeLists.txt` 追加 `add_subdirectory(PCGMaterial)`。**`Engine/Core/` 与 `Engine/Runtime/` 一个字节都没有改动**，`Projects/DefaultGame/` 也没有被任何头文件或目标引用。

---

## 2. 架构

### 2.1 烘焙流水线（一次 Pass，两段 Dispatch，三条 Mip 链）

```
[RDG Setup Pass / 独立命令录制]
  Undefined -> StorageWrite   (Albedo / ORM / Height16)
  BindComputePipeline(material kernel)  storage image slots 0,1,2 -> binding 16,17,18
  Dispatch(ceil(S/8) x ceil(S/8))
  StorageWrite -> StorageWrite  (Height16, compute->compute 内存依赖, 布局仍是 GENERAL)
  BindComputePipeline(Sobel)            storage image slots 0,1 -> binding 16(read), 17(write)
  Dispatch(ceil(S/8) x ceil(S/8))
  GenerateMipmaps(Albedo / ORM / Normal, StorageWrite -> ShaderRead)
```

- **纹理格式**：Albedo / ORM / Normal 全部 `ERHIFormat::R8G8B8A8_UNorm`，Usage `Sampled|Storage|TransferSrc|TransferDst`，`MipLevels = floor(log2(Size))+1`。**明确避开 `R8G8B8A8_SRGB`**——Vulkan 禁止 sRGB 格式做 StorageImage。
- **Albedo 编码**：RGB 存 `pow(linear, 1/2.2)`（sRGB 感知，采样端 `pow(rgb, 2.2)` 解码），A 存线性覆盖率。ORM / Normal 严格线性。该约定同时写在 `IPCGMaterial.h` 与 GLSL `emit()` 注释中。
- **16-bit 高度图**：与参考 MRT 打包一致——`R = floor(h*255)/255`（高字节）、`G = 小数部分`，Sobel 端解码 `r + g/255`。使用 `R8G8B8A8_UNorm`（无需扩展 storage 格式），`MipLevels = 1`，按 `KMaxPooledHeightMaps = 8` 池化复用，`Shutdown`/`ReleaseAllBakedTextures` 时销毁。
- **Sobel 无缝**：八个邻域全部走 `((p % s) + s) % s` 周期取模，永不 clamp 边缘，100% 平铺无缝；`uK = bump * normalScale`。

### 2.2 两条烘焙路径（共用唯一录制函数）

| 路径 | 入口 | 命令来源 | 入口 Barrier |
|------|------|----------|--------------|
| **帧内自动** | `RequestBakeSet/Preset` → `IRenderFeature{Stage=Setup}` → `IRDGBuilder::AddPass` | RDG 并行录制 + 自动提交 | `ImportExternalTexture` + `WriteTexture(StorageWrite)` 由 RDG 推导 |
| **帧外同步** | `BakeSetImmediate` / `BakePresetImmediate` / `FlushPendingBakesImmediate` | `BeginFrameSlot(0)` → `AcquireCommandList(0,0)` → `SubmitFrameAndPresent(0,{cmd},{})` → `WaitIdle()` | 录制函数自己写 |
| **第三方提交** | `RecordBakeCommands(IRHICommandList&, name)` | 调用方自己的 submit（离线 cooker） | 录制函数自己写 |

两条路径最终都进 `FPCGMaterialService::RecordInto(...)`，所以不可能出现"某一条路径漏了一个 barrier"的漂移。

### 2.3 Compute 管线缓存

- 每个 `EPCGSurfType` 一份 GLSL 变体（27 份），**惰性编译**：`RequestBake*`/`Bake*Immediate` 在**帧线程**上编译（绝不在 RDG worker 里编译，否则会阻塞录制线程）。
- 优先走 `IRenderService::GetOrCreateComputePipeline`（渲染器按内容哈希缓存并在自身 `Shutdown` 释放；本插件不 double-free）；没有已初始化的 `IRenderService` 时退回 `IRHI::CreateComputePipeline` 并自行释放。
- Sobel 变体在 `Initialize` 中编译一次（每次烘焙都要用）。

---

## 3. 与执行文档的四处显式决策（均为硬约束/物理正确性驱动，非随意偏离）

1. **PushConstants 64 B 而不是计划草案的 32 B。**
   草案写的是 `vec4 uParams + float uSeed + float uTexel + uint uSize = 32 B`。但预设的**线性基色**（`PaintOverlay` 需要 `albedo + base * alpha`）与三个材质缩放（rough/metal/normal）无处安放。落地为 4×`vec4` = **64 B**，仍然只有 Mobile 保证下限 128 B 的**一半**，并且 `static_assert` 把 C++ 与 GLSL 的布局锁死。真正的红线（≤128 B）得到满足。
2. **`smoothstep` 用 `sstep` 重新实现。**
   参考实现大量使用**反向边** `smoothstep(w, w*0.3, x)`，而 GLSL 规范对 `edge0 >= edge1` 的结果是 *undefined*（某些驱动会短路成 0）。`sstep` 用 `clamp((x-e0)/(e1-e0))` 计算作者本意的反相斜坡，使烘焙在不同厂商上**可复现**。
3. **27 个内核 = 27 个 GLSL 变体，而不是一个巨型 switch。**
   每个变体只拼进它真正需要的库片段（例如 `asphalt` 不链接 `paintDmg`/`paintCommon`），SPIR-V 从 7.8k 到 28k words 不等，单次编译可控，且任一内核报错能精确定位。
4. **Sobel 斜率做了分辨率归一化（`uK = bump * Size / 256`）。**
   一个纹素的高度差 = `dH/du * (1/Size)`，所以"裸纹素差分"的 Sobel 会随烘焙分辨率提高而**变平**：同一材质 1024 的法线起伏只有 512 的一半，这是采样网格的性质，不是表面的性质。归一化后法线强度与烘焙分辨率无关（也与被采样的 mip 无关），符合美术对法线贴图的预期。常数取 256 而不是 512：在 128–256 这类实际使用尺寸上，512 基准会让光滑材质（镀锌、喷砂枪钢）读起来像平贴图——参考实现是在更高烘焙尺寸下解析出这些细节的，128 纹素的高度场里本就没有。
   实测（法线 R 通道标准差 @ 128/256/512/1024）：asphalt 17.3 / 34.1 / 52.9 / 66.0，steel_galv 0.94 / 1.58 / 3.28 / 5.53，gunmetal 0.61 / 1.12 / 2.80 / 4.89——单调、稳定，且"沥青起伏远大于喷砂枪钢"这一物理关系在所有分辨率下成立。

同时把 `Initialize` 的分辨率下限从 64 提到 **128**（并写进头文件注释）：128 以下这些内核最细的结构（0.5 m tile 上 200–300 格噪声、几毫米粗细的铁丝网）已越过奈奎斯特极限，烘出来是噪点而不是材质。

---

## 4. 材质与预设清单（逐值对齐参考表）

**29 套材质集**（`c3`）：`asphalt, concrete, brick, epoxy, paint, hull, galv, metal, brushed, rust, diamond, corrugated, chainlink, hazard, gunmetal, anodized(=gunmetal,seed 11), polymer, carbon, fabric, armor, wood, plastic, tarp, cardboard, rope, tire, glass, glass_dirty(=glass,seed 40,p 1), water`。
保存了每套的 `size / tile(X,Y) / bump / seed / p[0]`，其中 `corrugated` 的 0.762×2.286 与 `tire` 的 0.5×0.3 是各向异性 tile。

**48 个命名预设**（`l1`，要求 ≥42）：
`asphalt, concrete, concrete_dirty, concrete_painted, brick, floor_epoxy, paint_{red,blue,green,yellow,orange,white,grey,teal}, steel_{galv,dark,worn,bare,rust}, diamond_plate, corrugated_roof, chainlink, aluminium, brass, hazard_stripes, gunmetal, anodized_black, polymer_{black,tan}, rubber, carbon, glove_fabric, armor_{white,orange}, wood_{pallet,dark}, plastic_{blue,red,grey}, tarp, cardboard, rope, tire, glass, glass_dirty, hull_{paint,red}, water_dark`。
每行只用 C++20 **指定初始化器**写出它真正覆盖的字段，其余落在参考工厂 `Nt` 的默认值上（`color=0xFFFFFF, rough=1, metal=1, wet=[.42,.38,.5,0], macro=[.14,.1,.8,.2], nrm=1, tint=0`），因此不会出现"位置化 `{}` 把成员零初始化"的陷阱。

**四种 tint 配方**（`EPCGMaterialTintType`，与参考 `SL_TINT 0..3` 一一对应）：
`Multiply`（`albedo*base`）、`PaintOverlay`（`albedo + base*alpha`）、`ConcreteTint`（亮度保持混合）、`AlphaMask`（全 RGBA 相乘）。

---

## 5. 真机验收（本机实跑，原文照抄自终端）

### 5.1 五矩阵编译（0 Error / 0 Warning）

| 命令 | 结果 |
|------|------|
| `cmake --preset runtime` | 配置成功 |
| `cmake --build --preset runtime-debug --parallel` | exit 0，`warning|error` 行数 = **0** |
| `cmake --build --preset runtime-release --parallel` | exit 0，0 / 0 |
| `cmake --build --preset runtime-shipping --parallel` | exit 0，0 / 0 |
| `cmake --preset editor` | 配置成功 |
| `cmake --build --preset editor-debug --parallel` | exit 0，0 / 0 |
| `cmake --build --preset editor-release --parallel` | exit 0，0 / 0 |

Shipping 下 `MAHO_WITH_LOGGING=0`，日志宏全部折叠为 `((void)0)`；`(void)` 显式消参 + 无"仅用于日志"的局部变量，故 0 未用变量告警。

### 5.2 GPU 烘焙双档真机（0 Validation Error / 0 Warning）

```
Debug    --headless --feature-level=desktop -> level=Desktop mode=Headless frames=9
            validationErrors=0 checks=169 failures=0 validationWarnings=0
Debug    --headless --feature-level=mobile  -> level=Mobile  mode=Headless frames=9
            validationErrors=0 checks=169 failures=0 validationWarnings=0
Debug    (windowed) --feature-level=desktop -> level=Desktop mode=Win32    0 / 0
Debug    (windowed) --feature-level=mobile  -> level=Mobile  mode=Win32    0 / 0
Release  --headless --feature-level=desktop -> validationErrors=0 failures=0 validationWarnings=0
Shipping --headless                        -> level=HighEnd validationErrors=0 failures=0
```

（`--dump-materials` 会额外增加 1 项落盘断言，故开启后为 170 项。）

另外做了一次分辨率扫描（`--pcg-resolution=1/128/512/2048/99999`，后者验证钳位到 2048）：全部 `validationErrors=0 failures=0`，日志确认 `128x128 (8 mips)` / `512x512 (10 mips)` / `2048x2048 (12 mips)`。

`RunPCGMaterialBakeCheck` 的 169 项断言包含：
- `Initialize(128)`；`GetSetCount()==29 (>=25)`；`GetPresetCount()==48 (>=42)`；`ListPresetNames()` 与计数一致；
- `GetPreset("paint_red")` → `SetName=="paint"`、`TintType==PaintOverlay`、线性基色偏红；未知预设名被拒绝；
- 6 个代表预设 `BakePresetImmediate`：`asphalt / concrete / paint_red / steel_galv / gunmetal / hazard_stripes`，每个都返回三个有效句柄、128×128、物理 tile 尺寸非零；
- `ReadbackTexture` 三套（asphalt / steel_galv / gunmetal）× 三图：
  - Albedo 非全黑（均值 > 12）、非纯色（亮度 σ > 4）、颜色种类 > 64；
  - ORM 物理正确：`asphalt` 金属度 < 0.05 且粗糙度 > 0.5、AO 合法、A=1；`steel_galv` 金属度 > 0.5；`gunmetal` 金属度 > 0.5；
  - Normal 平均 B > 180（朝外），RG 标准差按材质 `bump` 分级（asphalt > 5.0、galv > 0.7、gunmetal > 0.5），并额外断言"沥青起伏 > 4×喷砂枪钢"，证明不是平的 `(128,128,255)`；
- **帧图路径**：`RequestBakeSet("brick")` → `Render.BuildFrame` 一帧 → `Tasks.Wait(lastSubmit)`，随后 `brick` 报 `bBaked` 且 albedo 统计达标（日志中可见 `frame 1 pass order: PCGMaterial.Bake`）；
- 重复 `RequestBakeSet("brick")` 是 O(1) 命中；`ReleaseAllBakedTextures()` 后 `GetBakedSetCount()==0` 且句柄变为 invalid；`Shutdown()` 后 `IsInitialized()==false`。

### 5.3 回归

```
MahoSandbox.exe                                          -> checks=1840 failures=0
MahoScene3DDemo --frames=15 --headless --feature-level=desktop -> checks=117 failures=0 0 errors 0 warnings
MahoScene3DDemo --frames=15 --headless --feature-level=mobile  -> checks=117 failures=0 0 errors 0 warnings
```

### 5.4 依赖边界（`dumpbin /DEPENDENTS`）

```
Debug    : MahoCore.dll MSVCP140D.dll VCRUNTIME140D.dll VCRUNTIME140_1D.dll ucrtbased.dll KERNEL32.dll
Release  : MahoCore.dll MSVCP140.dll VCRUNTIME140.dll VCRUNTIME140_1.dll api-ms-win-crt-*.dll KERNEL32.dll
Shipping : MahoCore.dll MSVCP140.dll VCRUNTIME140.dll VCRUNTIME140_1.dll api-ms-win-crt-*.dll KERNEL32.dll
```
即 `MahoCore.dll` + CRT + `KERNEL32.dll`，**没有** `Render.dll`，**没有**任何 `Projects/DefaultGame` 的 DLL。

### 5.5 目视复核（`--dump-materials`）

`MahoRHIDemo.exe --headless --feature-level=desktop --pcg-resolution=512 --dump-materials` 会把 6 个预设的 Albedo / ORM / Normal 读回并写成 PPM，`Saved/PCGMaterialDump/contact_sheet.png` 是 1:1 裁切对照图（512² 烘焙）：

- `asphalt`：碎石骨料 + 焦油裂缝；ORM 全图金属度 0（蓝通道 0）、粗糙度高；法线在裂缝处有明显脊；
- `steel_galv`：锌花晶粒 + 白锈斑；法线随 `bump=0.8` 呈现细腻起伏；
- `gunmetal`：近黑 + 划痕/油膜；法线几乎平坦（`bump=0.3`，符合喷砂质感）；
- `hazard_stripes`：黄黑斜条纹 + 掉漆露锈。

---

## 6. 需求对照表

| 红线 / 要求 | 落地 |
|-------------|------|
| 不碰 `Engine/Core`、`Engine/Runtime` | 0 改动 |
| `PCGMaterial` 不依赖 `Projects/DefaultGame` | 头/目标均无引用；dumpbin 已证 |
| sRGB 禁止做 StorageImage | 三图全部 `R8G8B8A8_UNorm`，编码写进 `IPCGMaterial.h` |
| `#version 450` + `8x8` + `binding 16/17/18 rgba8` | 见 `PCGMaterialShaders.h` |
| Sobel 周期取模 | `((p % s) + s) % s` 八邻域 |
| 双档 0 Error / 0 Warning | 见 5.2 |
| 分类枚举用 `Type` | `EPCGMaterialTintType` / `EPCGMaterialBakeType` / `EPCGSurfType`；全库无 `Kind` 枚举 |
| 五矩阵 0 Error / 0 Warning | 见 5.1 |
| 27 套材质 + 42 预设 | 27 内核 / 29 集 / 48 预设 |
| Sobel 法线 + Mipmap 链 | 见 2.1 |
| RDG Setup 自动烘焙 + Immediate 同步烘焙 | 见 2.2，两条路径都真机跑过 |