# Maho — M4 Step 4.1.5 执行文档（顶点数据流 + 顶点工厂 `IVertexFactory` + SoA `FStaticMeshAsset` 改造）

> **目标**：彻底移除 `IRender.h` 中硬编码的单流 `FStaticMeshVertex` 与 `FStaticMeshBuffers`，升级为 UE 风格的 **多流 `FMeshGeometry` + 可扩展顶点工厂 `IVertexFactory`（内置 `FLocalVertexFactory`）**，并同步把 CPU 侧 `FStaticMeshAsset` 与 `.masset` 升级为 **SoA 分流格式（`Positions` / `Normals` / `Tangents` / `UV0`）**，让 Assimp 算出的 `Tangent` 全链路直通 GPU 顶点流！

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **`Asset.dll` 继续保持纯 CPU、零 RHI/Render、零三方头泄露**；
3. **纯值句柄 / 零跨插件 `.lib` 导入**（`FMeshGeometry` 全部由 8 字节 `FRHIBufferHandle` 组成，零跨 DLL 裸指针 `delete`；`dumpbin /DEPENDENTS` 核查）；
4. **Desktop 1.3 + Mobile 1.1 双档同步通过**（`FLocalVertexFactory` 在两档上零 Validation Error / Warning）；
5. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Plugins/GameEngine/Render/Public/Render/VertexFactory.h`（多流几何描述 `EVertexAttributeType` / `FVertexStream` / `FVertexStreamElement` / `FMeshGeometry` / `FVertexStreamUploadDesc` / `FMeshGeometryUploadDesc` + 顶点工厂抽象 `EVertexFactoryPassType` / `FVertexInputLayout` / `IVertexFactory` + 内置工厂标识 `FLocalVertexFactoryTag`）
2. `Plugins/GameEngine/Render/Private/LocalVertexFactory.h` & `.cpp`（`Render.dll` 内置 `FLocalVertexFactory`：支持 `Default`（Position/Normal/UV0/可选Tangent）与 `PositionOnly`（仅 Position 流，深度/阴影零多余带宽））

### 修改文件
1. `Plugins/GameEngine/Asset/Public/Asset/StandardAssets.h`：
   - 将 `FStaticMeshAsset` 升级为 **SoA 多流结构**：
     - `std::vector<FVec3> Positions;`（必填）
     - `std::vector<FVec3> Normals;`（可选，非空时须与 `Positions.size()` 相等）
     - `std::vector<FVec4> Tangents;`（可选，xyz + handedness w，保留 Assimp 切线！）
     - `std::vector<FVec2> UV0;`（可选）
     - `std::vector<std::uint32_t> Indices;`（必填）
     - 保留 `BoundsMin`, `BoundsMax`, `DefaultMaterialGuid`；
   - 更新 `ComputeMeshBounds`、`TAssetCodec<FStaticMeshAsset>`（`.masset` 载荷改为版本化 SoA 块：`MeshPayloadVersion(u32)=2` + 各流计数 + 直接连续写入各数组字节 + Indices + AABB + DefaultMaterialGuid；OBJ 编解码适配 SoA 数组）、`MakePyramidMeshAsset()`；
   - 移除旧的 `FMeshVertexData`（或如无其他引用彻底清理干净）。
2. `Plugins/Editor/AssimpImporter/Private/AssimpImporterModule.cpp`：
   - `aiMesh` 导入直接填充 `FStaticMeshAsset` 的 `Positions` / `Normals` / **`Tangents`（由 `mTangents` + `mBitangents` 计算 handedness `w = (N × T · B < 0) ? -1.0f : 1.0f`！）** / `UV0` / `Indices`，不再把切线丢弃！
3. `Plugins/GameEngine/Render/CMakeLists.txt`：接入 `Public/Render/VertexFactory.h` 与 `Private/LocalVertexFactory.cpp`。
4. `Plugins/GameEngine/Render/Public/Render/IRender.h`：
   - `#include <Render/VertexFactory.h>`；
   - **删除**硬编码的 `FStaticMeshVertex` 与 `FStaticMeshBuffers`；
   - 在 `IRenderService` 中替换为通用多流与顶点工厂接口：
     - `virtual std::uint32_t UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc) = 0;`
     - `[[nodiscard]] virtual FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept = 0;`
     - `virtual bool RegisterVertexFactory(IVertexFactory* Factory) = 0;`
     - `virtual bool UnregisterVertexFactory(IVertexFactory* Factory) = 0;`
     - `[[nodiscard]] virtual const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept = 0;`
     - `[[nodiscard]] virtual const IVertexFactory* GetDefaultVertexFactory() const noexcept = 0;`（返回内置 `FLocalVertexFactory`）
     - `[[nodiscard]] virtual std::size_t GetVertexFactoryCount() const noexcept = 0;`
