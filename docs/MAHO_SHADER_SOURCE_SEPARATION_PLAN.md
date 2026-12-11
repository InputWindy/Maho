# Shader 源文件分离执行单（方案 B：纯 `.glsl` + 构建期生成 + 运行期组装）

> 前序：[`docs/MAHO_INLINE_GLSL_EXTRACTION_PLAN.md`](MAHO_INLINE_GLSL_EXTRACTION_PLAN.md)（已把 236 字面量搬成 226 个 `.glsl.h`）。
> 红线：[`AGENTS.md`](../AGENTS.md)、[`docs/MAHO_ENGINEERING_RED_LINES.md`](MAHO_ENGINEERING_RED_LINES.md)。

---

## 0. 目标

把 `.glsl.h`（C++ 外壳 + 裸字符串）升级成 **UE 同构的三段式**，但不引入 UBT：

```
① 源码分离   Shaders/<VarName>.glsl        纯 GLSL（首行 #version），可被 glslangValidator/RenderDoc 直接吃
② 构建期打包  CMake 函数 → 生成 <VarName>.glsl.h（按行切块，彻底根治 C2026）
③ 运行期组装  C++ 按变体拼 #define prologue + std::to_string 常量（保持现状）
```

---

## 1. 冻结契约

### 1.1 文件名 == 变量名（**唯一规则**）
- `.glsl` 文件主干名必须**逐字等于**它要生成的 C++ 变量名：
  `Shaders/KVsmCoreGlsl.glsl` → `inline constexpr const char* KVsmCoreGlsl`。
- 不再有 `VsmCore.glsl.h` 这种"短名"。改名一律机械：`<Short>.glsl.h` → `<K...Glsl>.glsl`，变量名从旧文件里读。

### 1.2 `.glsl` 文件内容
- **只有 GLSL**，第一行必须是 `#version 450`（或原有版本行），首尾不得有 C++ 记号（无 `inline`、无 `R"glsl(`）。
- 顶部允许 `//` 注释（原 `.glsl.h` 里那段"这是什么 / 原文件:行号 / UE 出处"注释原样搬进 `.glsl`，因为 GLSL 的 `//` 与 C++ 相同）。
- UTF-8 无 BOM，LF。

### 1.3 生成物
- 生成到 `${CMAKE_CURRENT_BINARY_DIR}/Shaders/<VarName>.glsl.h`。
- 内容：`#pragma once` + `inline constexpr const char* <VarName> = R"GLSL(` + 正文按 **≤8000 字节、在换行处**切块（相邻字面量直接并列，编译器拼接） + `)GLSL";`
- 目标需把 `${CMAKE_CURRENT_BINARY_DIR}` 加入 `PRIVATE` include 路径，这样**原有的 `#include "Shaders/<VarName>.glsl.h"` 一行都不用改**。
- 生成物是 `GENERATED` 且随 `.glsl` 变化重建（改 shader 只重编包含它的 TU，不重编整个插件）。

### 1.4 组合型 shader（`A + R"glsl(...)" + B`）
原 C++ 里的**拼接表达式回到 C++**（一行的定义），各字面量各自成 `.glsl`：

```cpp
// 原 C++ 文件里（替换掉原来的整段声明）
inline const std::string KVsmSamplingGlsl = KVsmCoreGlsl + KVsmSamplingBodyGlsl;
```

即：**C++ 负责组合，`.glsl` 负责文本**。已知组合型约 10 处（VSM 5、WorldFX 2、Samples 1、SurfaceCache 1、RHIDemo 1）。

### 1.5 删除旧文件
迁移后源树里**不得再有** `*.glsl.h`（全部改为生成物）。旧文件用 `git mv` 语义处理：先抽取正文写成 `.glsl`，再删旧 `.glsl.h`。

---

## 2. 分步与归属

| 步骤 | 谁 | 内容 |
|---|---|---|
| **S0 地基（串行）** | 1 个代理 | ① 新建 `cmake/MahoShaderHeader.cmake`（函数 `maho_embed_shaders(TARGET <t>)`）+ 生成脚本；② 在**一个试点插件 `Plugins/VFX`（5 个 shader）**全链打通并 `build/editor` Release 验证 0 error / 0 warning；③ 把函数用法沉淀进本执行单附录 |
| **S1..S5（并行）** | 5 个代理 | 按下面划分把剩余插件全部迁移到同一模式 |
| **验收** | 架构师 | 一次 `build/editor` Release + `MahoSandbox` + 两场景真机 |

