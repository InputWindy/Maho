# Shader 参数单一真源（CPU ↔ GPU 结构体对齐）

> 本文定义"着色器参数结构体的字段只写一遍"这个目标的**最终形态**与迁移路线。
> 现状记录见 [`MAHO_BASELINE.md`](MAHO_BASELINE.md)；红线见 [`AGENTS.md`](../AGENTS.md)。

---

## 一、问题

一个 UBO 块以前在**三个地方**各写一遍：

1. C++ 结构体（`FGPUDrivenEnvironmentBlock` …）；
2. 字节数常量（`96u + 16u + 48*64u + …`，或 `640u` 这种魔数）；
3. GLSL 块声明（`layout(std140) uniform X { … } inst;`）。

当时唯一的守卫是 `static_assert(sizeof(T) == K…Bytes)` —— **只挡 CPU 内部不一致**，CPU 与 GLSL 之间零校验。
代价已经付过三次：一次运行时 buffer overrun（环境块 +16 字节后定长暂存区越界）、一次 `uBvhMask` 重复声明（字面量被切成两份）、一次 `uLod` 静默错位（`KStreamingFeedbackShader` 声明了 192 B 前缀，漏掉 `uBvh` 行，`uLod` 落在 208 却被读成 192）。

## 二、当前方案（阶段一，已落地）

`.block` 声明式文件 + 构建期生成：

```
Plugins/<P>/Private/Shaders/Blocks/<Name>.block
        │  cmake/MahoUboLayout.cmake  （一次 std140 计算）
        ├──> <build>/…/GeneratedUboLayout/<Name>.generated.h
        │        K<Prefix>Offset_<Field> / Span / BlockBytes   （C++ 侧常量）
        │        K<Prefix>BlockGlsl                            （整段 GLSL，每成员带 layout(offset = N)）
        ├──> C++ 头：逐字段 static_assert(offsetof(T,F) == Offset_F)
        └──> .glsl：手写声明换成一行 //@MAHO_UBO_BLOCK@，assembler 就地替换
```

**保证**：CPU 与 GPU 用的是**同一个 N**，因此即使 std140 计算有偏差，两侧也同偏差，不会互相错位。
**剩余弱点**：字段表仍写两遍（`.block` 一份 + C++ 结构体一份），靠 `offsetof` 断言钉在一起；`struct … external`（定义在宿主层）时甚至连这层断言都只能覆盖布局值、覆盖不到成员清单。

## 三、最终形态（阶段三）：`MAHO_UBO_STRUCT` 宏族

参考 UE 的 `BEGIN_SHADER_PARAMETER_STRUCT` / `SHADER_PARAMETER`，但**额外生成 GLSL**——这是 UE 不做的一步。

```cpp
MAHO_UBO_STRUCT(FVsmBlock, Vsm)          // 块名, 常量前缀
    MAHO_PARAM(vec4,  Params)
    MAHO_PARAM(vec4,  RayParams)
    MAHO_PARAM(vec4,  RayParams2)
    MAHO_PARAM(vec4,  SunDirection)
    MAHO_PARAM(uvec4, LocalShadow, 24)
    MAHO_PARAM_RECORD(VsmProjection, Projections, 65, /*external=*/true)
MAHO_UBO_STRUCT_END()
```

宏展开出三样东西，**同一次求值**：

1. `struct FVsmBlock { … };` —— 结构体本身是生成的，字段不可能写错；
2. `constexpr std::array<FFieldDesc, N> FVsmBlockFields` —— 名字 / 偏移 / span / GLSL 类型；
3. 一个编译期可导出给构建步骤的**字段表**（供生成 GLSL 文本）。

构建期生成器只需**换输入源**：读这张表而不是读 `.block`，std140 计算与 GLSL 文本生成**完全复用**现有实现（`MahoUboLayout` 的 type table 与 emitter 不变）。

### 收益

| 维度 | 阶段一（`.block`） | 阶段三（宏） |
|---|---|---|
| 字段写几遍 | **2** | **1** |
| C++ 结构体能否写错 | 能（靠断言兜） | **不能**（生成） |
| GLSL 能否漂移 | 不能 | 不能 |
| 无 C++ 镜像的块（如 GI 扁平 word 表） | 支持 | **不支持** → 保留 `.block` 作为退路 |
| 每字段注释 | 在 `.block` 与结构体各写一次 | 宏参数旁一次 |

### 迁移代价（为什么不在阶段一就做）

- 需要重写约 30 个案结构体的声明方式；每个字段上方都有工程注释（`// x = count, y = per-bucket capacity…`），搬进宏参数后注释的呈现方式要重新设计；
- 宏展开的结构体在调试器里可读性下降，`offsetof` 断言也要跟着改成读字段表；
- 已有 8 个块跑通了完整验收链路（构建 + 真机 + 负向测试），此时换地基的收益/风险比不划算。

## 四、路线

| 阶段 | 内容 | 判据 |
|---|---|---|
| **一（进行中）** | `.block` + 生成器 + 标记替换；逐插件铺开 | 手写 `layout(std140` = 0；`K…Bytes` 魔数 = 0 |
| **二** | 生成器支持 std430 → SSBO(65)/push constant(44) 两类；构建期 SPIR-V 偏移门禁 | 三类声明全部单源；偏移校验自动化 |
| **三** | `MAHO_UBO_STRUCT` 宏族 + 生成器换输入源；老块按插件逐步迁移 | 字段表只存在一份 |
| **四** | 顶点输入布局（`layout(location) in` ↔ C++ 顶点结构体）、描述符绑定号推导 | 无手写绑定号 |

**最终判据（任一条成立即通过）**：改任何 GPU 结构体的字段 → **构建期报错**，或**构建期自动同步**。不存在第三种结果。

## 五、不可妥协的几条

1. **解析必须失败即错**：未知类型 / 未知行 / 重名字段 → `FATAL_ERROR`，绝不"跳过"或"猜默认值"。
2. **不做模糊定位**：块声明的拼接位置只由唯一标记（`//@MAHO_UBO_BLOCK@`）确定，标记缺失或多于一个都 fatal。
3. **不切分 `.glsl`**：曾经把字面量切成 head/tail，结果 tail 变成整段副本、18 次 GLSL 编译失败。
4. **std140/std430 只实现一次**：C++ 侧与 GLSL 侧必须共用同一份计算，不允许各写一套。
5. **生成物不进源码树**：`*.generated.h` 只落 `${CMAKE_CURRENT_BINARY_DIR}`，源码树里残留即 fatal（引号 include 会静默夺舍）。