5. `Plugins/GameEngine/Render/Private/BuiltinMeshes.h` & `.cpp`：
   - `FBuiltinMeshData` 改为 SoA（`Positions` / `Normals` / `Tangents` / `UV0` / `Indices`），为 Cube / Plane / Sphere 生成精确切线 `FVec4(T, handedness)`，上传为 **2 条独立 GPU 流**：
     - **Stream 0**：`Position`（`FVec3`，Stride = 12B — `PositionOnly` 深度/阴影 Pass 只需绑这一根！）
     - **Stream 1**：`Normal + Tangent + UV0`（或全 SoA 4 条流：`Stream 0 = Position(12B)`、`Stream 1 = Normal(12B)`、`Stream 2 = Tangent(16B)`、`Stream 3 = UV0(8B)` —— **推荐全 SoA 独立流！**因为 `FStaticMeshAsset` 已经是 SoA，每条流零 CPU 重排直接 `UploadBuffer`，且可选流不存在时只需跳过不建 Buffer！）。
6. `Plugins/GameEngine/Render/Private/RenderModule.cpp`：
   - 初始化时注册内置 `FLocalVertexFactory`；
   - `UploadMeshGeometry` 为 `Desc.Streams` 中每个有效流创建 `GpuOnly` `Vertex | TransferDst` Buffer 并上传，加上 IndexBuffer，打包为 `FMeshGeometry` 存入 `Meshes` 表；`Shutdown` 遍历销毁所有流 Buffer 与 IndexBuffer；
   - `ResolveMeshAsset(FAssetHandle)` 直接把 SoA 的 `FStaticMeshAsset` 各非空数组零拷贝包装成 `FMeshGeometryUploadDesc`（Position → Stream 0，Normal → Stream 1，Tangent → Stream 2，UV0 → Stream 3）调 `UploadMeshGeometry`！
7. `Plugins/GameEngine/MeshFeature/Private/MeshFeatureModule.cpp`：
   - **彻底移除手写 `VertexBindings[]` / `VertexAttributes[]` 和硬编码 `BindVertexBuffer(0, ...)`**！
   - `InitializeResources` 通过 `Render->GetDefaultVertexFactory()`（即 `FLocalVertexFactory`）和代表性几何体（如内置 Cube `Render->GetMeshGeometry(0)`）调用 `VertexFactory->BuildInputLayout(SampleGeom, EVertexFactoryPassType::Default, Layout)` 生成 `PipelineDesc.VertexBindings` / `VertexAttributes`；
   - 渲染循环中调用 `VertexFactory->BindStreams(Commands, Geometry, EVertexFactoryPassType::Default)` 绑定全部流与索引缓冲；
   - Vertex Shader 可保留 `location=0 Position`、`location=1 Normal`、`location=2 UV0`（若 `FLocalVertexFactory` 仅把 shader 消费的流绑定为 location 0/1/2，或者把 `Tangent` 设为 location 3 并让 shader 轻量读取/保持零 `Shader-OutputNotConsumed` Validation Warning！**强烈注意：Vulkan Validation Layer 会对顶点输入声明了但 VS 未使用的 location 报 warning，所以 `FLocalVertexFactory` 的 `Default` 布局应与 VS 的 `in` location 1:1 严格对齐——例如：VS 声明 `location 0: Pos, location 1: Normal, location 2: UV0, location 3: Tangent`，并在 VS/FS 中使用或保留 0 Warning，或者把 `EVertexFactoryPassType` 设为 `Default`（0:Pos, 1:Normal, 2:UV0）、`DefaultWithTangent`（0:Pos, 1:Normal, 2:UV0, 3:Tangent）、`PositionOnly`（0:Pos）！** 下面第 2 节给出了最干净的方案）。
