# AGENTS.md — 任何 AI Agent / 执行器进入本仓库的第一份必读

> 本文件是给**所有 AI Agent、所有派发出去的执行器**（含委派出去的执行器子代理）的入口契约。
> 在写下**第一行代码**之前，必须先完整阅读 [`docs/MAHO_ENGINEERING_RED_LINES.md`](docs/MAHO_ENGINEERING_RED_LINES.md)。
> 红线不接受"这次特殊情况"豁免；违反即返工，返工成本由违反者承担。

---

## 一、最高优先级：R0 固化原则

> **给 Maho 沉淀任何功能时，禁止只为了"立马交差"而写不可持续的补丁代码。**
> **每一行代码在落盘之后都必须真正固化，以后不会再被推倒重写。**
> **代码方案选型时必须锚定最终效果——不要嫌麻烦。否则将来还要拆了重新写，到头来仍然要回到最终效果，白白多付一次代价。**

### 落地为 5 条硬性自检（答不上来就不许提交）

1. 这个机制在**任意场景 / 任意视角 / 任意光源数量 / 任意分辨率**下是否都成立？——答案不得依赖"当前这张截图 / 这个关卡 / 这个相机位置"。
2. 它有**工业出处**吗？（UE 5.6 对应实现，给出 `Engine/...:行号`；或公认的通用图形学机制）
3. 它沉淀在**正确的层**吗？（引擎纯机制 → `Plugins/`；项目数据与调参 → `Projects/`）
4. 它是在**实现最终效果**，还是在**绕过最终效果**？（用兜底 / 钳制 / 写死常数 / 特判分支掩盖缺失机制 = 不合格）
5. 如果明天有人把它删掉重写，会不会必须走回同一条路？——会，说明当初就该一步到位，这条实现是负债不是资产。

### 明令禁止

- 为某一张图发明的兜底机制；
- 为让画面"看起来对"而调大/调小一个语义被误解的参数；
- 绕过已存在的正确机制另写近似路径；
- 用临时开关 / 临时环境变量 / 临时特判充当修复（诊断用必须标 `DIAGNOSTIC-ONLY` 并在同轮移除）；
- 以"反正后面还要重写"为借口敷衍。

---

## 二、工作方法（固定）

1. **先蒸馏、再设计、最后编码**：涉及成熟工业方案必须先派发 UE 5.6 源码蒸馏并落盘 `docs/ue_distill/*.md`，禁止凭记忆拍架构。
2. **复杂数学一律复用**：GGX / 球谐 / 八面体编码 / 逆 Z 重构 / SDF / HZB / TAA Clamping / BVH / 位打包等，等价移植 UE 既有实现并注明出处，禁止手搓脆弱近似。
3. **架构师负责设计与验收，执行器负责编码与构建**：架构类上下文不亲自写实现代码、不亲自跑全量构建。
4. **验收必须独立实测**：不轻信执行器自述；必须亲自复核源码走读、边界检查、真机运行与数值。

---

## 三、其它必须遵守的硬红线（摘要，完整版见 `docs/MAHO_ENGINEERING_RED_LINES.md`）

| 编号 | 内容 |
|---|---|
| R1 | `Engine/Core/` 与 `Engine/Runtime/` 零改动 |
| R2 | 五层单向依赖，禁止反向 `#include` |
| R3 | 零跨插件 `.lib` 静态链接（`dumpbin /DEPENDENTS` 核查） |
| R5 | MSVC `/W4` 0 Error / 0 Warning |
| R6 | 严禁 `#pragma warning(disable: ...)` |
| R7 | 5 个构建预设全部通过 |
| R9 | 用 `Type` 不用 `Kind` |
| R10 | UTF-8 无 BOM |
| R11 | 零本机绝对路径入库 |
| R13 | 0 Vulkan Validation Error / Warning |
| R14 | 0 GPU 句柄泄漏 |
| R15 | CTest 长期机制单测 0 failures（`ctest --preset editor-release --output-on-failure`），新机制必须有单测 |
| R19 | 执行器内部禁止 `git commit`，提交走脱敏流程 |
| R20 | UE 5.6 源码语料库永远只读 |
| R21 | **禁止在脏工作树上用 `git restore <path>` / `git checkout -- <path>`**：会用索引或 HEAD 覆盖工作区，丢掉并行会话的未提交工作。撤销暂存只用 `git restore --staged <path>` |
| R22 | Shader 一律放 `Shaders/<VarName>.glsl`（纯 GLSL），由 `maho_embed_shaders` 构建期生成头；`.glsl.h` **不得**进源码树 |

---

## 四、验证靶场

引擎的验证目标只有下列两项，二者都不依赖任何外部引擎转换工程：

### (a) 默认 48-cube 场景 + CTest 长期机制单测 + 五套构建预设

- **基准场景**：默认 48-cube 场景，用于渲染与运行链路的日常回归（`MahoGamePlayer.exe --headless --demo --width=640 --height=360 --frames=30`）。
- **机制单测**：仓库唯一的长期回归入口是 `Tests/`（CTest），必须 **0 failures / 0 skipped**；任何新机制都必须有自己的单测（见 R15）。
  - `ctest --preset editor-release --output-on-failure`
  - `ctest --preset runtime-release --output-on-failure`
  - 用例一进程一个，空套件/空过滤必须以非零退出；新增用例只需要在 `Tests/Private/` 加一个 `.cpp` + 在 `Tests/CMakeLists.txt` 加一行 `maho_add_contract_test`，不另建测试工程。
- **五套构建预设**：`runtime-{debug,release,shipping}` 与 `editor-{debug,release}` 全部真实编译通过、MSVC `/W4` 0 Error / 0 Warning（见 R7）。
- 验收以默认场景、CTest 结果与五套构建为准，不得用一次性截图、临时关卡或私有视角替代。

### (b) 独立仓库 `MahoStudio` 的 DCC 算子管线产出的原生场景包

- 资产侧的唯一入口是**独立仓库 `MahoStudio`** 的 DCC 算子管线；它产出引擎原生场景包，引擎直接消费该原生场景包。
- **Maho 引擎不再直接消费 UE 转换项目**：不再以任何 UE 转换工程的中间产物、导出目录或地图作为验证输入。
- 引擎只对接 DCC 算子管线这**单一资产来源**，因此验证素材的形态与字段以 `MahoStudio` 的原生场景包格式为唯一契约。
