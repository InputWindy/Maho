# Maho — 阶段② S2.3 执行计划（`Plugins/GameEngine/PCG/PCGTex2D` + `Plugins/GameEngine/PCG/PCGAudio` 程序化 2D 纹理与音频合成插件）

> **执行器**：`deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。  
> **仓库根目录**：`<repo-root>`（**严禁碰遗留未跟踪旧子目录 `Maho\`**！）。  
> **参考源码**：`几猫国产3A大作_V1.html（原型单文件）`（5474 行地表水洼/细节数据图 `Rb`/`Cb`/`Pb`、5825 行粒子 Flipbook `Bb`/`Ob` 与弹孔贴花图集 + 高度→法线、5939 行程序化音效合成与混响 `Go`/`c_`）。  
> **目标**：在 `Plugins/GameEngine/PCG/` 下补齐 PCG 管线的最后两块纯引擎通用机制插件：
> 1. **`PCGTex2D.dll`**：纯 CPU 零第三方库程序化 2D 纹理生成器，输出可直接上传到 `IRHI::UploadTexture` 的 RGBA8 像素缓冲（地表水洼/潮湿/油污/磨损多通道 Mask、地表无缝细节+法线图、港区路面黄白标线+胎印图、烟雾/火焰 4×2 软粒子法线+厚度+密度 Flipbook、火花/闪光 4×2 加法粒子图集、弹孔/焦痕贴花 Albedo+ORM+Normal 图集、以及带做旧剥落的工业模板标牌/警示图标生成器）。
> 2. **`PCGAudio.dll`**：零第三方库（纯 Windows 原生 **WASAPI / WaveOut** 或 XAudio2 实时音频输出 + 内置软混音总线 + 3D 距离衰减/左右声像 + 轻量室内/室外卷积混响 + 全程序化 PCM 音效/交互配乐/脉冲响应合成器），完整复刻《几猫》的核心程序化音效库（步枪发射+室内/室外尾音、换弹三段、弹壳弹跳、混凝土/金属/水洼脚步声、受击/命中/爆头、机器狗伺服/开火/爆炸、无人机旋翼/警报、雨声/海浪/雷声、中继切割/完成提示、以及多轨氛围配乐）。

---

## 0. 架构红线（绝不可违背）

1. **绝不修改 `Engine/Core/` 与 `Engine/Runtime/`**。
2. **严格层间隔离与零跨插件 `.lib` 导入**：
   - `Plugins/GameEngine/PCG/PCGTex2D/`：`INTERFACE_DEPS Math`，`PRIVATE_DEPS Log.Interfaces`（**零第三方库、零 `Projects/DefaultGame/` 依赖、零 Vulkan/RHI 依赖**）。
   - `Plugins/GameEngine/PCG/PCGAudio/`：`INTERFACE_DEPS Math`，`PRIVATE_DEPS Log.Interfaces`（**零第三方库**，Win32 音频输出只用系统自带 `winmm.lib` 的 `waveOut*` 或 COM WASAPI，且全部隔离在 `Private/`，Public 头文件零 `<Windows.h>` 泄露！）。
   - `Plugins/GameEngine/PCG/CMakeLists.txt` 追加 `add_subdirectory(PCGTex2D)` 与 `add_subdirectory(PCGAudio)`。
   - `dumpbin /DEPENDENTS PCGTex2D.dll` 仅允许 `MahoCore.dll + CRT + KERNEL32.dll`；`PCGAudio.dll` 仅允许 `MahoCore.dll + CRT + KERNEL32.dll` + 系统音频 DLL（如 `WINMM.dll` / `ole32.dll`）。
3. **Headless / 无声卡绝对安全**：`PCGAudio` 必须支持 `Initialize(bool bHeadlessOrSilent = false)`，在 CI/无音频设备或 `bSilent = true` 时自动降级为纯软件合成无硬件输出模式（不弹窗、不挂起、不报错，`Play` / `PlayLoop` / `MixFrame` 照常运行可单测！）。
4. **类型命名**：所有分类枚举与字段一律用 **`Type`**，绝不用 `Kind`。
5. **全 5 构建矩阵 0 Error / 0 Warning**（注意 Shipping 剥离日志无未用变量警告）。

---

## 1. `Plugins/GameEngine/PCG/PCGTex2D` 完整契约

### `Public/PCGTex2D/IPCGTex2D.h`

```cpp
struct FPCGImage2D
{
    std::uint32_t          Width  = 0;
    std::uint32_t          Height = 0;
    std::vector<std::byte> Rgba8; ///< tightly packed Width * Height * 4 bytes

