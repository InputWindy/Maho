# Maho — 阶段② S2.2 执行计划（`Plugins/GameEngine/PCG/PCGMaterial` GPU Compute 30 种 PBR 材质烘焙插件）

> **执行器**：`deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。  
> **仓库根目录**：`<repo-root>`（**严禁碰遗留未跟踪旧子目录 `Maho\`**！）。  
> **参考源码**：`几猫国产3A大作_V1.html（原型单文件）`（4747–5294 行：`e3` 公共噪声库 + `Tn` 25 个 GLSL 程序化材质函数 + `i3` Sobel 法线推导 + `c3` 材质集表 + `l1` 42 种材质预设表）。  
> **目标**：在 **`Plugins/GameEngine/PCG/PCGMaterial/`** 下实现 GPU Compute 驱动的程序化 PBR 材质烘焙插件 **`PCGMaterial.dll`**。完全复用 Maho 现有 `IRHI`（Compute + 4 个 `StorageImage` 槽 `binding 16..19` + `GenerateTextureMipmaps`）与 `IRenderService::CompileGlslStageToSpirv`，一键在 GPU 上离线/按需烘焙全部 25 套底层材质（衍生 42 种命名 PBR 预设：`asphalt`, `concrete`, `paint_*`, `steel_*`, `gunmetal`, `polymer_*`, `armor_*`, `wood_pallet`, `tarp`, `tire`, `glass`, `hull_paint` 等），生成带完整 Mipmap 的 `Albedo`（RGBA8_UNorm）+ `ORM`（AO/Roughness/Metalness, RGBA8_UNorm）+ `Normal`（切线空间法线, RGBA8_UNorm）三联 GPU 纹理！

---

## 0. 架构红线（绝不可违背）

1. **绝不修改 `Engine/Core/` 与 `Engine/Runtime/`**。
2. **严格层间隔离与零跨插件 `.lib` 导入**：
   - 位置：`Plugins/GameEngine/PCG/PCGMaterial/`，并在 `Plugins/GameEngine/PCG/CMakeLists.txt` 追加 `add_subdirectory(PCGMaterial)`。
   - 仅依赖引擎接口头：`INTERFACE_DEPS RHI.Interfaces Math`，`PRIVATE_DEPS Render.Interfaces Log.Interfaces`（**严禁**依赖 `Projects/DefaultGame/` 下任何头！）。
   - `dumpbin /DEPENDENTS PCGMaterial.dll` 仅允许 `MahoCore.dll` + CRT + `KERNEL32.dll`。
3. **Desktop 1.3 + Mobile 1.1 双档 0 Validation Error / 0 Validation Warning**：
   - 使用标准 GLSL `#version 450` Compute Shader（`local_size_x = 8, local_size_y = 8`），`StorageImage` 严格按 `IRHI.h` 约定绑定在 **`layout(set = 0, binding = 16/17/18, rgba8) uniform writeonly image2D ...`**（Sobel pass 读 `binding = 4` 的 `sampler2D` 或 `binding = 16` 的 `readonly image2D`，写 `binding = 17` 的 `writeonly image2D`）。
   - **重要 Vulkan 约束**：
     - 烘焙输出的 `Albedo` / `ORM` / `Normal` 纹理需同时具备 `ERHITextureUsage::Sampled | ERHITextureUsage::Storage | ERHITextureUsage::TransferSrc | ERHITextureUsage::TransferDst`，`MipLevels = floor(log2(Size)) + 1`（以便写入 mip 0 后调用 `GenerateTextureMipmaps` 生成完整 mip 链）。
     - Compute 写 mip 0 必须使用 `BindStorageTextureMip(slot, tex, 0)`（或 `BindStorageTexture`，其默认绑 mip 0 的单 mip view），写入完成后做 `StorageWrite -> TransferDst`（或 `ShaderRead`）+ `GenerateTextureMipmaps`！
     - 为兼顾 Mobile Vulkan 1.1 及避免不必要的同步开销，烘焙 Pass 可以在独立的单次命令录制（通过 `IRenderService` 或 `IRHI` 提供的帧外/Setup 阶段）执行：**推荐做法**：`PCGMaterial` 提供一个显式的 `BakeSet(SetName)` / `BakePreset(PresetName)` / `PrebakeAll()`，内部通过 `IRHI` 借助 `IRenderService` 的 `IRenderFeature`（`ERenderFeatureStage::Setup`）在下一帧 RDG 头部排空待烘焙队列，**或者**直接向 `IRDGBuilder::AddPass` 注册一次性按需烘焙 Pass（带自动 Barrier + `GenerateMipmaps`），**同时也提供 `FlushPendingBakesImmediate()`**（在独立测试或初始化边界使用 `BeginFrameSlot` + `AcquireCommandList` + `SubmitFrameAndPresent(Slot, Lists, {})` + `WaitIdle` 当场完成烘焙，方便 `MahoRHIDemo` / 单元测试无需跑整个渲染循环也能立即验证 GPU 烘焙像素！）。
     - **注意**：`AcquireCommandList(Slot, 0)` 只能在 `BeginFrameSlot` 之后调用，且不要与主渲染循环冲突——因此最干净稳妥的设计是：
       1. `PCGMaterial` 实现并注册一个 `ERenderFeatureStage::Setup` 的 `IRenderFeature`（当 `IRenderService` 在装且已初始化时），在 `SetupPasses` 中检查 `PendingQueue`，如果有待烘焙材质集，就在当帧 RDG 中提交 Compute 烘焙 + Sobel + Mipmap Pass（完全享受自动 Barrier 与并行录制，0 额外同步 stall！）；
       2. 提供 `RecordBakeCommands(IRHICommandList& Cmd, std::string_view SetName)` 与 `BakeSetImmediate(std::string_view SetName)`（仅供无 `Render.BuildFrame` 的独立工具/测试在已 `BeginFrameSlot` 之外或通过独立 Submit 完成——具体规则：`BakeSetImmediate` 内部调用 `RHI->BeginFrameSlot(0)` → `AcquireCommandList(0, 0)` → 录制 Compute+Sobel+GenerateMipmaps → `SubmitFrameAndPresent(0, {cmd}, {})` → `WaitIdle()`，并注明只能在帧循环之外调用）。