### 并行划分（与上一单相同的 5 组）
| 代理 | 范围 | shader 数 |
|---|---|---:|
| **S1** | `Plugins/GPUDriven/**` | 62 |
| **S2** | `Plugins/GameEngine/WorldFX/**`（6 个子插件） | 57 |
| **S3** | `Samples/RHIDemo` + `Samples/Sandbox` + `Projects/{MeshFeature,RenderKit,UIFeature}` | 46 |
| **S4** | `SurfaceCache` / `StreamingCore` / `VoxelSDF` / `Material` / `Render` | 33（VFX 由 S0 做完） |
| **S5** | `VirtualShadowMap` / `VirtualTexture` / `SpatialAccel` | 23 |

---

## 3. 每人的 DoD

1. 负责范围内 `.glsl.h` 全部换成 `<VarName>.glsl`（纯 GLSL），源树 `.glsl.h` 数量 = 0；
2. 每个插件 `CMakeLists.txt` 调用 `maho_embed_shaders(TARGET <t>)`，并把 `${CMAKE_CURRENT_BINARY_DIR}` 加进 `PRIVATE` include；
3. 组合型 shader 的拼接表达式回到 C++（一行），各段为独立 `.glsl`；
4. **禁止编译**（S1..S5 并行）；S0 例外（它必须验证试点）；
5. 不得改 GLSL 正文、不得改调用点、不得改变体逻辑；
6. `.glsl` 与生成的 `.glsl.h` 内容一致（架构师会抽查哈希）。

---

## 4. 验收（架构师）

1. `cmake --preset editor` 配置成功；
2. `build/editor` Release **一次**：0 error / 0 warning；
3. `MahoSandbox` **failures=0**（基线 13416）；
4. 源树 `*.glsl.h` = 0，`*.glsl` ≈ 236；
5. 改一个 `.glsl` 后重编，确认**只有包含它的 TU 重编**（增量生效）；
6. 两场景真机各 25 帧：0 Validation / 0 泄漏。

---

## 附录 A：S0 完成后在此登记 `maho_embed_shaders` 的最终用法（由 S0 填写，S1..S5 照抄）

> S0 已在 `Plugins/VFX`（5 个 shader）全链打通并 `build/editor` Release 验证：**0 error / 0 warning**，
> 5 个 shader 的嵌入字节与旧 C++ 字面量 **逐字节相同**（SHA-256 见 A.7），改一个 `.glsl` 只重编
> 1 个 TU（见 A.6）。下面是冻结的用法与踩坑，S1..S5 全部照抄。

### A.1 函数签名（唯一入口）

```cmake
maho_embed_shaders(
    TARGET  <target>                # 必填：本插件的 target（不是 .Interfaces）
    [TYPE   <c++ type>]             # 选填，默认 "const char*"；见 A.3 怎么选
    [DIRS   <相对目录...>]          # 选填，覆盖默认 glob；目录相对插件根
)
```

生成器文件：`cmake/MahoShaderHeader.cmake`，已在根 `CMakeLists.txt` `include(MahoShaderHeader)` 一次，
**插件侧不需要再 include**。

默认 glob（`DIRS` 不写时）：

```
Private/Shaders/*.glsl
Public/*/Shaders/*.glsl          # Public/<Module>/Shaders/*.glsl
```

结构特殊（如 `Private/<Sub>/Shaders/`）才用 `DIRS`：

```cmake
maho_embed_shaders(TARGET Foo TYPE "const char*" DIRS Private/Glsl Private/Cull/Shaders)
```

它自动做这些事（**不要手写**）：