    [[nodiscard]] bool IsValid() const noexcept
    {
        return Width > 0 && Height > 0
            && Rgba8.size() == static_cast<std::size_t>(Width) * Height * 4u;
    }
};

struct FPCGPuddleDesc
{
    float CenterX = 0.0f;
    float CenterZ = 0.0f;
    float RadiusX = 2.0f;
    float RadiusZ = 2.0f;
    float Depth   = 0.2f;
};

struct FPCGGroundMaskDesc
{
    std::uint32_t               Resolution = 512;
    float                       OriginX    = -44.0f;
    float                       OriginZ    = -40.0f;
    float                       WorldSize  = 80.0f;
    float                       WaterLevel = 0.385f;
    std::vector<FPCGPuddleDesc> Puddles;
    std::uint32_t               Seed       = 11u;
};

struct FPCGGroundMarksDesc
{
    std::uint32_t Resolution = 1024;
    float         OriginX    = -40.0f;
    float         OriginZ    = -30.0f;
    float         WorldW     = 70.0f;
    float         WorldH     = 60.0f;
    std::uint32_t Seed       = 90210u;
};

struct FPCGGroundDetailPair
{
    FPCGImage2D Detail; ///< R=fine grain, G=broad mottling, B=crack ridge, A=mid variation
    FPCGImage2D Normal; ///< RG=fine slope, BA=broad slope (0.5 neutral)
};

struct FPCGDecalAtlas
{
    FPCGImage2D   Albedo;
    FPCGImage2D   Orm;
    FPCGImage2D   Normal;
    std::uint32_t Cols = 4;
    std::uint32_t Rows = 2;
};

enum class EPCGSignType : std::uint8_t
{
    HazardVoltage = 0,
    HazardWarning = 1,
    BerthNumber   = 2,
    NoEntry       = 3,
    StencilLabel  = 4,
};