4. **命名红线**：全部分类用 `Type`，禁用 `Kind`。
5. **全 5 构建矩阵 0 Error / 0 Warning**（注意 Shipping 剥离日志无未用变量警告）。

---

## 1. `Plugins/GameEngine/PCG/PCGMaterial` 完整契约

### 1.1 `Public/PCGMaterial/IPCGMaterial.h`

```cpp
enum class EPCGMaterialTintType : std::uint8_t
{
    Multiply     = 0, ///< albedo *= baseColor (asphalt, concrete, brick, wood, rust, ...)
    PaintOverlay = 1, ///< albedo = bakedOverlay + baseColor * bakedAlpha (paint_*, gunmetal, armor, ...)
    ConcreteTint = 2, ///< painted concrete luminance-preserving mix
    AlphaMask    = 3, ///< full RGBA multiply (glass, chainlink alpha-cut)
};

struct FPCGMaterialSet
{
    std::string       Name;         ///< e.g. "asphalt", "concrete", "paint", "gunmetal", ...
    FRHITextureHandle Albedo{};     ///< RGBA8_UNorm (linear or sRGB-decoded in shader, baked with full mips)
    FRHITextureHandle Orm{};        ///< RGBA8_UNorm: R=AO, G=Roughness, B=Metalness
    FRHITextureHandle Normal{};     ///< RGBA8_UNorm: tangent-space normal (Sobel from 16-bit height)
    std::uint32_t     Resolution = 0;
    FVec2             TileMeters{ 1.0f, 1.0f };
    bool              bBaked = false;
};

struct FPCGMaterialPreset
{
    std::string          Name;          ///< e.g. "paint_red", "steel_galv", "asphalt", ...
    std::string          SetName;       ///< underlying procedural texture set ("paint", "galv", ...)
    EPCGMaterialTintType TintType = EPCGMaterialTintType::Multiply;
    FVec4                BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f }; // linear RGBA
    float                RoughnessScale = 1.0f;
    float                MetalnessScale = 1.0f;
    float                NormalScale    = 1.0f;
    FVec4                WetParams{ 0.42f, 0.38f, 0.50f, 0.0f }; // darken, roughMul, sideWet, beadStrength
    FVec4                MacroParams{ 0.14f, 0.10f, 0.80f, 0.20f }; // albAmp, roughAmp, freq, grimeAmp
    bool                 bTransparent   = false;
    bool                 bAlphaCut      = false;
    bool                 bDoubleSided   = false;
};
```