8. `Samples/Sandbox/Private/Main.cpp`、`Samples/Scene3DDemo/Private/Main.cpp`、`Samples/EditorApp/Private/Main.cpp`：
   - 适配 SoA `FStaticMeshAsset`；
   - 新增顶点流与顶点工厂专项验证（见第 3 节）；
9. `docs/M4_HANDOFF.md`：追加 Step 4.1.5 交付报告。

---

## 2. 顶点流与顶点工厂精确设计

### 2.1 `Public/Render/VertexFactory.h`

```cpp
enum class EVertexAttributeType : std::uint8_t
{
	Position    = 0, ///< Float3 (12 B)
	Normal      = 1, ///< Float3 (12 B)
	Tangent     = 2, ///< Float4 (16 B: xyz = tangent, w = handedness +/-1)
	UV0         = 3, ///< Float2 (8 B)
	UV1         = 4, ///< Float2 (8 B)
	Color       = 5, ///< Float4 (16 B)
	BoneIndices = 6, ///< UInt32 / packed (for future skinning factory)
	BoneWeights = 7, ///< Float4 (for future skinning factory)
	Instance0   = 8, ///< Per-instance custom stream 0
};

struct FVertexStream
{
	FRHIBufferHandle Buffer{};
	std::uint64_t    Offset       = 0;
	std::uint32_t    Stride       = 0;
	bool             bPerInstance = false;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Buffer.IsValid() && Stride > 0;
	}
};

struct FVertexStreamElement
{
	EVertexAttributeType AttributeType = EVertexAttributeType::Position;
	std::uint32_t        StreamIndex   = 0;
	ERHIVertexFormat     Format        = ERHIVertexFormat::Float3;
	std::uint32_t        Offset        = 0;
};

struct FMeshGeometry
{
	static constexpr std::size_t KMaxStreams  = 8;
	static constexpr std::size_t KMaxElements = 12;

	std::array<FVertexStream, KMaxStreams>         Streams{};
	std::uint32_t                                  StreamCount  = 0;
	std::array<FVertexStreamElement, KMaxElements> Elements{};
	std::uint32_t                                  ElementCount = 0;

	FRHIBufferHandle IndexBuffer{};
	std::uint32_t    IndexCount  = 0;
	std::uint32_t    VertexCount = 0;
	bool             bIndex32    = true;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return StreamCount > 0 && ElementCount > 0 && IndexBuffer.IsValid() && IndexCount > 0 && VertexCount > 0;
	}

	[[nodiscard]] const FVertexStreamElement* FindElement(EVertexAttributeType Type) const noexcept
	{
		for (std::uint32_t I = 0; I < ElementCount && I < KMaxElements; ++I)
		{
			if (Elements[I].AttributeType == Type)
			{
				return &Elements[I];
			}
		}
		return nullptr;
	}
};

struct FVertexStreamUploadDesc
{
	std::span<const std::byte> Data;
	std::uint32_t              Stride       = 0;
	bool                       bPerInstance = false;
};

struct FMeshGeometryUploadDesc
{
	std::span<const FVertexStreamUploadDesc> Streams;
	std::span<const FVertexStreamElement>    Elements;
	std::span<const std::uint32_t>           Indices;
	std::uint32_t                            VertexCount = 0;
	std::string_view                         DebugName;
};
```

### 2.2 `IVertexFactory` 与内置 `FLocalVertexFactory`

```cpp
enum class EVertexFactoryPassType : std::uint8_t
{
	Default      = 0, ///< Position(loc0) + Normal(loc1) + UV0(loc2) + Tangent(loc3)
	PositionOnly = 1, ///< Position(loc0) ONLY (Depth Prepass / Shadow Map)
};

struct FVertexInputLayout
{
	std::vector<FRHIVertexBinding>   Bindings;
	std::vector<FRHIVertexAttribute> Attributes;
};

/// @brief 稳定类型标识，用于 FindVertexFactory(TypeToken<FLocalVertexFactoryTag>())
struct FLocalVertexFactoryTag {};

class IVertexFactory
{
public:
	virtual ~IVertexFactory() = default;

	[[nodiscard]] virtual const void*      GetTypeId() const noexcept = 0;
	[[nodiscard]] virtual std::string_view GetName() const noexcept   = 0;

	[[nodiscard]] virtual bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const noexcept = 0;

	[[nodiscard]] virtual bool BuildInputLayout(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const = 0;

	virtual bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const = 0;
};
```

