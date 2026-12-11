# MahoEngine2 × MahoStudio DCC 算子管线原生对接与通用顶点槽架构方案

> **适用仓库**：`MahoEngine2`（引擎后端）与 `MahoStudio`（无状态 DCC 生产管线）  
> **状态**：已批准并启动执行（R0 固化原则：一次到位，不打临时补丁、不保留 UE 迁移包袱）

---

## 1. 架构升级的核心裁定

MahoEngine2 不再直接消费 UE 转换项目，**唯一资产来源是 `MahoStudio` 的 DCC 算子管线**。为此本次改造确立两条不可妥协的架构铁律：

### 1.1 通用顶点流架构：3 个固定基础槽 + 4 个通用 `AuxSlot0..3`

彻底打破以往 `GPUDriven` 与 `VertexFactory` 对扩展顶点流的语义硬编码（`Tangents` / `Colors` / `UV1` 各自写死池、写死 `#ifdef`、写死片元乘算）：

1. **固定基础 3 槽（所有几何必选、零分支）**：
   - `location = 0`: `Position`（object-space position，量化 UNORM16×3）
   - `location = 1`: `Normal`（几何法线，Octahedral SNORM16）
   - `location = 2`: `UV0`（主纹理坐标，FP16×2）
2. **通用数据槽层（`AuxSlot0` ~ `AuxSlot3`，物理格式统一 `Float4` / SoA，语义完全由材质与 DCC 声明解释）**：
   - `location = 3`: `AuxSlot0`（`aSlot0` / `vSlot0`）
   - `location = 4`: `AuxSlot1`（`aSlot1` / `vSlot1`）
   - `location = 5`: `AuxSlot2`（`aSlot2` / `vSlot2`）
   - `location = 6`: `AuxSlot3`（`aSlot3` / `vSlot3`）
   - **每个槽只带物理元数据，不带业务名字**：
     - `EAuxSlotInterpolationType`: `Linear = 0` / `NormalizedDirection = 1` / `TangentVec4 = 2` / `Discrete = 3`（给 `NanoMesh` QEM 简化器自动插值）；
     - `EAuxSlotTransformType`: `None = 0`（纯标量/遮罩/UV 直接透传）/ `Direction = 1`（按 `NormalMatrix` 变换）/ `Tangent4 = 2`（`xyz` 按基矩阵变换 + `w` 乘 `vMirrorSign`）。
   - **懒分配**：`GPUDriven` 顶点池仅在首次收到使用某个 `AuxSlot` 的网格时才创建对应 GPU buffer 并回填默认值，未使用的槽零显存、零带宽。
3. **语义完全归材质声明**：
   - 材质记录携带槽位绑定索引（无效值 `0xFF` / `0xFFFFFFFF` 表示未绑定）：
     - `TangentSlot`（默认 `0` 当网格携带切线时，或 `0xFF` 退回屏幕空间导数切线基）
     - `VertexTintSlot`（默认 `0xFF`——**彻底根除 `COLOR_0` 语义遮罩被当成 RGB 顶点色染花的问题！** 只有显式声明 `VertexTintSlot = i` 的材质才把 `vSlot{i}.rgb` 乘入 `BaseLinear`）
     - `SemanticMaskSlot`（DCC `op.vertex.bake_semantic_masks` 写入的 `[Curvature, AO, UpMask, Ground]`，供材质/LookDev 读取）
     - `OutlineNormalSlot`（DCC `op.vertex.bake_smooth_outline_normals` 写入的八面体平滑描边法线，供 `OutlinePass` 消费）
   - **向后兼容映射（仅过渡旧单测）**：`EVertexAttributeType` 保留既有枚举名作为别称或显式新增 `Slot0..Slot3`（`GetVertexAttributeLocation(Slot0..3) = 3..6`）；`FGPUDrivenMeshDesc` 保留 `Tangents` / `Colors` 便捷视图并自动映射到 `AuxSlots[0]` / `AuxSlots[2]`（旧蓝顶点色单测显式声明 `VertexTintSlot = 2` 保持 100% 通过）。