`IPCGMaterialService`（通过 `GetPCGMaterialService()` 获取）：
- `bool Initialize(std::uint32_t BaseResolution = 512)`（默认 512，可设 256/512/1024；准备 Compute 管线缓存与预置表；自动注册 29 套底层材质集与 42 种命名预设，精确对齐《几猫》`c3` 与 `l1`）
- `void Shutdown()`（释放所有已烘焙的 GPU 纹理与临时高度图，销毁未缓存资源）
- `bool IsInitialized() const noexcept`
- `std::size_t GetSetCount() const noexcept` / `std::size_t GetPresetCount() const noexcept`
- `bool GetPreset(std::string_view PresetName, FPCGMaterialPreset& OutPreset) const`
- `std::vector<std::string> ListPresetNames() const`
- `bool GetMaterialSet(std::string_view SetName, FPCGMaterialSet& OutSet) const`
- `bool RequestBakeSet(std::string_view SetName)` / `bool RequestBakePreset(std::string_view PresetName)`（入队，由 `Setup` 阶段 RDG 自动在 GPU 上烘焙；若已烘焙则 O(1) 返回 true）
- `bool BakeSetImmediate(std::string_view SetName, FPCGMaterialSet* OutSet = nullptr)`（在帧外同步执行 Compute + Sobel + Mipmap 并立即返回可用 GPU 句柄）
- `bool BakePresetImmediate(std::string_view PresetName, FPCGMaterialSet* OutSet = nullptr)`
- `std::size_t GetBakedSetCount() const noexcept`
- `void ReleaseAllBakedTextures()`（释放显存，可用于切换画质分辨率重烘）

### 1.2 必须完整移植的 25 个程序化材质 GLSL 内核（全部源自《几猫》4747–5290 行）

在 `Private/PCGMaterialShaders.h` 中实现公共 GLSL `#version 450` Compute 库（`pcg3`, `h3`, `gn`, `fbm`, `vor`, `scr`, `rustMask`, `chipsF`, `paintDmg`, `emit`），以及全部 25 个 `surf(vec2 uv)` 程序化材质函数：
1. `asphalt`（沥青+碎石+焦油裂缝+油渍）
2. `concrete`（模板纹+气孔+裂纹+骨料+伸缩缝）
3. `brick`（错缝红砖+灰缝+烟熏+泛碱）
4. `epoxy`（环氧地坪+轮胎擦痕+磨损通道）
5. `paint`（底漆+锈蚀+掉漆+垂直锈水垂流）
6. `hazard`（黄黑斜条纹+掉漆磨损）
7. `hull`（船体钢板焊缝+锈蚀垂流+盐霜）
8. `galv`（镀锌钢板 Voronoi 晶花+白锈）
9. `metal`（划痕金属+氧化皮+点锈）
10. `brushed`（各向异性拉丝金属）
11. `rust`（多层剥落铁锈+蚀坑）
12. `diamond`（菱形花纹钢板）
13. `corrugated`（波纹铁皮屋顶+搭接锈带+螺钉垫片）
14. `chainlink`（编织铁丝网+Alpha 镂空）
15. `gunmetal`（磷化/阳极氧化枪钢+油膜+划痕）
16. `polymer`（防滑纹聚合物+磨痕）
17. `carbon`（2×2 斜纹碳纤维）
18. `fabric`（战术手套编织布料）
19. `armor`（军用装甲漆+掉漆露底）
20. `wood`（年轮+木节+锯痕+风化灰化）
21. `plastic`（工业塑料+刮擦脏污）
22. `tarp`（防水帆布大褶皱+编织格纹）
23. `cardboard`（瓦楞纸板+水渍潮痕+折痕）
24. `rope`（多股拧麻绳）
25. `tire`（轮胎锯齿胎面+胎壁肋条）
26. `glass`（脏污玻璃+雨滴水痕，支持 `glass` 和 `glass_dirty` 参数变体）
27. `water`（基础水面扰动）

以及通用的 **Sobel 16-bit 高度 → 切线空间法线 Compute Shader**（对应《几猫》5280 行 `i3`，从 16-bit 高/低字节高度图算出精确切线空间法线写入 `Normal` 纹理，注意用 `ivec2` 周期取模 `(coord + size) % size` 实现 100% 无缝平铺！）。