| 行为 | 说明 |
|---|---|
| 生成 `${CMAKE_CURRENT_BINARY_DIR}/Shaders/<VarName>.glsl.h` | 每个 `.glsl` 一个；`VarName` = 文件主干名 |
| `add_custom_command(OUTPUT ... DEPENDS <该 .glsl> <生成器>)` | 只在该 `.glsl`（或生成器）变新时重跑 |
| `GENERATED` + `HEADER_FILE_ONLY` | 生成物是 header，绝不产生编译单元 |
| `target_sources(<t> PRIVATE <生成物>)` | 挂到插件工程（IDE 可见、可增删） |
| `MahoShaderHeaders_<t>` 驱动 target + `add_dependencies` | 保证 **先** 生成再编译（VS / Ninja 都成立） |
| `target_include_directories(<t> PRIVATE ${CMAKE_CURRENT_BINARY_DIR})` | 幂等；这让 `#include "Shaders/<VarName>.glsl.h"` 原样解析 |
| `Public/` 下的 shader ⇒ 同上路径同时 `INTERFACE` 给 `<t>.Interfaces` | 见 A.4 跨 target |
| 同一 target 内两个 `.glsl` 主干同名 ⇒ `FATAL_ERROR` | 不静默覆盖 |
| 源树还残留 `*.glsl.h` ⇒ `FATAL_ERROR` 并列出 | 见 A.5 第 1 条 |

可覆盖变量（一般不用动）：

```cmake
-DMAHO_PYTHON_EXECUTABLE=<python.exe>   # 默认 find_package(Python3) 自动探测
-DMAHO_SHADER_CHUNK_BYTES=8000          # 单个 C++ 字面量上限；别调大（MSVC C2026 在 16380 字节）
```

### A.2 可直接复制的 CMake 示例（VFX 真实落地版）

```cmake
maho_add_plugin(
	NAME VFX
	TYPE Runtime
	HEADERS
		Public/VFX/IVFX.h
		Public/VFX/VfxGpuPipeline.h
		# shader 源：纯 GLSL，构建期嵌入成 Shaders/<VarName>.glsl.h；这里只为 IDE 分组
		Public/VFX/Shaders/KVfxBitonicSortGlsl.glsl
		Public/VFX/Shaders/KVfxDrawIndirectArgsGlsl.glsl
		Public/VFX/Shaders/KVfxSimulateGlsl.glsl
		Public/VFX/Shaders/KVfxSoftParticleFragmentGlsl.glsl
		Public/VFX/Shaders/KVfxSortKeyGenGlsl.glsl
	SOURCES
		Private/VFXModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)

maho_embed_shaders(TARGET VFX TYPE std::string_view)
```

`HEADERS` 的规则：**旧 `.glsl.h` 条目全部删掉**（源树已无该文件，留着 configure 直接报错），换成
`.glsl` 条目（推荐，纯 IDE 分组；不写也能编，只是看不见）。

### A.3 `TYPE` 怎么选（必须逐插件判，错了必然编不过，但绝不会静默）

```powershell
# 迁移前先看旧头文件声明的是哪种类型
Select-String -Path Plugins\<Plugin> -Include *.glsl.h -Recurse -Pattern "inline constexpr (std::string_view|const char\*)"
```

| 旧声明 / 调用点长相 | 传 `TYPE` |
|---|---|
| 调 `.find` / `.rfind` / `.substr` / `.size`，或进 `std::array<std::string_view, N>`，或 `== std::string_view::npos` | `std::string_view` |
| `A + B` 拼字符串、赋给 `const char*`、传给 `const char*` 形参、`strlen(...)` | `const char*`（默认，不写即可） |

没有"两者通吃"的类型：`const char*` 没有 `.find`，`std::string + std::string_view` 不成立（`std::string`
从 `string_view` 构造是 `explicit`）。所以**按插件整体判**，一个插件的 shader 通常同一种。

VFX 实际是 `std::string_view`：`VfxGpuPipeline.h:377-398, 652-672` 用 `.rfind/.find`，且
`std::array<std::string_view, 4>` 初始化（`:672`）。

### A.4 跨 target：`Public/` 下的 shader 必须让消费方也能解析

`Public/<Module>/Shaders/*.glsl` 是被 **Public 头** include 的（`VfxGpuPipeline.h` → `"Shaders/KVfxSimulateGlsl.glsl.h"`），
所以消费方（`MahoSandbox` 是典型：`#include <VFX/VfxGpuPipeline.h>`）的编译命令行里也必须有
`build/editor/Plugins/VFX`，否则它在自己的 `-I` 列表里找不到 `Shaders/...`。

函数在检测到"至少一个 shader 来自 `Public/`"时会**自动**把该目录 `INTERFACE` 挂到 `<t>.Interfaces` 上
（`VFX.Interfaces`），无需插件侧手写。若某插件确实不需要（Private-only），不会有任何 ACTION。