### 1.2 无状态 DCC 编译 + 项目侧落盘 + 去 UE 化 `ProjectImporter`

- `MahoStudio` 保持 **DCC 算子管线无状态**（`describeCompileRequest` + `compileLookDevRequest` 只返回字节，不感知项目），由 `MahoEngineBackend` 的项目导出器负责查缓存、落盘 `.glb` / `.png` / `.mmat.json` / `.mmatinst.json` / `Content/World/world_scene_manifest.json`。
- `MahoEngine2` 的 `ProjectImporter` 彻底移除 UE 专有猜谜（`MSM_*`、`UBodySetup`、`M_Glass_*` 材质名前缀猜表面、白模特判），改为严格读取原生声明字段：`shadingModelType`、`blendModeType`、`semanticSurfaceType`、`vertexSlotBindings[]`、`collisionProxies[]`。

---

## 2. 四阶段执行矩阵（正交并行编排）

### Wave 1（本轮立即并行派发：Studio 侧与 Engine2 侧 100% 写集正交）

| 子代理 | 仓库 | 独占写集 | 交付目标 |
|---|---|---|---|
| **S1 · Material Emitter** | `MahoStudio` | `src/backends/maho_material_emitter.mjs`（新）、`test/maho_material_emitter.test.mjs`（新） | 13 类 `SemanticSurfaceType` → 引擎标准 `.mmat.json`（完整 18 参数 schema，无手写 GLSL）+ `.mmatinst.json`（参数映射、ORM 标量=1.0 规则、确定性 128-bit GUID） |
| **S2 · Compiler Artifact Bytes** | `MahoStudio` | `src/executors/lookdev_compiler.mjs`、`test/lookdev_compile_contract.test.mjs` | 无状态编译驱动在返回 PNG 字节的同时，返回补齐顶点流后的 `.glb` 字节（`exportAssetStateToGlb`）与 `op.mesh.build_collision_proxies` 局部 AABB 代理列表，及 `vertexSlotBindings` 元数据；SHA-256 确定性断言 |
| **S3 · Native World Exporter** | `MahoStudio` | `src/backends/maho_engine_backend.mjs`、`src/cli.mjs`、`test/pgp_e2e_backends_and_cli.test.mjs` | 消除 `FMaterialAsset` 描述符命名冲突（改为 `FMaterialDescriptor`）；新增 `exportMahoWorldPackage()` 复用 `describeCompileRequest` + `partitionByCache` + `compileLookDevRequest` + S1 生成器，写出完整 `MahoEngine2` 原生世界包（含 `rotateDegrees → rotationEuler` 弧度转换、`collisionProxies[]`、`vertexSlotBindings`、`semanticSurfaceType`、`sourceEngine: "MahoStudio"`）；CLI 新增 `export-world` 命令 |
| **E1 · Generic AuxSlot Foundation** | `MahoEngine2` | `Plugins/Rendering/Render/Public/Render/VertexFactory.h`、`Plugins/Foundation/StandardAssets/Public/StandardAssets/StandardAssets.h`、`Plugins/Rendering/RenderKit/Private/RenderKitModule.cpp`、`Plugins/Rendering/SceneRenderer/Private/SceneGeometryFeeder.cpp`、`Samples/Sandbox/Private/Wave6_R0ManifestTests.h`（或新增单测头） | 引入 `FAuxVertexSlotDesc` / `EAuxSlotInterpolationType` / `EAuxSlotTransformType` 与 `KMaxAuxVertexSlots = 4`；`FStaticMeshAsset` 新增 `std::array<FAuxVertexSlotData, 4> AuxSlots`（`.masset` codec 版本推进兼容旧版）；`RenderKit` / `SceneRenderer` 透传 `AuxSlots` 到 `NanoMesh` 与 `GPUDriven` |
| **E2 · ProjectImporter De-UE & Generic Slots** | `MahoEngine2` | `Projects/DefaultGame/Plugins/ProjectImporter/**` | `GlbLoader.h` 按 `vertexSlotBindings`（或默认 `Slot0=TANGENT, Slot1=COLOR_0, Slot2=TEXCOORD_1`）装填 `FStaticMeshAsset::AuxSlots`；`ManifestParser.cpp` + `ProjectImporterTypes.h` + `WorldCollision.cpp` + `WorldAssets.cpp` 直读 `collisionProxies[]`、`semanticSurfaceType`、`vertexTintSlot`、`rampTextureId` 与标准枚举名，**删除** `MSM_*`、`UBodySetup`、`M_Glass_*` 等 UE 猜谜逻辑 |