> **Shader 编译注意事项**：
> - `emit` 在 Compute Shader 中直接 `imageStore(uOutAlbedo, pix, ...)`、`imageStore(uOutOrm, pix, ...)`、`imageStore(uOutHeight, pix, ...)`。
> - 注意《几猫》原版 `o0 = vec4(sqrt(clamp(c, 0, 1)), sat(a))` 是为了 WebGL2 MRT 转 sRGB 拷贝后再平方，在我们的 Compute Shader 里可直接按目标格式输出线性值（`vec4(clamp(c, 0.0, 1.0), sat(a))` 或 sRGB 编码，保持 `FPCGMaterialSet::Albedo` 为线性 `R8G8B8A8_UNorm` 或明确注明编码约定并在文档和注释写清楚，建议统一输出**sRGB 感知编码**存入 `R8G8B8A8_UNorm` 或直接输出线性存入 `R8G8B8A8_SRGB`；**强烈建议用 `R8G8B8A8_UNorm` 存 `pow(c, 1/2.2)`（或线性），因为 `R8G8B8A8_SRGB` 不允许作为 `VK_IMAGE_USAGE_STORAGE_BIT`（Vulkan 规范禁止 sRGB 格式做 StorageImage！）**。所以：`Albedo` 格式用 `R8G8B8A8_UNorm`，Compute Shader 内输出 `clamp(pow(clamp(c, 0.0, 1.0), vec3(1.0 / 2.2)), 0.0, 1.0)`（或直接线性并明确标注，**推荐直接输出线性 `clamp(c, 0.0, 1.0)` 还是 sRGB？为了避免暗部 8-bit 量化色带，推荐存 sRGB `pow(c, 1/2.2)`，采样端统一做 `pow(rgb, 2.2)` 或与现有管线一致；同时在 `IPCGMaterial.h` 注释明确写出 Albedo 通道空间！**）。
> - `ORM` 与 `Normal` 必须是线性 `R8G8B8A8_UNorm`。
> - 所有 Shader 中 `PushConstants` 传递 `vec4 uParams`, `float uSeed`, `float uTexel`, `uint uSize`（仅 32 字节，远低于 128B Mobile 下限）。
> - 临时 `Height16` 纹理按分辨率池化复用（在 `Shutdown` 或 `ReleaseAllBakedTextures` 销毁），不长期占显存！

---

## 2. 端到端真机 GPU 验收增量（`Samples/RHIDemo/Private/Main.cpp`）

在 `MahoRHIDemo` 中新增 `RunPCGMaterialBakeCheck`（在 Desktop 1.3 与 Mobile 1.1 双档、Headless 与 Windowed 均跑通）：
1. 安装 `Render.dll` 与 `PCGMaterial.dll`（或通过已装插件解析 `GetPCGMaterialService()`）；
2. 调用 `Initialize(128)`，断言 `GetPresetCount() >= 42`、`GetSetCount() >= 25`；
3. 真机调用 `BakePresetImmediate` 烘焙至少 **6 种代表性材质**（`asphalt`, `concrete`, `paint_red`, `steel_galv`, `gunmetal`, `hazard_stripes`），对其中至少 3 种调用 `IRHI::ReadbackTexture` 读回 `Albedo`、`ORM`、`Normal` 像素并做硬数学断言：
   - Albedo 不是全黑、不是纯色（颜色种类 / 方差 > 阈值）；
   - ORM 的 R(AO)/G(Roughness)/B(Metalness) 符合材质物理特征（如 `steel_galv` 平均 Metalness > 0.5，`asphalt` 平均 Metalness < 0.05 且 Roughness > 0.5）；
   - Normal 的平均 B 通道（Z 分量）> 180（朝外法线），且 RG 存在非均匀法线扰动（证明 Sobel 确实从高度图算出了凹凸，不是平的 `(128, 128, 255)`）；
   - 释放后再 `Shutdown()`，全程 **0 Validation Error / 0 Validation Warning**！

---

## 3. 本机验收命令（执行器必须亲跑全部）

```powershell
cd <repo-root>

# 1. 全 5 矩阵配置与编译（必须 0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug --parallel
cmake --build --preset runtime-release --parallel
cmake --build --preset runtime-shipping --parallel
cmake --preset editor
cmake --build --preset editor-debug --parallel
cmake --build --preset editor-release --parallel

# 2. 真机 GPU 烘焙双档验证（Desktop 1.3 + Mobile 1.1，0 Validation Error / 0 Warning）
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --headless --feature-level=desktop
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --headless --feature-level=mobile
.\build\runtime\bin\Release\MahoRHIDemo.exe --frames=10 --headless --feature-level=desktop
.\build\runtime\bin\Shipping\MahoRHIDemo.exe --frames=10 --headless

# 3. 回归验证
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=15 --headless --feature-level=desktop
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=15 --headless --feature-level=mobile
```