- **内置 `FLocalVertexFactory` 绑定规则（零冗余绑定 + 零 Validation Warning）**：
  - **`PositionOnly` 模式**：只查 `Position` 元素，生成 **1 个 Binding (`Binding=0`, `Stride=PosStream.Stride`)** 与 **1 个 Attribute (`Location=0`)**；`BindStreams` 只调 1 次 `BindVertexBuffer(0, PosStream.Buffer, PosStream.Offset)` + `BindIndexBuffer`！
  - **`Default` 模式**：依次查找 `Position(loc 0)`、`Normal(loc 1)`、`UV0(loc 2)`、`Tangent(loc 3)`（对于缺 `Tangent` 的极简自定义网格，提供 1 条安全回退或由 `ResolveMeshAsset` / `BuiltinMeshes` 自动补齐正交默认切线 `{1, 0, 0, 1}`，确保所有标准网格 100% 满足 `Default` 4 流契约！）；
  - 去重相同 `StreamIndex`（兼容未来交错流 + 当前 SoA 独立流！），映射到紧凑的 `RHI Binding 0..N-1`，`BindStreams` 按完全相同的紧凑顺序调 `Commands.BindVertexBuffer(BindingSlot, ...)` + `Commands.BindIndexBuffer(...)`；
  - `MeshFeature` 的 Vertex Shader 声明：
    - `location=0 in vec3 InPosition`
    - `location=1 in vec3 InNormal`
    - `location=2 in vec2 InUV`
    - `location=3 in vec4 InTangent`
    - 在 VS 中把 `InTangent.xyz` 变换到世界空间传出（或参与法线/高光微调）以确保 4 个顶点输入全部被消费，**彻底 0 `Shader-OutputNotConsumed` Validation Warning**！

---

## 3. 验收要求（全部本机实测）

1. **`MahoEditorApp` & `MahoScene3DDemo` 端到端验证**：
   - 验证 `Render->GetDefaultVertexFactory() != nullptr` 且 `Render->FindVertexFactory(TypeToken<FLocalVertexFactoryTag>()) == Render->GetDefaultVertexFactory()`；
   - 验证内置网格 `GetMeshGeometry(0)` 具备多流（`StreamCount == 4`：Position / Normal / Tangent / UV0 各自独立 GPU 流）；
   - 验证 `FLocalVertexFactory::BuildInputLayout(..., PositionOnly)` 精确产生 **1 个 Binding、1 个 Attribute（`Location=0`, `Stride=12`）**，而 `Default` 产生 **4 个 Binding、4 个 Attribute（`Location 0..3`）**；
   - 验证注册并注销一个**外部自定义 `IVertexFactory`**（如 `FTestCustomVertexFactory`：`RegisterVertexFactory` → `FindVertexFactory` 命中 → `GetVertexFactoryCount() == 2` → `UnregisterVertexFactory` → 回到 `1`）；
   - 验证 `AssimpImporter` 导入 `.gltf` 生成的 `SM_*.masset` 保留了非空且合法单位长度的 `Tangents` 数组，并经 `Render->ResolveMeshAsset` 上传为 4 流 `FMeshGeometry` 真实参与 3D 渲染；
2. **`MahoSandbox` 适配与验收**：
   - 适配 SoA `FStaticMeshAsset`（验证 `.masset` v2 编码/解码 + OBJ 编码/解码 + `Tangents` 字段持久化往返精确一致）；
3. **全 5 矩阵编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
4. **全量真机实测（0 Failures / 0 Validation Error / 0 Validation Warning）**：
   - `MahoEditorApp`（`editor/Debug` Desktop & Mobile + `editor/Release` Desktop + Headless，全开 `--test-assets --test-panels --test-hotreload --test-resize --test-menu`）；
   - `MahoScene3DDemo`（`runtime/Debug` Desktop & Mobile + `runtime/Shipping` Mobile）；
   - `MahoSandbox`（5 矩阵全跑）；
   - `MahoRHIDemo` & `MahoWindowDemo`；
5. **红线核查**：`Engine/Core/` 与 `Engine/Runtime/` 零改动；全仓 `FStaticMeshVertex` 与 `FStaticMeshBuffers` 已彻底清除；PE 导入表零跨插件 `.lib` 导入；更新 `docs/M4_HANDOFF.md` 追加 Step 4.1.5 交付报告。