### A.5 踩坑清单（S1..S5 必读，都是这轮真实踩到的）

1. **源树残留 `.glsl.h` 会静默夺舍**：引号 include 先在"包含它的文件所在目录"找，源树的
   `Public/X/Shaders/Foo.glsl.h` 会赢过 build 树里的生成物，于是你改了 `.glsl` 却毫无效果。
   → 生成器已把这个当 `FATAL_ERROR`（列出文件）；照报错删掉即可。
2. **改名必须同时改 `#include`（唯一允许的 C++ 编辑）**。旧头文件是**短名**：`VfxSimulate.glsl.h` 里声明的是
   `KVfxSimulateGlsl`。契约 1.1 规定"文件名 == 变量名"，所以 `.glsl` 要叫 `KVfxSimulateGlsl.glsl`，生成物就是
   `KVfxSimulateGlsl.glsl.h`，于是 `VfxGpuPipeline.h` 的 5 行 `#include` 从 `"Shaders/VfxSimulate.glsl.h"` 改成
   `"Shaders/KVfxSimulateGlsl.glsl.h"`。**只改路径，不改任何代码**；这是 §1.1 的必然结果（生成器无法从
   文件名推出旧短名，除非为 226 个文件各写一条映射，那更糟）。
3. **旧 `/// @file/@brief/Extracted verbatim...` 注释块不能搬进 `.glsl`**：`#version 450` 必须仍在**第 0 字节**
   ——`VfxGpuPipeline.h:377` 有 `static_assert(KVfxSimulateGlsl.rfind("#version 450", 0) == 0u)`，
   任何前置注释都会让它编译失败。→ 把该注释块（`@brief` + UE 出处）写进**插件 `CMakeLists.txt` 的注释表**，
   照 VFX 的做法。GLSL 正文里本来就有各 kernel 自己的 `//` 说明，别重复。
4. **生成器不得注入换行**：`R"GLSL(` 后面直接接正文，正文 = 文件字节；旧字面量如果是以换行开头（VFX 的
   `KVfxSoftParticleFragmentGlsl` 就是这样，且它是没有 `#version` 的函数片段），`.glsl` 文件也要以空行开头。
   按旧字面量原样抽，不要"顺手 trim"。
5. **生成物里不能有 `#include`**：这些头文件是在 `namespace Maho { ... }` **内部**被 include 的
   （`VfxGpuPipeline.h:83` 开 namespace，343 起 include）。在 namespace 里 include 标准头是雷
   （`<string_view>` 由包含它的头自己提供——迁移前的手写 `.glsl.h` 本来也没有 include，**不要新增依赖边**）。
6. **别用 CMake 的 `file(WRITE)` 生成 header**：Windows 上它把 `\n` 翻成 `\r\n`，而 raw string 里的 CRLF
   会变成字符串内容的一部分 → 哈希与 shader 文本双双破掉。这正是生成器是 Python（按字节写 + 原子
   `os.replace`）的原因，别为了"少一个依赖"改回去。
7. **改名后要清 build 树里的旧生成物**：短名时代的 `build/editor/Plugins/VFX/Shaders/VfxSimulate.glsl.h`
   会留下来，旧 `#include` 仍然能找到它，于是"编过但声明的是另一个变量"，报错是
   `error C2065: KVfxSimulateGlsl: 未声明的标识符`（不是 C1083，极易误判）。→ 改名前后的名字不一致时，
   直接删掉 `build/<preset>/Plugins/<Plugin>/Shaders/` 再编。
8. **CRLF / 无末尾换行 / BOM 都已处理**：生成器把 CRLF 归一成 LF、剥 UTF-8 BOM、保留"无末尾换行"，
   输出恒为 LF（已用 4 组边界样例验证：CRLF、无末尾换行、BOM、单行 20 KB 超长行、空文件）。
   单行超过 8000 字节时会退化为"按 UTF-8 码点边界硬切"，不会切碎中文。
9. **新增 `.glsl` 不用手动 reconfigure**：glob 带 `CONFIGURE_DEPENDS`，构建时会自动重跑 configure
   （日志里那句 `Checking File Globs` 就是它）。生成器脚本本身只在**内容变化**时重写到 build 树，
   所以改别的 `CMakeLists.txt` 触发的 configure **不会**让 226 个 header 全部重生成（否则每次
   configure 都会连带重编所有包含 shader 的 TU）。

