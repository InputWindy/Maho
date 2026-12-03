# Maho — 阶段② S2.1 执行计划（`Plugins/GameEngine/PCG/PCGGeom` 程序化硬表面几何 + 顶点风化 + 合批 + 骨骼蒙皮与解析 2-Bone IK 插件）

> **执行器**：`deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。  
> **仓库根目录**：`<repo-root>`（**严禁碰遗留未跟踪的旧 `Maho\` 子目录**！）。  
> **参考源码**：`几猫国产3A大作_V1.html（原型单文件）`（4191 行几何原语、5453–5474 行顶点风化/合批器、5939 行旋转体放样/带孔挤出、6065 行骨骼蒙皮 `iu` 与 2-Bone IK `q_`）。  
> **目标**：按用户要求在 **`Plugins/GameEngine/PCG/`** 目录下建立 PCG 插件族的第一个核心模块 **`PCGGeom`**（纯机制、零业务假设、零外部依赖），把《几猫》中所有程序化 3D 建模、倒角、放样、带孔挤出、样条管线、顶点色风化、几何合批、骨骼蒙皮构造与解析 2-Bone IK 提炼沉淀为可复用的引擎级插件！

---

## 0. 架构红线（绝不可违背）

1. **绝不修改 `Engine/Core/` 与 `Engine/Runtime/`**。
2. **严格目录位置**：
   - `Plugins/GameEngine/CMakeLists.txt` → `add_subdirectory(PCG)`
   - `Plugins/GameEngine/PCG/CMakeLists.txt` → `add_subdirectory(PCGGeom)`
   - `Plugins/GameEngine/PCG/PCGGeom/CMakeLists.txt`
   - `Plugins/CMakeLists.txt` 末尾追加 `add_subdirectory(GameEngine)`（放在 `LuaScript` 之后，确保 `Math`、`Render.Interfaces`、`Log.Interfaces` 等已全部配置）。
3. **严格层间隔离与零跨插件 `.lib` 导入**：
   - `PCGGeom` 位于 `Plugins/GameEngine/PCG/`，**严禁**依赖 `Projects/DefaultGame/` 下的任何头（比如 `StandardAssets`）；它产出自己的纯值 SoA 网格类型 `FPCGMeshData`（直接与 `FMeshGeometryUploadDesc` 零拷贝对接，项目侧也可一键转为 `FStaticMeshAsset`）。
   - `PCGGeom` 只依赖 `Math`（INTERFACE）和 `Log.Interfaces`（PRIVATE_DEPS），`dumpbin /DEPENDENTS PCGGeom.dll` 只能有 `MahoCore.dll` + CRT + `KERNEL32.dll`！
4. **类型命名**：所有分类枚举与字段一律用 **`Type`**，绝不用 `Kind`。
5. **全 5 构建矩阵零错误零警告**：`runtime` (Debug / Release / Shipping) + `editor` (Debug / Release) 全部 **0 Error / 0 Warning**。

---

## 1. `Plugins/GameEngine/PCG/PCGGeom` 完整契约与实现要求

### 1.1 `Public/PCGGeom/IPCGGeom.h`（纯值 ABI，零第三方头）

1. **纯值 SoA 程序化网格数据 `FPCGMeshData`**：
   ```cpp
   struct FPCGMeshData
   {
       std::vector<FVec3>         Positions;
       std::vector<FVec3>         Normals;
       std::vector<FVec4>         Tangents;    // xyz = tangent, w = handedness (+1 / -1)
       std::vector<FVec2>         UV0;
       std::vector<FVec4>         Colors;      // linear RGBA vertex color (default 1,1,1,1 when present)
       std::vector<std::uint32_t> BoneIndices; // packed 4x uint8 bone indices per vertex (optional)
       std::vector<FVec4>         BoneWeights; // 4 weights per vertex summing to 1 (optional)
       std::vector<std::uint32_t> Indices;     // 32-bit triangle list

       [[nodiscard]] bool IsValid() const noexcept;
       [[nodiscard]] bool HasColors() const noexcept { return Colors.size() == Positions.size() && !Colors.empty(); }
       [[nodiscard]] bool HasSkinning() const noexcept { return BoneIndices.size() == Positions.size() && BoneWeights.size() == Positions.size() && !BoneIndices.empty(); }
   };
   ```
   - 约定：所有原语函数生成的网格均为**右手坐标系 +Y 向上、逆时针绕序（CCW）外向面、带精确单位法线、世界尺度 UV0、以及 Mikkt/解析正交切线（`Tangents`）**，以便无缝配合 Maho 的 `FLocalVertexFactory` 和 `FrontFace::Clockwise`（Vulkan Y-flip）！

2. **原语构造参数与枚举**：
   - `enum class EPCGPivotType : std::uint8_t { Center = 0, Bottom = 1 };`
   - `enum class EPCGAxisType : std::uint8_t { X = 0, Y = 1, Z = 2 };`
   - `struct FPCGTransform { FVec3 Position{}; FVec3 RotationEuler{}; FVec3 Scale{1.0f, 1.0f, 1.0f}; };`
   - `struct FPCGLathePoint { float Radius = 0.0f; float Height = 0.0f; };`（对应《几猫》`Cn` 旋转体剖面点）
   - `struct FPCGExtrudeDesc`：2D 外轮廓多边形 `std::vector<FVec2> Contour`、可选孔洞 `std::vector<std::vector<FVec2>> Holes`、拉伸深度 `float Depth`、倒角半径 `float BevelSize`（0 = 无倒角）、是否生成顶底盖与硬边法线修正（对应《几猫》`__`/`xr`/`qo`/`M_`）。

3. **骨骼与 2-Bone 解析 IK 纯值结构**：
   - `struct FPCGBoneDef { std::string Name; std::int32_t ParentIndex = -1; FVec3 LocalOffset{}; FVec3 WorldBindPos{}; };`
   - `struct FPCGSkinnedPart { std::int32_t BoneIndex = 0; FPCGMeshData Mesh; FVec4 ColorTint{1,1,1,1}; bool bVerticalShade = true; };`
   - `struct FPCGRigData { std::vector<FPCGBoneDef> Bones; FPCGMeshData MergedMesh; };`
   - `struct FPCGTwoBoneIKResult { float AbductionRad = 0.0f; float HipRad = 0.0f; float KneeRad = 0.0f; float ReachRatio = 0.0f; };`（直接对应《几猫》6065 行 `q_` 解析四足机器狗 IK！）

4. **顶点色风化参数 `FPCGWeatheringDesc`**：
   - `FVec4 BaseTint{1,1,1,1};`
   - `float WeatheringStrength = 1.0f;`（对应《几猫》`hv` 函数：3D 值噪声低频明暗 + 高频锈蚀暖偏）
   - `float EdgeWearStrength = 0.0f;`（对应《几猫》武器 `sm` 函数：按法线斜率识别棱边并叠加磨损提亮）
   - `float HeightAOStrength = 0.0f;`（底部暗化 / 法线 Y 顶底着色）
   - `std::uint32_t Seed = 0;`

5. **核心服务接口 `IPCGGeomService`**（并通过 `GetPCGGeomService()` 匿名查询）：
   - **基础硬表面原语**：
     - `FPCGMeshData MakeBox(float Width, float Height, float Depth, EPCGPivotType Pivot = EPCGPivotType::Center) const`（世界尺度盒投影 UV，对应《几猫》`$e`）
     - `FPCGMeshData MakeBeveledBox(float Width, float Height, float Depth, float BevelRadius = 0.02f, EPCGPivotType Pivot = EPCGPivotType::Center) const`（3×3×3 倒角球面法线 + 世界尺度 UV，对应《几猫》`Wi`）
     - `FPCGMeshData MakeCylinder(float RadiusTop, float RadiusBottom, float Height, std::uint32_t RadialSegments = 16, bool bOpenEnded = false, EPCGPivotType Pivot = EPCGPivotType::Center, EPCGAxisType Axis = EPCGAxisType::Y) const`（世界尺度圆柱 UV，对应《几猫》`ot`/`xt`）
     - `FPCGMeshData MakeSphere(float Radius, std::uint32_t WidthSegments = 16, std::uint32_t HeightSegments = 12) const`
     - `FPCGMeshData MakeTube(std::span<const FVec3> ControlPoints, float Radius, std::uint32_t RadialSegments = 8, bool bClosed = false, float Tension = 0.5f) const`（Catmull-Rom 样条扫掠管线 + 沿弧长 UV，对应《几猫》`Fn`）
     - `FPCGMeshData MakeStrut(const FVec3& From, const FVec3& To, float Radius, std::uint32_t RadialSegments = 6, bool bCapped = true) const`（两点间自动定向支撑杆，对应《几猫》`Ke`/`su`）
     - `FPCGMeshData MakeLathe(std::span<const FPCGLathePoint> Profile, std::uint32_t RadialSegments = 16, float EdgeWearStrength = 0.0f) const`（任意轮廓旋转体，对应《几猫》`Cn`）
     - `FPCGMeshData MakeExtrudedPolygon(const FPCGExtrudeDesc& Desc) const`（支持任意多边形与孔洞的耳切三角化 Earcut + 侧壁倒角拉伸，对应《几猫》`xr`/`qo`；内建轻量纯 C++ 多边形带孔三角化，零第三方库！）
   - **变换、法线/切线、顶点色风化与合批**：
     - `void TransformMesh(FPCGMeshData& Mesh, const FPCGTransform& Transform) const`（位置变换 + 逆转置法线/切线变换）
     - `void ComputeNormalsAndTangents(FPCGMeshData& Mesh, bool bRecomputeNormals = false) const`（按三角形 UV 梯度计算 Mikk-style 正交切线与 handedness `w`）
     - `void ApplyVertexWeathering(FPCGMeshData& Mesh, const FPCGWeatheringDesc& Desc) const`（3D 确定性值噪声风化 + 棱边磨损 + 高度 AO）
     - `FPCGMeshData MergeMeshes(std::span<const FPCGMeshData> Meshes) const`（自动对齐可选 `Colors` / `BoneIndices` / `BoneWeights` 并合并索引，对应《几猫》`Ii`/`io`）
     - `float SampleValueNoise3D(const FVec3& P) const noexcept`（确定性 3D 平滑值噪声，对应《几猫》`rl`，供上层道具/地形共用）
   - **骨骼蒙皮与解析 IK**：
     - `FPCGRigData BuildSkinnedRig(std::span<const FPCGBoneDef> Bones, std::span<const FPCGSkinnedPart> Parts) const`（自动计算 `WorldBindPos`、将各部件网格平移至绑定姿态、写入 `BoneIndices` / `BoneWeights` 与顶点色并合并为单一可蒙皮 `FPCGMeshData`）
     - `FPCGTwoBoneIKResult SolveTwoBoneIK(float LocalX, float LocalY, float LocalZ, float SideSign, float HipOffset, float UpperLen, float LowerLen) const noexcept`（精确复刻《几猫》6065 行 `q_` 余弦定理两骨解析 IK，含奇点与可达半径保护）
     - `void ComputeSkinMatrices(std::span<const FPCGBoneDef> Bones, std::span<const FVec3> LocalRotationsEuler, std::vector<FMat4>& OutSkinMatrices) const`（从骨骼层级 + 局部欧拉旋转产出可直接上传到 GPU SSBO 的 `WorldPose * InvBindPose` 矩阵表！）

---

## 2. 自动化验证增量（`Samples/Sandbox/Private/Main.cpp`）

新增 `TestPCGGeomPlugin()`（在 `MahoSandbox` 中运行）：
1. 安装 `PCGGeom.dll`，检查 `GetPCGGeomService() != nullptr`；
2. 测试所有 8 种原语：`MakeBox`、`MakeBeveledBox`（断言倒角后顶点数>普通盒、所有法线单位化、包围盒严格匹配给定尺寸）、`MakeCylinder`（3 轴向）、`MakeSphere`、`MakeTube`（Catmull-Rom 弯管）、`MakeStrut`、`MakeLathe`（枪管剖面）、`MakeExtrudedPolygon`（含矩形孔洞的机匣侧面，断言三角形数有效、孔洞中心无三角形覆盖、法线全部有限且单位化）；
3. 测试 `TransformMesh` + `ApplyVertexWeathering` + `MergeMeshes`（断言合并后顶点数/索引数精确等于总和、所有索引 `< VertexCount`、风化顶点色存在非均匀变化且在合理区间）；
4. 测试 `BuildSkinnedRig` + `SolveTwoBoneIK` + `ComputeSkinMatrices`：
   - 构造四足机器狗骨架（`root -> body -> abdFL -> thighFL -> shinFL`），挂接刚体部件；
   - 给定脚部目标点解算 `SolveTwoBoneIK`，用正运动学（FK）反算脚尖世界坐标，**硬断言 FK 反算位置与目标点误差 `< 1e-3` 米**！
   - 零旋转下 `ComputeSkinMatrices` 全部为单位矩阵（误差 `< 1e-5`）。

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

# 2. 沙盒全量测试（Debug / Release / Shipping）
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Release\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe

# 3. 3D 样例双档回归
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=15 --headless --feature-level=desktop
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=15 --headless --feature-level=mobile
```