### Wave 2（依赖 E1 完成后在 `MahoEngine2` 执行：GPUDriven 通用槽 + Ramp LUT + RHIDemo VUID 清理）

| 子代理 | 仓库 | 独占写集 | 交付目标 |
|---|---|---|---|
| **E3 · GPUDriven AuxSlot0..3 + Slot-driven Shading + Ramp LUT** | `MahoEngine2` | `Plugins/Rendering/GPUDriven/**`、`Plugins/World/Components/Public/Components/StandardComponents.h`、`Plugins/World/SceneMirror/**`、`Samples/Sandbox/Private/B7_GPUDrivenCoreTests.h` | `GPUDriven` 顶点池升级为 3 固定槽（`Pos/Normal/UV0`）+ 4 个懒分配 `PoolAuxSlots[4]`（`location = 3..6`）；材质增加 `TangentSlot` / `VertexTintSlot`（默认 `0xFF` 不乘色！）/ `RampSlot`；`KFragmentShaderBodyPart3.glsl` 按 `VertexTintSlot` 门控乘色；`StylizedToon` 分支接入 Ramp LUT 采样；新增 `MahoSandbox` 像素回读单测（验证 `AuxSlot` 语义遮罩不染花、显式 `VertexTintSlot` 正常染色、Ramp LUT 生效） |
| **E4 · OutlinePass UV1/AuxSlot Smooth Normal + RHIDemo VUID Fix** | `MahoEngine2` | `Plugins/Rendering/MaterialCompiler/Private/MaterialGlslEmitter.cpp`、`Samples/RHIDemo/Private/Shaders/**` | 修正 `OutlinePass` 从绑定的平滑法线槽解码八面体平滑法线（Cigolle 2014，与 Studio `stylized_ramp.mjs` 配对）；顺手修掉 `Samples/RHIDemo` 从老仓继承的 `VUID-RuntimeSpirv-NonWritable-06341`（给顶点阶段只读 SSBO 补 `readonly`） |

### Wave 3（联合真机验收 + Stage D MASP/1 增量热重载）
1. 架构师统一在 `MahoEngine2` 跑 5 个 CMake preset 全编（`/W4` 0 Error 0 Warning）、`dumpbin` 零跨插件 `.lib` 检查、`MahoSandbox` 全绿、`MahoRHIDemo` 0 Validation Error；
2. 联合真机出图：用 `MahoStudio` 跑 `export-world` 产出 PBR + Stylized 原生场景包 → `MahoEngine2/MahoAgentHost.exe --headless --load-world=... --capture=...` 渲染 PNG 并用 `read_image` 审图验收；
3. 若 Wave 1–2 全绿，再进入 Stage D（`MASP/1` 单槽热重载）。

---

## 3. 硬性红线（所有执行器必须遵守）

- **MahoEngine2**：遵守 `AGENTS.md` R0–R22——`Engine/Core/` 与 `Engine/Runtime/` 零改动（R1）、零跨插件 `.lib`（R3）、`/W4` 0 Warning（R5）、禁用 `#pragma warning(disable: ...)`（R6）、全用 `Type` 不用 `Kind`（R9）、UTF-8 无 BOM（R10）、零绝对路径（R11）、Shader 纯 `.glsl`（R22）、禁止 `git commit`（R19）。
- **MahoStudio**：零第三方依赖（Node 24 原生 ESM）、所有 Maho 引擎专属协议严格隔离在 `src/backends/` 内（`src/core/` 与 `src/operators/` 零引擎词汇）、零禁用后缀、UTF-8 无 BOM LF、禁止 `git commit`。