### A.6 自检：字节一致 + 增量

**字节一致**（对每个生成物，把相邻字面量拼起来应与 `.glsl` 完全相同）：

```powershell
$py = "python"
$check = @'
import hashlib, os, sys
DELIM = b"GLSL"
src, gen = sys.argv[1], sys.argv[2]
for name in sorted(os.listdir(gen)):
    if not name.endswith(".glsl.h"): continue
    var = name[:-7]
    data = open(os.path.join(gen, name), "rb").read()
    data = data[data.index(b" = ") + 3:]
    out, pos = bytearray(), 0
    while True:
        s = data.find(b'R"' + DELIM + b"(", pos)
        if s < 0: break
        b0 = s + len(b'R"' + DELIM + b"(")
        e = data.index(b")" + DELIM + b'"', b0)
        out += data[b0:e]; pos = e + len(b")" + DELIM + b'"')
    want = open(os.path.join(src, var + ".glsl"), "rb").read().replace(b"\r\n", b"\n")
    ok = hashlib.sha256(out).digest() == hashlib.sha256(want).digest()
    print("%-40s %s" % (var + ".glsl", "OK" if ok else "MISMATCH"))
'@
# 用法：python check.py <源树 Shaders 目录> <build/<preset>/Plugins/<Plugin>/Shaders 目录>
```

**增量**（S0 实测，VFX）：

```
touch / 修改 KVfxSimulateGlsl.glsl
→ 只有 KVfxSimulateGlsl.glsl.h 重新生成（其余 4 个 mtime 不变）
→ 只有 Samples/Sandbox/MahoSandbox.dir/Release/Main.obj 重编（全 build 树仅此一个 .obj）
→ VFX.vcxproj 未重编任何 TU（VFXModule.cpp 不包含该头）
```

### A.7 S0 实测记录（可作为 S1..S5 的对照基线）

| `.glsl` | 字节 | 切块 | SHA-256（生成物拼接 == `.glsl` == 旧 C++ 字面量） |
|---|---:|---:|---|
| `KVfxSimulateGlsl.glsl` | 9440 | 2 | `13d534069717d9c0cf1bb9ca4cca352feb907bfb4166af72dda8d0959757f2b6` |
| `KVfxSortKeyGenGlsl.glsl` | 2974 | 1 | `a724376994ab3283ac2d00e008522d36483faacf7694f3094cafc381ff90e21e` |
| `KVfxBitonicSortGlsl.glsl` | 1541 | 1 | `736fe68ff136cf330b6357ffb637a3bb62e45a3613268e2cdc57dc191e05242c` |
| `KVfxDrawIndirectArgsGlsl.glsl` | 1372 | 1 | `6e83f892c039396b6fa339c330c51d56bdbbc93ae1123cc3a61acf02358f50a0` |
| `KVfxSoftParticleFragmentGlsl.glsl` | 803 | 1 | `23eec148eefad7edf6c2f50d2ad85b83d424d9db6bb966373caf35ca852b52c9` |

构建：`cmake --preset editor` + `cmake --build build\editor --config Release` → **0 error / 0 warning**；
`MahoSandbox.exe` / `VFX.dll` 正常产出（跨 target 解析通过：Sandbox 经 `VFX.Interfaces` 拿到 build 侧路径）。

### A.8 契约偏差（S0 已落地，后续 5 组按此执行，勿再分叉）

1. **§1.3 的 `const char*` 改为"按插件 `TYPE`"，默认仍是 `const char*`**。VFX 必须用 `std::string_view`
   （`A.3` 的两个理由）。除此之外生成物形状与 §1.3 一致。
2. **§1.3 "`#include` 一行都不用改" 在短名文件上不成立**：旧 `.glsl.h` 是短名，`VarName` 是 K 名，
   两者本来就不同（§1.1 的"改名一律机械"就是在说这件事）。落地为：`.glsl` 用 `VarName` 命名，
   `#include` 的**路径部分**跟着改（`A.5` 第 2 条），代码一行不动。S1..S5 请用
   `Select-String -Pattern '#include "Shaders/'` 一次性列全并机械替换。
3. **§1.2 的"顶部原注释搬进 `.glsl`" 与 `#version` 第 0 字节冲突时，以 `#version` 为准**（`A.5` 第 3 条）。
