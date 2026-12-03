# Maho — 阶段③ S3.2 + S3.3 联合收官计划（`JimaoWorld.dll` 完整港区 PCG 场景 + FPS 玩法/武器/敌人AI/音频/HUD + `Jimao3A.exe` PC Shipping 可执行版）

> **执行器**：`deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。  
> **仓库根目录**：`<repo-root>`（**严禁碰遗留未跟踪旧子目录 `Maho\`**！）。  
> **参考源码**：`几猫国产3A大作_V1.html（原型单文件）`（完整港区布局、33 道具、岸桥/货轮/冲锋艇、PAC-9 突击步枪与战术手套、四足机器狗 Hound + 四旋翼无人机 Gull、3 中继切断 + 波次增援 + 冲锋艇撤离玩法、全套 HUD & 菜单）。  
> **目标**：完成《几猫国产3A大作》PC 原生版的最后两块并交付**完整可玩、无 Editor/MCP 残留的 PC Shipping 版可执行文件 `Jimao3A.exe`**：
> 1. **`Projects/JimaoGame/Plugins/JimaoWorld`**（`JimaoWorld.dll`）：基于 Maho 的 `PCGGeom` + `PCGMaterial` + `PCGTex2D` + `PCGAudio` + `Physics` + `JimaoRender` + `Script/LuaScript` 构建完整《几猫》港区关卡、PAC-9 武器与手套、机器狗/无人机敌人 AI、3 中继切断 + 撤离玩法状态机、与完整 HUD/标题/暂停/结算界面！
> 2. **`Projects/JimaoGame/App/Jimao3A`**（`Jimao3A.exe`）：真正可直接双击试玩、也支持自动化验收开关（`--frames=N` / `--headless` / `--autoplay` / `--capture=<path>` / `--feature-level=desktop|mobile`）的《几猫》PC 正式版宿主，支持 **Runtime Debug / Release / Shipping** 三配置，**Shipping 构建零调试残留、开箱即玩！**

---

## 0. 架构红线（绝不可违背）

1. **绝不修改 `Engine/Core/`、`Engine/Runtime/` 与 `Plugins/` 下的引擎代码**。
2. **绝不依赖 `Projects/DefaultGame/` 下的任何模块或头文件**（`Projects/JimaoGame` 是完全独立的项目层）。
3. **零跨插件 `.lib` 导入**：
   - `JimaoWorld.dll` 只链接纯头文件接口：`INTERFACE_DEPS Math`，`PRIVATE_DEPS JimaoRender.Interfaces PCGGeom.Interfaces PCGMaterial.Interfaces PCGTex2D.Interfaces PCGAudio.Interfaces Physics.Interfaces Platform.Interfaces Script.Interfaces VFS.Interfaces Log.Interfaces`（`dumpbin /DEPENDENTS JimaoWorld.dll` 仅允许 `MahoCore.dll + CRT + KERNEL32.dll`！）。
   - `Jimao3A.exe` 必须调用 `maho_attach_global_new(Jimao3A)`，且仅链接 `MahoRuntime`、`MahoCore` 与各 `*.Interfaces` 头（`dumpbin /DEPENDENTS Jimao3A.exe` 仅允许 `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`！）。
4. **Shipping 构建安全**：
   - `Jimao3A.exe` 在 `runtime-shipping` 配置下必须 **0 Error / 0 Warning**，启动即直接进入可玩 3D 港区标题/实战画面（支持按鼠标/Enter/Space 开始行动、`WASD` 移动、鼠标瞄准、左键开火、右键 ADS 瞄准、R 换弹、E 按住切断中继、Space 跳跃、Shift 冲刺、C/Ctrl 蹲伏、F 近战、Esc/P 暂停或解锁光标、F12 截屏）。
   - 同时支持从任意 CWD 启动（所有配置与资源路径相对于 `IPaths::GetExecutableDir()`，绝不依赖 CWD，避免出现上次跨目录路径问题）。
5. **命名规范**：所有分类枚举与字段用 **`Type`**，禁用 `Kind`。
6. **Desktop 1.3 + Mobile 1.1 双档 0 Validation Error / 0 Validation Warning**！

---

## 1. `Projects/JimaoGame/Plugins/JimaoWorld` 完整模块设计

目录：`Projects/JimaoGame/Plugins/JimaoWorld/`（加入 `Projects/JimaoGame/Plugins/CMakeLists.txt`）

### 1.1 公开契约 `Public/JimaoWorld/IJimaoWorld.h`

```cpp
enum class EJimaoGameStateType : std::uint8_t
{
    Title = 0,     ///< 标题画面（实时港区环绕镜头 + 标题/开始/设置提示）
    Playing,       ///< 实战中（FPS 操控、锁鼠标、战斗与中继）
    Paused,        ///< 暂停（解锁鼠标、继续/重开/退出提示）
    Dead,          ///< 阵亡（信号中断、按 R/Enter 重试）
    Complete,      ///< 撤离成功（行动简报、评级与统计）
};