struct FPCGSignDesc
{
    EPCGSignType  SignType = EPCGSignType::StencilLabel;
    std::string   Text;       ///< ASCII uppercase/digits rendered via built-in crisp 5x7 / geometric vector stencil font
    std::uint32_t Width    = 256;
    std::uint32_t Height   = 128;
    FVec4         FgColor{ 0.88f, 0.87f, 0.83f, 1.0f };
    FVec4         BgColor{ 0.0f, 0.0f, 0.0f, 0.0f };
    float         Distress = 0.35f; ///< procedural chipping/scratch weathering [0..1]
    std::uint32_t Seed     = 17u;
};
```

`IPCGTex2DService`（通过 `GetPCGTex2DService()` 获取）：
1. `FPCGImage2D GenerateGroundMask(const FPCGGroundMaskDesc& Desc) const`（复刻《几猫》`Rb`：R=水洼高度、G=潮湿、B=油污、A=交通磨损）
2. `FPCGGroundDetailPair GenerateGroundDetailPair(std::uint32_t Resolution = 512, std::uint32_t Seed = 3u) const`（复刻《几猫》`Cb`：无缝周期 fbm 细节 + 双频斜率法线）
3. `FPCGImage2D GenerateGroundMarks(const FPCGGroundMarksDesc& Desc) const`（复刻《几猫》`Pb`：R=黄色泊位线/警示框、G=白色停车格/安全通道/箭标、B=轮胎橡胶擦痕，纯 CPU 抗锯齿光栅化）
4. `FPCGImage2D GenerateSmokeFireFlipbook(std::uint32_t CellSize = 128, std::uint32_t Seed = 9173u) const`（复刻《几猫》`Bb`：4×2 软粒子图集，RG=蓬松球面法线、B=厚度、A=密度）
5. `FPCGImage2D GenerateAdditiveFxAtlas(std::uint32_t CellSize = 128, std::uint32_t Seed = 4441u) const`（复刻《几猫》`Ob`：4×2 加法特效图集，含火花星芒、软光晕、拉伸光束、爆炸闪光）
6. `FPCGDecalAtlas GenerateDecalAtlas(std::uint32_t CellSize = 128, std::uint32_t Seed = 1337u) const`（复刻《几猫》弹孔贴花图集：混凝土弹坑、金属弹孔、木碎弹孔、玻璃蛛网裂纹、爆炸焦痕、烟灰，带高度梯度差分 Normal）
7. `FPCGImage2D GenerateSignTexture(const FPCGSignDesc& Desc) const`（内建纯 C++ 矢量/位图模板字体 + 警示三角/闪电图标 + 刮痕剥落做旧）
8. `FPCGImage2D GenerateWhiteNoise256(std::uint32_t Seed = 2654435769u) const`（复刻《几猫》`Oy()` 256×256 高频白噪纹理，供天空体积云 Shader 采样）
9. `float SampleGroundPuddleDepth(const FPCGImage2D& Mask, const FPCGGroundMaskDesc& Desc, float WorldX, float WorldZ) const noexcept`（CPU 双线性采样水洼深度，供脚步水花音效判断）

---

## 2. `Plugins/GameEngine/PCG/PCGAudio` 完整契约

### `Public/PCGAudio/IPCGAudio.h`

```cpp
enum class EPCGSoundType : std::uint8_t
{
    RifleShot = 0,
    RifleTailOut,
    RifleTailIn,
    ReloadMagOut,
    ReloadMagIn,
    ReloadBolt,
    ShellBounce,
    StepConcrete,
    StepMetal,
    StepWater,
    Jump,
    Land,
    ImpactConcrete,
    ImpactMetal,
    ImpactWood,
    ImpactWater,
    ImpactGlass,
    ImpactEnemy,
    Ricochet,
    Explosion,
    Hurt,
    Death,
    Alert,
    Telegraph,
    HoundFire,
    HoundStep,
    HoundDie,
    GullRotor,
    GullFire,
    GullDie,
    RelayHum,
    RelayCut,
    ObjectiveDone,
    MissionComplete,
    RainLoop,
    RainInteriorLoop,
    SeaLoop,
    WindLoop,
    Thunder,
    MusicDrone,
    MusicPulse,
    UiClick,
    Count,
};

struct FPCGAudioClip
{
    std::uint32_t      SampleRate = 44100;
    std::uint32_t      Channels   = 1;     ///< 1 = mono, 2 = stereo interleaved
    bool               bLoop      = false;
    std::vector<float> Samples;            ///< normalized [-1, 1]

    [[nodiscard]] bool IsValid() const noexcept;
    [[nodiscard]] double GetDurationSeconds() const noexcept;
};

struct FPCGAudioPlayDesc
{
    EPCGSoundType SoundType    = EPCGSoundType::RifleShot;
    float         Gain         = 1.0f;
    float         Pitch        = 1.0f;
    bool          bSpatial     = false;
    FVec3         Position{};
    float         RefDistance  = 3.0f;
    float         MaxDistance  = 60.0f;
    bool          bLoop        = false;
    std::uint32_t Variation    = 0;
};