struct FJimaoGameStats
{
    EJimaoGameStateType StateType       = EJimaoGameStateType::Title;
    float               ElapsedSeconds  = 0.0f;
    float               PlayerHealth    = 100.0f;
    std::uint32_t       AmmoInMag       = 30;
    std::uint32_t       AmmoReserve     = 150;
    std::uint32_t       RelaysCut       = 0;
    std::uint32_t       RelaysTotal     = 3;
    std::uint32_t       EnemiesAlive    = 0;
    std::uint32_t       EnemiesKilled   = 0;
    std::uint32_t       ShotsFired      = 0;
    std::uint32_t       ShotsHit        = 0;
    std::uint32_t       Retries         = 0;
    bool                bExtractionOpen = false;
    FVec3               PlayerPos{};
};

class IJimaoWorldService
{
public:
    virtual ~IJimaoWorldService() = default;

    /// @brief Builds the entire procedural harbour level, props, weapons, enemies, physics colliders,
    ///        ground textures and audio loops. Optionally loads Lua mission tuning from VFS/disk.
    virtual bool Initialize(bool bSilentAudio = false, bool bStartImmediately = false) = 0;
    virtual void Shutdown() = 0;
    [[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

    /// @brief Advances one frame: consumes platform input frames, runs FPS controller / weapon /
    ///        enemy AI / IK / particles / mission / audio, and submits the frame to `IJimaoRenderService`.
    virtual void Tick(float Dt, std::span<const FInputFrame> InputFrames,
        std::uint32_t ViewportWidth, std::uint32_t ViewportHeight) = 0;

    /// @brief Enables deterministic scripted autopilot (moves, aims, fires, cuts relays) for automated
    ///        playthrough / stress verification without human input.
    virtual void SetAutoplayEnabled(bool bEnabled) noexcept = 0;
    virtual void StartNewMission() = 0;
    [[nodiscard]] virtual FJimaoGameStats GetStats() const noexcept = 0;
    [[nodiscard]] virtual bool WantsQuit() const noexcept = 0;
};

[[nodiscard]] inline IJimaoWorldService* GetJimaoWorld() noexcept
{
    return GetService<IJimaoWorldService>();
}
```

### 1.2 核心内部模块划分（保持每个 `.cpp` 清晰可维护）

1. **`JimaoHarbourBuilder.cpp`（全程序化港区关卡 & 巨型地标构建）**：
   - 使用 `PCGGeom` + `PCGMaterial` + `PCGTex2D` + `Physics` 构建完整可探索、带真实掩体和碰撞的**四号泊位几猫港区**（参考原版坐标 `x ∈ [-38, 30], z ∈ [-32, 32]`）：
     - **泊位码头与湿滑地面**：配置 26 处预设水洼（直接取《几猫》`Sb` 坐标表）+ `GenerateGroundMask` + `GenerateGroundMarks` + `GenerateGroundDetailPair`，加地面与码头挡墙碰撞盒；
     - **20+ 集装箱掩体堆场**：双层/单层 20ft/40ft 倒角集装箱（红/蓝/青/黄/橙/白多色 `paint_*` + 顶点风化 + `PCGTex2D` 编号标牌），通道合理留空供掩体枪战与迂回；
     - **工业厂房/仓库（带室内包围盒 `InteriorBox`）**：钢构柱梁、波纹铁皮屋顶（留天窗破洞漏丁达尔光束）、卷帘门开口，进入厂房自动触发音频室内低通与遮雨；
     - **巨型地标（Backdrop）**：
       - **岸桥龙门吊**：四支腿、横梁、吊臂、随风微摆的吊具、顶部警示红灯；
       - **靠泊货轮**：放样弧面船壳（`hull_paint` + `hull_red`）、上层驾驶舱、旋转雷达与甲板灯；
       - **撤离冲锋艇**（停泊在码头南侧 `x ≈ 30, z ≈ 21`，波浪中轻微上下摇晃，3 中继全切后点亮撤离信标）；
       - **港区灯塔与泛光灯杆**（暖黄自发光灯具）；
     - **精选港区道具群**：叉车、发电机、油桶、木托盘堆、混凝土防撞墩（Jersey Barrier）、沙袋、电缆卷盘、系缆桩、路障锥、岗亭、围栏、以及 **3 座可交互中继塔（Relay A / B / C）**（带旋转核心 + 发光状态灯：激活时橙红闪烁，切断后熄灭转青绿）。

2. **`JimaoWeaponBuilder.cpp`（第一人称 PAC-9 突击步枪 + 战术手套 + 弹簧阻尼手感）**：
   - 用 `PCGGeom`（`MakeExtrudedPolygon` 带抛壳窗机匣 + 49 齿导轨 + `MakeLathe` 枪管/消焰器 + 倒角弹匣/握把/全息瞄具外框 + 战术手套与衣袖）构建分体网格：主体、枪机拉柄、弹匣、全息视差镜片、枪口焰锚点；
   - 完整 FPS 武器操控：
     - 腰射 / 右键 ADS 平滑切换（FOV 从 65° 收窄至 44°，全息红点精准对准屏幕中心）；
     - 弹簧阻尼摆动（走路呼吸晃动、转向滞后 sway、开火后坐力上跳 + 枪机后座复进）；
     - 射速 720 RPM、30 发弹匣 / 150 备弹、R 键 2.1s 换弹动画（弹匣拔出→插入→拉枪机 + 三段音效）、弹壳抛射粒子、开火枪口焰 + 曳光弹 + 命中表面火花/烟雾/弹孔贴花 + 不同表面命中音效（混凝土/金属/水/敌人）！

3. **`JimaoEnemyAI.cpp`（程序化骨骼敌人：四足机器狗 Hound + 四旋翼无人机 Gull）**：
   - **四足机器狗 `Hound`**：使用 `PCGGeom::BuildSkinnedRig` 构建完整 18 骨骼骨架（`root/body/neck/head/turret/gun` + 4 条腿 `abd/thigh/shin`），带护甲壳体与发光能量眼；每帧用 `PCGGeom::SolveTwoBoneIK` + 步态周期驱动四条腿自适应迈步，`ComputeSkinMatrices` 写入 `FJimaoFrameScene::SkinMatrices` 实时蒙皮渲染！
   - **四旋翼无人机 `Gull`**：使用 `PCGGeom::BuildSkinnedRig` 构建机身 + 4 高速旋转旋翼 + 探照灯炮塔，高空盘旋俯冲与规避障碍；
   - **完整战斗 AI**：复刻《几猫》的 **巡逻 → 警戒/搜索 → 交战** 状态机、基于 `IPhysicsService::LineOfSight` 的真实视线遮挡判定、以及 **攻击 Token 公平调度**（最多 2~3 个敌人同时开火，有开火前摇 `Telegraph` 警告音和亮眼提示，不乱射一通）；弱点（头部/核心）双倍暴击伤害、击杀爆炸火球+浓烟+残骸+3D 音效！

4. **`JimaoMissionHud.cpp`（任务流 + 完整 2D 矢量 HUD + 可选 Lua 玩法配置热调）**：
   - **完整 3 阶段任务闭环**：
     1. 切断三处中继（靠近中继 3.2m 内按住 `E` 键 2.4 秒，环状进度条 + 切割电弧音效）；
     2. 每切断一处触发港区警报与增援波次（机器狗 + 无人机协同围剿）；
     3. 三处全切后开启码头撤离点（冲锋艇光柱），抵达撤离区完成任务并弹出行动简报与评级（`S / A / B`、用时、命中率、摧毁数、重试次数）！
   - **完整 HUD（经由 `FJimaoFrameScene::HudPrimitives` 零外字库渲染）**：
     - 顶部方位罗盘刻度条（N/E/S/W + 目标菱形方位标）；
     - 左上任务目标 + 3 个中继指示方块；
     - 屏幕中央动态十字准星（随移动/开火扩散、ADS 时淡出交给全息红点）+ 命中/暴击/击杀 X 标记；
     - 屏幕中央受击方向红弧指示器；
     - 交互提示圆环（靠近中继/撤离点显示 `[E] CUT RELAY` 与进度弧）；
     - 右下弹药大数字 + 弹匣刻度条 + `PAC-9` 标识；左下血量条（受伤时显现，低血闪红）；
     - 标题屏（`JIMAO 3A // BERTH 04` + `[ENTER / CLICK] DEPLOY` + 键位提示）、暂停遮罩、阵亡重试屏、通关简报屏！
   - **Lua 调优钩子（通过 `IScriptService` 可选加载，不强依赖）**：若 `LuaScript` 在装且可执行目录旁存在 `Scripts/jimao_balance.lua`，则从 Lua 读取玩法平衡参数（玩家速度、血量、武器伤害/射速、敌人血量/波次数量），展示 Maho Lua 脚本驱动游戏逻辑的能力！

---

## 2. `Projects/JimaoGame/App/Jimao3A`（最终 PC Shipping 可执行文件 `Jimao3A.exe`）

目录：`Projects/JimaoGame/App/Jimao3A/`（加入 `Projects/JimaoGame/CMakeLists.txt`）

- `CMakeLists.txt`：
  - 创建 `Jimao3A` 可执行目标，调用 `maho_attach_global_new(Jimao3A)`；
  - 仅链接 `MahoRuntime`、`MahoCore` 与引擎/项目纯头文件 `*.Interfaces`；
  - 构建后自动复制 `Config/Jimao3A.ini` 与 `Scripts/jimao_balance.lua` 到输出目录（`build/runtime/bin/<Config>/`）。
- `Private/Main.cpp`：
  - 乱序 `InstallBatch` 加载最小必需 Runtime 插件集（**绝对不含任何 Editor / Assimp / MCP 插件**）：
    `Paths`, `Name`, `Config`, `Log`, `VFS`, `Platform`, `RHI`, `Render`, `Physics`, `Script`, `LuaScript`, `PCGGeom`, `PCGMaterial`, `PCGTex2D`, `PCGAudio`, `JimaoRender`, `JimaoWorld`。
  - **交互游玩模式**（直接双击 `Jimao3A.exe`）：打开 `1280×720` 可缩放窗口（支持拖拽缩放同步重建 Swapchain）、实时音频、60+ FPS 畅玩。
  - **自动化验收开关**：
    - `--headless`、`--feature-level=desktop|mobile`、`--frames=N`、`--autoplay`（自动进入实战并走位/瞄准/射击/切中继，验证全系统稳定运行）、`--capture=<path>`（在结束前抓取真实渲染画面保存为 PPM 供视觉检验）、`--silent-audio`。

---

## 3. 本机验收命令（执行器必须亲跑全部）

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

# 2. PC Shipping 正式版真机端到端验收（自动实战 + 截屏 + 零崩溃）
.\build\runtime\bin\Shipping\Jimao3A.exe --headless --autoplay --frames=120 --silent-audio --capture=Saved/Jimao3A_Verify/shipping_gameplay.ppm
.\build\runtime\bin\Debug\Jimao3A.exe --headless --autoplay --frames=60 --silent-audio --feature-level=desktop --capture=Saved/Jimao3A_Verify/debug_desktop.ppm
.\build\runtime\bin\Debug\Jimao3A.exe --headless --autoplay --frames=60 --silent-audio --feature-level=mobile --capture=Saved/Jimao3A_Verify/debug_mobile.ppm
.\build\runtime\bin\Shipping\Jimao3A.exe --autoplay --frames=45 --silent-audio --capture=Saved/Jimao3A_Verify/shipping_windowed.ppm

# 3. 全套引擎回归与 PE 审计
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe
.\build\runtime\bin\Debug\JimaoRenderTest.exe --frames=10 --headless --feature-level=desktop
```