struct FPCGAudioVoiceHandle
{
    std::uint32_t Index      = 0;
    std::uint32_t Generation = 0;
    [[nodiscard]] constexpr bool IsValid() const noexcept { return Index != 0 && Generation != 0; }
};
```

`IPCGAudioService`（通过 `GetPCGAudioService()` 获取）：
- `bool Initialize(bool bSilentMode = false, std::uint32_t SampleRate = 44100)`
  - 合成/预热核心音效（可在后台线程异步分批合成或按需首次合成缓存，支持 `SynthesizeClip(EPCGSoundType, std::uint32_t Variation = 0) const -> FPCGAudioClip` 纯函数离线调用！）；
  - 当 `!bSilentMode` 且存在音频硬件时，开启 Win32 `waveOutOpen` 多缓冲（4 块 × 1024 帧 stereo 16-bit PCM，低延迟 ~23ms）后台混音线程，带软限幅 `tanh` 防爆音 + 简易室内低通滤波 + 简易多抽头/Schroeder 混响尾音；若硬件不可用则静默回退到 `bSilentMode`（永不失败崩溃）。
- `void Shutdown()`（优雅停止音频线程与 `waveOutClose`，释放全部声部与缓存）
- `bool IsInitialized() const noexcept` / `bool IsSilentMode() const noexcept`
- `FPCGAudioClip SynthesizeClip(EPCGSoundType SoundType, std::uint32_t Variation = 0) const`（必须为全部 `EPCGSoundType` 生成各具辨识度、非零、有限、无 NaN/爆音的真实程序化波形：滤波噪声爆裂+低频冲击枪声、金属撞击共振谐波、水花带通扫频、旋翼调制脉冲、雷声低通隆隆、中继电弧嗡鸣、雨声粉红噪声、氛围合成音床等！）
- `FPCGAudioVoiceHandle Play(const FPCGAudioPlayDesc& Desc)`
- `bool Stop(FPCGAudioVoiceHandle Voice)` / `void StopAll()`
- `bool UpdateVoice(FPCGAudioVoiceHandle Voice, const FVec3& Position, float Gain, float Pitch = 1.0f)`
- `void SetListener(const FVec3& Position, const FVec3& Forward, const FVec3& Up)`
- `void SetMasterVolume(float Volume)` / `float GetMasterVolume() const noexcept`
- `void SetInteriorBlend(float Interior01)`（0=室外开阔，1=厂房室内闷响+更强混响）
- `void SetCombatIntensity(float Intensity01)`（驱动动态配乐层增益）
- `std::size_t GetActiveVoiceCount() const noexcept`
- `void MixFramesForTest(std::span<float> OutStereoInterleaved)`（在 Silent 模式下可直接拉取混音器输出做自动化波形断言！）

---

## 3. 自动化验证增量（`Samples/Sandbox/Private/Main.cpp`）

新增 `TestPCGTex2DAndAudioPlugins()`：
1. **`PCGTex2D` 验证**：
   - 安装 `PCGTex2D.dll`，生成 `GroundMask(128)`、`GroundDetailPair(128)`、`GroundMarks(256)`、`SmokeFireFlipbook(64)`、`AdditiveFxAtlas(64)`、`DecalAtlas(64)`、`SignTexture("B4-07")`、`WhiteNoise256()`；
   - 断言每张图 `IsValid()`、尺寸精确、非全黑/非纯色（方差 > 阈值）、`DecalAtlas.Normal` 的平均 Z > 180 且 RG 非均匀、`SampleGroundPuddleDepth` 在水洼中心返回正深度而在远处返回负值；
   - 确认相同 Seed 输出逐字节确定性一致。
2. **`PCGAudio` 验证**：
   - 安装 `PCGAudio.dll`，以 `Initialize(true /*bSilentMode*/)` 启动；
   - 遍历全部 `EPCGSoundType`（0 .. Count-1），调用 `SynthesizeClip` 断言每个音效 `IsValid()`、全采样点有限（无 NaN/Inf）、峰值幅度 ∈ `(0.05, 1.05]`；
   - 测试 3D 空间化播放：`SetListener({0,0,0}, {0,0,-1}, {0,1,0})`，在右侧 `{5,0,0}` 播放 `RifleShot` 并拉取 `MixFramesForTest`，断言右声道能量明显大于左声道；
   - 测试 Loop 播放 + `UpdateVoice` + `Stop` + `StopAll` + `Shutdown` 无泄漏无崩溃。

---

## 4. 本机验收命令（执行器必须亲跑全部）

```powershell
cd <repo-root>

# 1. 全 5 矩阵配置并编译（必须 0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug --parallel
cmake --build --preset runtime-release --parallel
cmake --build --preset runtime-shipping --parallel
cmake --preset editor
cmake --build --preset editor-debug --parallel
cmake --build --preset editor-release --parallel

# 2. 全量回归测试
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Release\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe
.\build\editor\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Debug\MahoRHIDemo.exe --frames=10 --headless --feature-level=desktop
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=15 --headless --feature-level=desktop
```
