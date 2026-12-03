# Maho — M2 第一阶段（Step 2.1）执行文档

> **目标读者**：新开窗口的 AI / 开发者。按本文档逐项落地即可一次性高质量完成 **Step 2.1：纯接口层冻结（`IMath.h` / `IWorld.h` / `ISceneMirror.h` / `IRHI.h` / `IRender.h`）+ `World.dll` 匿名插件 + 沙盒端到端验收**。  
> **前置上下文**：M0 + M1 已全矩阵通过，总览参见 `docs/M2_HANDOFF.md` 与 `README.md`。  
> **本阶段不做**：不实现 `RHI.dll`（Step 2.2）、不实现 `Render.dll` / `MeshFeature.dll` / `Scene3DDemo`（Step 2.3）。本阶段只冻结全部 5 个接口头，并完整实现与验收 `World.dll`。

---

## 0. 本阶段必须死守的硬性约束

1. **命名与代码风格**：
   - 与现有 `Maho` 保持一致：`namespace Maho`，类型前缀 `F`/`I`/`E`/`T`，常量 `K...`，布尔前缀 `b...`，缩进使用 Tab，头注释使用 Doxygen `/// @file` / `/// @brief`。
   - **语义词汇规则（严格）**：表示“类别/种类”的字段、枚举、参数一律用 **`Type`**，绝不用 `Kind`。
   - **零编译警告（MSVC `/W4 /permissive- /Zc:preprocessor /utf-8`）**：不得出现未引用形参、隐式截断、`#pragma` 屏蔽告警偷懒等情况。
2. **模块与依赖红线**：
   - `Engine/Interfaces/Public/Interfaces/` 下的 5 个新头**绝对零第三方依赖**（严禁 `#include <vulkan/vulkan.h>`、`Windows.h`、GLM 等）。
   - `MahoCore` **不修改、不加任何三方依赖**。
   - `World.dll` 只依赖 `MahoInterfaces`（编译期）和 `{ "Log", nullptr }`（运行期模块依赖，**零 `Platform` / 零 `RHI` / 零 `Render` 依赖**），保证 CLI / Headless / 服务端环境均可运行。
   - 严禁“大 Graph 套小 Graph”：`World.dll` **不得**持有自己的 `FTaskGraph` 或 `FWorkerPool`，所有每帧系统任务一律扁平注册到外部传入的 `FTaskSystem&`。
   - 严禁引入 `Delegate` / `TMulticastEvent`：World 与 Render 之间通过 `std::shared_ptr<const FRenderSceneSnapshot>` 原子快照通道解耦。
3. **老引擎踩坑免疫（必须在接口层直接钉死）**：
   - **拷贝区域结构体不得继承尺寸的 `{1,1,1}` 默认值**：`FRHIExtent3D` 可默认 `{1, 1, 1}`，但 `FRHITextureCopyRegion::Extent` **必须显式默认 `{0, 0, 0}`**（`0` 代表整张 mip），并在注释中明确写明。
   - **投影纵横比（Aspect Ratio）归 Render，不归 World**：`FCameraComponent` 与 `FRenderCamera` **不得包含 `Aspect`** 字段，只存位姿 / `ViewMatrix` + `FovYRadians` + `NearZ` + `FarZ`。
   - **所有 RHI GPU 资源使用值语义句柄 `{ Index, Generation }`**，绝不跨 DLL 传可 `delete` 的裸指针。
   - **Shipping 构建（`MAHO_BUILD_SHIPPING == 1`, `MAHO_DO_CHECK == 0`, `MAHO_WITH_LOGGING == 0`）必须零警告编译且全部测试通过**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Engine/Interfaces/Public/Interfaces/IMath.h`
2. `Engine/Interfaces/Public/Interfaces/ISceneMirror.h`
3. `Engine/Interfaces/Public/Interfaces/IWorld.h`
4. `Engine/Interfaces/Public/Interfaces/IRHI.h`
5. `Engine/Interfaces/Public/Interfaces/IRender.h`
6. `Engine/Plugins/World/CMakeLists.txt`
7. `Engine/Plugins/World/Private/WorldModule.cpp`

### 修改文件
1. `CMakeLists.txt`：接入 `add_subdirectory(Engine/Plugins/World)`。
2. `Samples/Sandbox/CMakeLists.txt`：
   - `add_dependencies(MahoSandbox SandboxPlugin Log World)`（仅构建顺序依赖，**禁止**把 `World` / `Log` 放进 `target_link_libraries`！）；
   - `target_link_libraries(MahoSandbox PRIVATE MahoCore MahoInterfaces)`（引入接口头文件目录）。
3. `Samples/Sandbox/Private/Main.cpp`：新增 Step 2.1 专项验收测试组（数学库 + 1000 实体 SoA `ParallelFor` + 动态增删实体代次复用 + `FRenderSceneSnapshot` 不可变快照发布与热卸载）。

---

## 2. 接口层详细设计规范（精确到类型、字段、语义）

> 下面 5 个头文件一旦落盘，就是 Step 2.2（`RHI.dll`）与 Step 2.3（`Render.dll` / `MeshFeature.dll` / `Scene3DDemo`）的直接契约，务必一次写规范、避免后续返工。

### 2.1 `Engine/Interfaces/Public/Interfaces/IMath.h`

极简自包含 C++20 数学头（零 GLM、约 200~320 行），约定如下：
- **坐标系约定（Vulkan 友好、右手系、列主序）**：
  - 世界坐标：右手坐标系，`+X` 右、`+Y` 上、`-Z` 前（相机默认朝 `-Z` 看）；
  - 裁剪空间深度：`[0, 1]`（Vulkan NDC）；
  - `Perspective` 默认翻转 Y 轴（`M[1][1] = -f`），直接匹配 Vulkan NDC `Y` 向下；
  - `FMat4` 按**列主序（column-major）**存储 `float M[16]`（列 `c` 行 `r` 位于 `M[c * 4 + r]`），可直接 `memcpy` 进 GLSL `mat4` / PushConstants / UBO，无需转置。
- **必须提供的类型与函数**：
  - 常量：`KPi = 3.14159265358979323846f`、`KTwoPi`、`KDegToRad`、`KRadToDeg`、`KMathEpsilon = 1e-6f`；
  - `FVec2 { float X = 0.0f, Y = 0.0f; }`：加减、标量乘除、`Dot`、`LengthSq`、`Length`、`Normalized`；
  - `FVec3 { float X = 0.0f, Y = 0.0f, Z = 0.0f; }`：加减、一元负号、标量乘除、`Dot`、`Cross`、`LengthSq`、`Length`、`Normalized`（零向量安全返回 `{0,0,0}`）；
  - `FVec4 { float X = 0.0f, Y = 0.0f, Z = 0.0f, W = 1.0f; }`：构造 `(FVec3, float W)`、加减、标量乘、`Dot`；
  - `FQuat { float X = 0.0f, Y = 0.0f, Z = 0.0f, W = 1.0f; }`：`Identity()`、`FromAxisAngle(FVec3 Axis, float AngleRad)`、`FromEulerXYZ(FVec3 EulerRad)`、`Normalized()`、四元数乘法 `operator*`、`RotateVector(FVec3)`、`ToMat4()`；
  - `FMat4 { float M[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 }; }`：
    - `static constexpr FMat4 Identity() noexcept`；
    - `float& At(int Col, int Row)` / `float At(int Col, int Row) const`；
    - `FMat4 operator*(const FMat4& Rhs) const noexcept`、`FVec4 operator*(const FVec4& V) const noexcept`；
    - `static FMat4 Translation(FVec3 T)`；
    - `static FMat4 Scale(FVec3 S)`；
    - `static FMat4 RotationX(float Rad)` / `RotationY(float Rad)` / `RotationZ(float Rad)`；
    - `static FMat4 MakeTRS(FVec3 Position, FVec3 EulerRad, FVec3 Scale)`（约定 `T * Rz * Ry * Rx * S`，与 `FTransform::ToMatrix()` 一致）；
    - `static FMat4 MakeTRS(FVec3 Position, FQuat Rotation, FVec3 Scale)`；
    - `static FMat4 LookAt(FVec3 Eye, FVec3 Target, FVec3 Up)`（右手 LookAt）；
    - `static FMat4 Perspective(float FovYRadians, float Aspect, float NearZ, float FarZ)`（右手 Vulkan `[0,1]` 深度、Y 翻转；当 `Aspect <= 0` 或 `NearZ <= 0` 时做安全防御）。
  - `FTransform`：
    - 字段：`FVec3 Position{0,0,0}`、`FVec3 RotationEuler{0,0,0}`（弧度，XYZ）、`FVec3 Scale{1,1,1}`；
    - 方法：`FMat4 ToMatrix() const noexcept { return FMat4::MakeTRS(Position, RotationEuler, Scale); }`。
  - `static_assert(std::is_trivially_copyable_v<FVec3> && sizeof(FMat4) == 64);`。

---

### 2.2 `Engine/Interfaces/Public/Interfaces/ISceneMirror.h`

Game（`World`）→ Render（`Render` / `MeshFeature`）的单向不可变快照通道。

- **数据结构**：
  ```cpp
  struct FRenderPrimitive
  {
      FMat4         ObjectMatrix = FMat4::Identity(); // 64B，已在 World 侧预计算好
      FVec4         BaseColor    = { 1.0f, 1.0f, 1.0f, 1.0f };
      std::uint32_t MeshId       = 0;                 // 0 = Cube（由 Render 侧内置网格映射）
      std::uint32_t EntityIndex  = 0;                 // 调试/拾取标识
      std::uint32_t Flags        = 0;
      std::uint32_t Padding      = 0;
  };
  static_assert(std::is_trivially_copyable_v<FRenderPrimitive>);

  struct FRenderCamera
  {
      FMat4 ViewMatrix  = FMat4::Identity();
      FVec3 Position    = { 0.0f, 0.0f, 5.0f };
      float FovYRadians = 60.0f * KDegToRad;
      float NearZ       = 0.1f;
      float FarZ        = 500.0f;
      // 注意：严禁放 Aspect！Aspect 属于 Render 目标 RT 侧。
  };
  static_assert(std::is_trivially_copyable_v<FRenderCamera>);

  struct FRenderSceneSnapshot
  {
      std::uint64_t                 FrameNumber = 0;
      FRenderCamera                 Camera{};
      std::vector<FRenderPrimitive> Primitives;
  };
  ```
- **账本排序特化（可选配合 `TRead`/`TWrite` 使用）**：
  ```cpp
  template <>
  struct TAccessOrdering<FRenderSceneSnapshot, void>
  {
      static constexpr EAccessOrdering Value = EAccessOrdering::Snapshot;
  };
  ```
- **通道服务接口 `ISceneMirror`**（可由 `World.dll` 同时注册实现，或由 `IWorld` 兼任并在 `Startup` 时同时 `Services.Register<ISceneMirror>(this)`，这样 `MeshFeature` 即使只查 `GetSceneMirror()` 也能完全解耦 ECS 细节！）：
  ```cpp
  class ISceneMirror
  {
  public:
      virtual ~ISceneMirror() = default;

      /// @brief 原子发布一份不可变场景快照（所有权以 shared_ptr<const> 移交，发布后绝不修改）。
      virtual void PublishSnapshot(std::shared_ptr<const FRenderSceneSnapshot> Snapshot) = 0;

      /// @brief 线程安全无锁读取当前最新不可变场景快照（无数据时返回 nullptr）。
      [[nodiscard]] virtual std::shared_ptr<const FRenderSceneSnapshot> AcquireLatestSnapshot() const noexcept = 0;
  };

  [[nodiscard]] inline ISceneMirror* GetSceneMirror() noexcept
  {
      return GetService<ISceneMirror>();
  }
  ```
  > **注意线程安全细节**：MSVC C++20 `std::atomic<std::shared_ptr<const T>>` 已支持，若担心不同 STL 版本锁开销，可用小自旋/互斥锁或 `std::atomic<std::shared_ptr<const FRenderSceneSnapshot>>` 封装；务必保证跨线程并发 `PublishSnapshot` / `AcquireLatestSnapshot` 完全无数据竞争（0 race）。

---

### 2.3 `Engine/Interfaces/Public/Interfaces/IWorld.h`

纯接口定义 ECS 实体句柄、基础组件、SoA 只读/可写视图（可直接传 `B.ReadSpan(...)` / `B.WriteSpan(...)`）、系统扩展点与 `IWorld` 服务。

- **实体句柄 `FEntity`**：
  ```cpp
  struct FEntity
  {
      std::uint32_t Index      = 0;
      std::uint32_t Generation = 0; // 0 == 无效句柄

      [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
      [[nodiscard]] constexpr bool operator==(const FEntity&) const noexcept = default;
      [[nodiscard]] constexpr bool operator!=(const FEntity&) const noexcept = default;
  };
  inline constexpr FEntity KInvalidEntity{};
  ```
- **基础组件（全部 POD / trivially copyable，便于连续数组和 SIMD/ParallelFor）**：
  ```cpp
  enum class EBuiltinMesh : std::uint32_t
  {
      Cube   = 0,
      Plane  = 1,
      Sphere = 2,
  };

  struct FTransformComponent
  {
      FVec3 Position      = { 0.0f, 0.0f, 0.0f };
      FVec3 RotationEuler = { 0.0f, 0.0f, 0.0f }; // 弧度
      FVec3 Scale         = { 1.0f, 1.0f, 1.0f };
  };

  struct FVelocityComponent
  {
      FVec3 LinearVelocity  = { 0.0f, 0.0f, 0.0f }; // 单位/秒
      FVec3 AngularVelocity = { 0.0f, 0.0f, 0.0f }; // 弧度/秒
  };

  struct FMeshRenderComponent
  {
      std::uint32_t MeshId   = static_cast<std::uint32_t>(EBuiltinMesh::Cube);
      FVec4         BaseColor = { 1.0f, 1.0f, 1.0f, 1.0f };
      bool          bVisible = true;
  };

  struct FCameraComponent
  {
      FVec3 Target      = { 0.0f, 0.0f, 0.0f };
      FVec3 Up          = { 0.0f, 1.0f, 0.0f };
      float FovYRadians = 60.0f * KDegToRad;
      float NearZ       = 0.1f;
      float FarZ        = 500.0f;
      bool  bPrimary    = true;
  };
  ```
- **系统扩展接口 `IWorldSystem`**：
  ```cpp
  class IWorld;

  class IWorldSystem
  {
  public:
      virtual ~IWorldSystem() = default;

      /// @brief 系统唯一名（用于调试/Trace 和重复注册检测）。
      [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

      /// @brief 扁平向宿主 `FTaskSystem` 贡献本帧任务（通过 `B.ReadSpan` / `B.WriteSpan` 自动接入账本）。
      virtual void RegisterTasks(FTaskSystem& System, IWorld& World, const FFrameAdvance& Adv, double Dt) = 0;
  };
  ```
- **核心服务接口 `IWorld`**（关键设计：**暴露连续 `std::span` 供 `ParallelFor` + `TWriteSpan`/`TReadSpan` 零拷贝并行访问**）：
  - **实体生命周期（在帧间安全点调用，即 `BuildFrame` 之前、上一帧/当前槽安全时）**：
    - `virtual FEntity CreateEntity() = 0;`
    - `virtual bool DestroyEntity(FEntity Entity) = 0;`
    - `[[nodiscard]] virtual bool IsAlive(FEntity Entity) const noexcept = 0;`
    - `[[nodiscard]] virtual std::size_t GetEntityCount() const noexcept = 0;`
    - `virtual void Clear() = 0;`（清空所有实体与组件，保留注册的系统）
  - **组件增删查改（针对 4 种内置核心组件，保持 ABI 干净，不跨 DLL 暴露模板容器）**：
    - `Transform`：`AddTransform(Entity, Val)` / `RemoveTransform(Entity)` / `HasTransform(Entity)` / `GetTransform(Entity)`（返回指针，无则 `nullptr`）
    - `Velocity`：`AddVelocity` / `RemoveVelocity` / `HasVelocity` / `GetVelocity`
    - `MeshRender`：`AddMeshRender` / `RemoveMeshRender` / `HasMeshRender` / `GetMeshRender`
    - `Camera`：`AddCamera` / `RemoveCamera` / `HasCamera` / `GetCamera`
  - **SoA 连续组件池视图（供 `FTaskSystem::ParallelFor` + `B.ReadSpan`/`B.WriteSpan` 直接切片！）**：
    - 重点：为让 `Velocity` 更新 `Transform` 时也能零查表 O(1) 并行，每个组件池（Dense Sparse-Set 结构）提供：
      - `GetTransforms()` → `std::span<FTransformComponent>` + `GetTransformEntities()` → `std::span<const FEntity>`；
      - `GetVelocities()` → `std::span<FVelocityComponent>` + `GetVelocityEntities()` → `std::span<const FEntity>`；
      - `GetMeshRenders()` → `std::span<FMeshRenderComponent>` + `GetMeshRenderEntities()` → `std::span<const FEntity>`；
      - `GetCameras()` → `std::span<FCameraComponent>` + `GetCameraEntities()` → `std::span<const FEntity>`；
      - 辅助查询：`TryGetTransformDenseIndex(FEntity)` → `std::uint32_t`（`UINT32_MAX` 表示无），或由 `World` 提供稳定的 `const std::span<const std::uint32_t> GetTransformSparseTable() const noexcept`（见第 3 节的并行安全说明！）。
  - **外部系统注册与每帧构建**：
    - `virtual bool RegisterSystem(IWorldSystem* System) = 0;`
    - `virtual bool UnregisterSystem(IWorldSystem* System) = 0;`
    - `virtual void BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv, double Dt) = 0;`
  - **快照便捷访问（转发到 `ISceneMirror`）**：
    - `[[nodiscard]] virtual std::shared_ptr<const FRenderSceneSnapshot> GetLatestSnapshot() const noexcept = 0;`
  - 便捷服务查找：`inline IWorld* GetWorld() noexcept { return GetService<IWorld>(); }`。

---

### 2.4 `Engine/Interfaces/Public/Interfaces/IRHI.h`

后端无关 GPU 抽象接口，**绝对零 `<vulkan/vulkan.h>`**，为 Step 2.2 的 Vulkan 1.3 Dynamic Rendering + VMA + 并行 CommandPool 做好全部铺垫。

- **强类型值句柄（8 字节 POD，杜绝跨 DLL 裸指针 `delete`）**：
  ```cpp
  template <typename TTag>
  struct TRHIHandle
  {
      std::uint32_t Index      = 0;
      std::uint32_t Generation = 0; // 0 == invalid

      [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
      [[nodiscard]] constexpr bool operator==(const TRHIHandle&) const noexcept = default;
      [[nodiscard]] constexpr bool operator!=(const TRHIHandle&) const noexcept = default;
  };

  struct FRHIBufferTag {};
  struct FRHITextureTag {};
  struct FRHIPipelineTag {};
  struct FRHICommandListTag {};

  using FRHIBufferHandle      = TRHIHandle<FRHIBufferTag>;
  using FRHITextureHandle     = TRHIHandle<FRHITextureTag>;
  using FRHIPipelineHandle    = TRHIHandle<FRHIPipelineTag>;
  using FRHICommandListHandle = TRHIHandle<FRHICommandListTag>;
  ```
- **基础枚举与位掩码（支持 `operator|` / `HasFlag`）**：
  - `ERHIFormat`：`Unknown`, `R8G8B8A8_UNorm`, `R8G8B8A8_SRGB`, `B8G8R8A8_UNorm`, `B8G8R8A8_SRGB`, `R16G16B16A16_SFloat`, `D32_SFloat`, `D24_UNorm_S8_UInt`。
  - `ERHITextureUsage`（bitmask）：`None`, `ColorAttachment`, `DepthStencilAttachment`, `Sampled`, `TransferSrc`, `TransferDst`。
  - `ERHIBufferUsage`（bitmask）：`None`, `Vertex`, `Index`, `Uniform`, `Storage`, `TransferSrc`, `TransferDst`。
  - `ERHIMemoryUsage`：`GpuOnly`, `CpuToGpu`（host-visible staging / per-slot dynamic upload）, `GpuToCpu`。
  - `ERHITextureState`：`Undefined`, `ColorAttachment`, `DepthStencilAttachment`, `ShaderRead`, `TransferSrc`, `TransferDst`, `Present`。
  - `ERHILoadOp`：`Load`, `Clear`, `DontCare`；`ERHIStoreOp`：`Store`, `DontCare`。
  - `ERHICullMode`：`None`, `Back`, `Front`；`ERHIFrontFace`：`CounterClockwise`, `Clockwise`；`ERHICompareOp`：`Always`, `Less`, `LessOrEqual`, `Greater`, `GreaterOrEqual`。
  - `ERHIVertexFormat`：`Float2`, `Float3`, `Float4`, `UInt32`。
- **尺寸 / 拷贝区域（牢记老引擎血泪坑！）**：
  ```cpp
  struct FRHIExtent2D
  {
      std::uint32_t Width  = 0;
      std::uint32_t Height = 0;
  };

  struct FRHIExtent3D
  {
      std::uint32_t Width  = 1;
      std::uint32_t Height = 1;
      std::uint32_t Depth  = 1;
  };

  struct FRHIOffset3D
  {
      std::int32_t X = 0;
      std::int32_t Y = 0;
      std::int32_t Z = 0;
  };

  /// @brief 纹理拷贝区域。
  /// @note Extent 显式默认 {0, 0, 0}（表示“整张 mip”），严禁继承 FRHIExtent3D 的 {1, 1, 1} 默认值！
  struct FRHITextureCopyRegion
  {
      std::uint32_t MipLevel       = 0;
      std::uint32_t BaseArrayLayer = 0;
      std::uint32_t LayerCount     = 1;
      FRHIOffset3D  SrcOffset      = { 0, 0, 0 };
      FRHIOffset3D  DstOffset      = { 0, 0, 0 };
      FRHIExtent3D  Extent         = { 0, 0, 0 }; // 0,0,0 = whole mip extent
  };
  ```
- **资源与管线描述符**：
  - `FRHIBufferDesc { std::uint64_t SizeBytes = 0; ERHIBufferUsage Usage; ERHIMemoryUsage Memory; std::string_view DebugName; }`
  - `FRHITextureDesc { std::uint32_t Width = 1; std::uint32_t Height = 1; std::uint32_t MipLevels = 1; ERHIFormat Format; ERHITextureUsage Usage; std::string_view DebugName; }`
  - `FRHIVertexAttribute { std::uint32_t Location = 0; std::uint32_t Binding = 0; ERHIVertexFormat Format; std::uint32_t Offset = 0; }`
  - `FRHIVertexBinding { std::uint32_t Binding = 0; std::uint32_t Stride = 0; bool bPerInstance = false; }`
  - `FRHIGraphicsPipelineDesc`：
    - `std::span<const std::uint32_t> VertexSpirv;`
    - `std::span<const std::uint32_t> FragmentSpirv;`
    - `std::span<const FRHIVertexBinding> VertexBindings;`
    - `std::span<const FRHIVertexAttribute> VertexAttributes;`
    - `ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;`
    - `ERHIFormat DepthFormat = ERHIFormat::D32_SFloat;`
    - `std::uint32_t PushConstantBytes = 0;`（支持最多 128B PushConstants，满足 MVP + Color + LightDir 等）
    - `bool bDepthTest = true; bool bDepthWrite = true;`
    - `ERHICompareOp DepthCompareOp = ERHICompareOp::Less;`
    - `ERHICullMode CullMode = ERHICullMode::Back;`
    - `ERHIFrontFace FrontFace = ERHIFrontFace::CounterClockwise;`
    - `std::string_view DebugName;`
- **Dynamic Rendering 附件描述与清屏值**：
  - `FRHIClearColor { float R = 0.0f, G = 0.0f, B = 0.0f, A = 1.0f; }`
  - `FRHIRenderingColorAttachment { FRHITextureHandle Texture; ERHILoadOp LoadOp = ERHILoadOp::Load; ERHIStoreOp StoreOp = ERHIStoreOp::Store; FRHIClearColor ClearValue{}; }`
  - `FRHIRenderingDepthAttachment { FRHITextureHandle Texture; ERHILoadOp LoadOp = ERHILoadOp::Load; ERHIStoreOp StoreOp = ERHIStoreOp::Store; float ClearDepth = 1.0f; }`
  - `FRHIRenderingInfo { FRHIExtent2D RenderArea{}; std::span<const FRHIRenderingColorAttachment> ColorAttachments; const FRHIRenderingDepthAttachment* DepthAttachment = nullptr; }`
- **并行录制接口 `IRHICommandList`**（每个 Pass 独占一根，在 `FWorkerPool` 线程上无锁录制）：
  - `virtual FRHICommandListHandle GetHandle() const noexcept = 0;`
  - `virtual void Begin() = 0;` / `virtual void End() = 0;`
  - `virtual void TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState, ERHITextureState NewState) = 0;`
  - `virtual void BeginRendering(const FRHIRenderingInfo& Info) = 0;` / `virtual void EndRendering() = 0;`
  - `virtual void SetViewport(float X, float Y, float Width, float Height, float MinDepth = 0.0f, float MaxDepth = 1.0f) = 0;`
  - `virtual void SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width, std::uint32_t Height) = 0;`
  - `virtual void BindPipeline(FRHIPipelineHandle Pipeline) = 0;`
  - `virtual void BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0) = 0;`
  - `virtual void BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset = 0, bool bIndex32 = true) = 0;`
  - `virtual void PushConstants(FRHIPipelineHandle Pipeline, std::uint32_t Offset, std::uint32_t SizeBytes, const void* Data) = 0;`
  - `virtual void Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount = 1, std::uint32_t FirstVertex = 0, std::uint32_t FirstInstance = 0) = 0;`
  - `virtual void DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount = 1, std::uint32_t FirstIndex = 0, std::int32_t VertexOffset = 0, std::uint32_t FirstInstance = 0) = 0;`
- **核心服务接口 `IRHI`**：
  - 生命周期与后端初始化：
    - `virtual bool InitializeForPlatform(std::size_t FramesInFlight, std::size_t ParallelWorkerSlots) = 0;`（显式传入 `K` 与 `Pool.GetParallelSlotCount()`，保证单源 `K` 且零隐式全局状态）
    - `virtual void ShutdownDevice() = 0;`
    - `virtual bool Resize(std::uint32_t Width, std::uint32_t Height) = 0;`
    - `virtual void WaitIdle() = 0;`
  - 资源管理：
    - `virtual FRHIBufferHandle CreateBuffer(const FRHIBufferDesc& Desc) = 0;` / `DestroyBuffer(FRHIBufferHandle)`
    - `virtual bool UploadBuffer(FRHIBufferHandle Buffer, std::span<const std::byte> Data, std::uint64_t DstOffset = 0) = 0;`
    - `virtual FRHITextureHandle CreateTexture(const FRHITextureDesc& Desc) = 0;` / `DestroyTexture(FRHITextureHandle)`
    - `virtual FRHIPipelineHandle CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc) = 0;` / `DestroyPipeline(FRHIPipelineHandle)`
  - 帧执行与并行录制：
    - `virtual void BeginFrameSlot(std::size_t Slot) = 0;`（等待该 `Slot` 上一次 GPU Fence 并重置该槽的 Per-Worker CommandPool，保证 `Slot` 可安全重录）
    - `virtual IRHICommandList* AcquireCommandList(std::size_t Slot, std::size_t ParallelWorkerSlot) = 0;`（按 `(Slot, ParallelWorkerSlot)` 零锁分配）
    - `virtual bool SubmitFrameAndPresent(std::size_t Slot, std::span<const FRHICommandListHandle> CommandLists, FRHITextureHandle PresentSrcTexture) = 0;`
  - 只读状态与验证诊断：
    - `[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;`
    - `[[nodiscard]] virtual bool IsHeadless() const noexcept = 0;`
    - `[[nodiscard]] virtual ERHIFormat GetSwapchainFormat() const noexcept = 0;`
    - `[[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;`
    - `[[nodiscard]] virtual std::uint64_t GetValidationErrorCount() const noexcept = 0;`（供自动化回归断言 0 validation errors！）
  - 便捷服务查找：`inline IRHI* GetRHI() noexcept { return GetService<IRHI>(); }`。

---

### 2.5 `Engine/Interfaces/Public/Interfaces/IRender.h`

扁平 RDG 渲染门面（基于宿主唯一 `FTaskSystem`，绝不另起小 Graph）。

- **RDG 纹理句柄与网格描述**：
  ```cpp
  struct FRDGTextureHandle
  {
      std::uint32_t Index      = 0;
      std::uint32_t Generation = 0;

      [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
      [[nodiscard]] constexpr bool operator==(const FRDGTextureHandle&) const noexcept = default;
  };

  struct FStaticMeshVertex
  {
      FVec3 Position;
      FVec3 Normal;
      FVec2 UV;
  };
  static_assert(std::is_trivially_copyable_v<FStaticMeshVertex>);

  struct FStaticMeshBuffers
  {
      FRHIBufferHandle VertexBuffer;
      FRHIBufferHandle IndexBuffer;
      std::uint32_t    IndexCount  = 0;
      std::uint32_t    VertexCount = 0;

      [[nodiscard]] constexpr bool IsValid() const noexcept
      {
          return VertexBuffer.IsValid() && IndexBuffer.IsValid() && IndexCount > 0;
      }
  };
  ```
- **扁平 RDG Pass 构建器 `IRDGPassBuilder` 与 `IRDGBuilder`**（纯虚接口，避免在头文件里暴露 Render 内部容器，且让 `MeshFeature` 可以在 Setup 阶段声明读写 RDG 资源并直接拿到 `FTaskBuilder&` 来挂接 `FTaskSystem`）：
  ```cpp
  struct FRDGPassContext
  {
      IRHICommandList& CommandList;
      FRHIExtent2D     ViewportExtent{};
      std::size_t      Slot        = 0;
      std::uint64_t    FrameNumber = 0;

      /// @brief 将 RDG 纹理句柄解析为底层 RHI 纹理句柄。
      FRHITextureHandle (*ResolveTexture)(const void* UserData, FRDGTextureHandle Handle) = nullptr;
      const void* ResolveUserData = nullptr;

      [[nodiscard]] FRHITextureHandle GetRHITexture(FRDGTextureHandle Handle) const noexcept
      {
          return (ResolveTexture != nullptr) ? ResolveTexture(ResolveUserData, Handle) : FRHITextureHandle{};
      }
  };

  using FRDGExecuteFn = TUniqueFunction<void(const FRDGPassContext&)>;

  class IRDGPassBuilder
  {
  public:
      virtual ~IRDGPassBuilder() = default;

      /// @brief 声明本 Pass 读取该 RDG 纹理（自动向 FTaskBuilder 注册对应内存地址的 TRead）。
      virtual void ReadTexture(FRDGTextureHandle Handle) = 0;

      /// @brief 声明本 Pass 写入该 RDG 纹理（自动向 FTaskBuilder 注册对应内存地址的 TWrite）。
      virtual void WriteTexture(FRDGTextureHandle Handle) = 0;

      /// @brief 暴露底层 FTaskBuilder，允许 Feature 同时声明 CPU 数据依赖（如 TRead 某个通道）。
      [[nodiscard]] virtual FTaskBuilder& GetTaskBuilder() noexcept = 0;
  };

  class IRDGBuilder
  {
  public:
      virtual ~IRDGBuilder() = default;

      /// @brief 向宿主唯一的 FTaskSystem 添加一个渲染 Pass 任务，内部自动：
      ///        1. 通过 IRDGPassBuilder 把 RDG 资源读写转成 FTaskBuilder 的 TRead/TWrite 边；
      ///        2. 为该 Pass 分配一个有序槽位，并在 Worker 线程并行录制独占的 IRHICommandList；
      ///        3. 汇总全部 CommandList 给末尾 PresentPass 提交。
      virtual FTaskHandle AddPass(
          std::string_view Name,
          TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn) = 0;

      [[nodiscard]] virtual FRDGTextureHandle GetSceneColor() const noexcept = 0;
      [[nodiscard]] virtual FRDGTextureHandle GetSceneDepth() const noexcept = 0;
      [[nodiscard]] virtual FRHIExtent2D      GetRenderExtent() const noexcept = 0;
      [[nodiscard]] virtual ERHIFormat        GetColorFormat() const noexcept = 0;
      [[nodiscard]] virtual ERHIFormat        GetDepthFormat() const noexcept = 0;
  };
  ```
- **渲染 Feature 扩展接口 `IRenderFeature`**（供 `MeshFeature.dll` 等独立匿名插件实现，支持运行期 F5 热拔插）：
  ```cpp
  class IRenderService;

  class IRenderFeature
  {
  public:
      virtual ~IRenderFeature() = default;

      [[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

      /// @brief 当 Feature 注册到已初始化的 Render 或 Render 初始化后调用，用于创建 Pipeline 等 GPU 资源。
      virtual bool InitializeResources(IRenderService& Render, IRHI& RHI) = 0;

      /// @brief 当 Feature 注销或 Render 关闭前调用，用于销毁自己创建的 Pipeline/Buffer。
      virtual void ReleaseResources(IRHI& RHI) = 0;

      /// @brief 每帧向扁平 RDG 添加 Pass。
      virtual void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) = 0;
  };
  ```
- **核心渲染服务 `IRenderService`**：
  - `virtual bool Initialize(FWorkerPool& Pool, std::size_t FramesInFlight) = 0;`
  - `virtual void Shutdown() = 0;`
  - `virtual bool RegisterFeature(IRenderFeature* Feature) = 0;`
  - `virtual bool UnregisterFeature(IRenderFeature* Feature) = 0;`
  - `virtual void BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv) = 0;`
  - `virtual std::uint32_t UploadStaticMesh(std::span<const FStaticMeshVertex> Vertices, std::span<const std::uint32_t> Indices, std::string_view DebugName = {}) = 0;`
  - `[[nodiscard]] virtual FStaticMeshBuffers GetStaticMesh(std::uint32_t MeshId) const noexcept = 0;`
  - `[[nodiscard]] virtual bool CompileGlslToSpirv(std::string_view Source, bool bIsFragment, std::vector<std::uint32_t>& OutSpirv) const = 0;`（把 GLSL→SPIR-V 能力封在 Render 内部，让 `MeshFeature.dll` 零三方依赖！）
  - `[[nodiscard]] virtual ERHIFormat GetSceneColorFormat() const noexcept = 0;`
  - `[[nodiscard]] virtual ERHIFormat GetSceneDepthFormat() const noexcept = 0;`
  - `[[nodiscard]] virtual FRHIExtent2D GetRenderExtent() const noexcept = 0;`
  - 便捷服务查找：`inline IRenderService* GetRenderService() noexcept { return GetService<IRenderService>(); }`。

---

## 3. `World.dll` 实现详细设计（`Engine/Plugins/World/`）

### 3.1 `Engine/Plugins/World/CMakeLists.txt`
```cmake
maho_add_plugin(
	NAME World
	TYPE Runtime
	SOURCES
		Private/WorldModule.cpp
	DEPS
		MahoInterfaces
)
```

### 3.2 `Engine/Plugins/World/Private/WorldModule.cpp` 内部结构

1. **模块声明与依赖**：
   ```cpp
   static constexpr const char* KWorldDependencies[] = { "Log", nullptr };
   MAHO_IMPLEMENT_MODULE(FWorldModule, "World", KWorldDependencies)
   ```
   - `Startup` 同时注册两项匿名服务：`Context.Services.Register<Maho::IWorld>(this)` 与 `Context.Services.Register<Maho::ISceneMirror>(this)`（若第二个失败则回滚注销第一个）。
   - `Shutdown` 逆序注销 `ISceneMirror`、`IWorld`，清空系统表、实体池与快照指针。

2. **Entity 槽位与代次管理（防悬垂复用）**：
   - `struct FEntitySlot { std::uint32_t Generation = 1; bool bAlive = false; };`
   - `FreeIndices` 空闲队列：销毁实体时置 `bAlive = false`，`++Generation`（若绕回 `0` 则跳过变为 `1`，保证有效实体 `Generation != 0`），把 `Index` 压入 `FreeIndices`；并同步从所有 4 个组件池移除该实体组件。
   - `CreateEntity()` 优先弹出 `FreeIndices`，复用该槽位并返回 `{ Index, Slot.Generation }`。

3. **SoA Sparse-Set 组件池 `TSparseComponentPool<TComponent>`**：
   - `DenseData`：`std::vector<TComponent>`（紧密连续内存，天然适配 `B.WriteSpan` / `B.ReadSpan`）
   - `DenseEntities`：`std::vector<FEntity>`（与 `DenseData` 严格 1:1 索引对齐）
   - `SparseToDense`：`std::vector<std::uint32_t>`（按 `Entity.Index` 寻址，`KInvalidDenseIndex = UINT32_MAX`）
   - 删除采用 **Swap-and-Pop**：O(1) 删除并更新被换入末尾实体在 `SparseToDense` 中的映射，保持 `DenseData` 永不出现空洞。

4. **`BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv, double Dt)` 调度拓扑（纯扁平 `FTaskSystem`）**：
   每帧按以下顺序向宿主 `FTaskSystem` 提交任务，**全靠 `FMemoryAccessLedger` 自动推导精确 DAG 边，零手写互斥锁**：

   - **Stage A — 内置运动积分系统（`World.IntegrateMotion`）**：
     - 当 `Velocities` 非空时，使用 **`System.ParallelFor("World.IntegrateMotion", Velocities.size(), 128, ...)`**：
       - Setup 声明：
         - `auto VelSpan = B.ReadSpan(VelocityPool.DenseData);`
         - `auto VelEnts = B.ReadSpan(VelocityPool.DenseEntities);`
         - `auto TransSparse = B.ReadSpan(TransformPool.SparseToDense);`
         - `auto TransSpan = B.WriteSpan(TransformPool.DenseData);`
       - Execute 分片 `[Begin, End)`：
         - 遍历 `I`；取 `E = VelEnts[I]`，通过 `TransSparse[E.Index]` O(1) 找到该实体的 `Transform` 索引 `TI`（因为每个 `Entity.Index` 在 `VelocityPool` 中唯一，不同分片必然写不同 `TransSpan[TI]`，100% 无写冲突！）；
         - 更新：`Trans.Position += Vel.LinearVelocity * DtF;`、`Trans.RotationEuler += Vel.AngularVelocity * DtF;`。
   - **Stage B — 外部注册的 `IWorldSystem`**：
     - 顺序遍历注册的外部系统，调用 `Sys->RegisterTasks(System, *this, Adv, Dt)`，各自通过 `B.ReadSpan`/`B.WriteSpan` 贡献任务；账本会自动把读/写 `TransformPool` 的外部系统排在 `IntegrateMotion` 之后、相互只读的外部系统自动并行！
   - **Stage C — 不可变场景快照发布（`World.PublishSceneMirror`）**：
     - 使用 `System.AddTask("World.PublishSceneMirror", ...)`:
       - Setup 声明：
         - `auto TransSpan = B.ReadSpan(TransformPool.DenseData);`（自动等待所有写 `Transform` 的任务结束！）
         - `auto TransSparse = B.ReadSpan(TransformPool.SparseToDense);`
         - `auto MeshSpan = B.ReadSpan(MeshPool.DenseData);`
         - `auto MeshEnts = B.ReadSpan(MeshPool.DenseEntities);`
         - `auto CamSpan = B.ReadSpan(CameraPool.DenseData);`
         - `auto CamEnts = B.ReadSpan(CameraPool.DenseEntities);`
       - Execute：
         - 构造一份新的 `auto Snapshot = std::make_shared<FRenderSceneSnapshot>();`；
         - `Snapshot->FrameNumber = Adv.Frame;`；
         - 挑选主相机（优先第一个 `bPrimary == true` 且带 `Transform` 的相机；若无则退化到第一个带 `Transform` 的相机；若仍无则保留默认相机），计算 `ViewMatrix = FMat4::LookAt(CamTransform.Position, Cam.Target, Cam.Up)` 并填入 `Snapshot->Camera`；
         - 遍历 `MeshSpan`，跳过 `!Mesh.bVisible` 或无 `Transform` 的实体，计算 `ObjectMatrix = FMat4::MakeTRS(T.Position, T.RotationEuler, T.Scale)`，填入 `Snapshot->Primitives`；
         - 原子发布：`this->PublishSnapshot(std::move(Snapshot));`（注意：指针 `this` 存活由 `FModuleManager` 的 `QuiescenceFence` 保证，卸载前必然先 `TaskSystem.Wait()`）。

   > **边界坑提醒**：如果 `DenseData` 为空（`size() == 0`），`TReadSpan`/`TWriteSpan` 的 `ToClaim()` 中 `IsEmpty()` 为 `true`（`BeginAddr == EndAddr`），但务必确认 `PublishSceneMirror` 即使在 0 实体或 0 相机场景下也能正常发布一份 `FrameNumber = Adv.Frame` 的空快照，不崩溃、不越界！

---

## 4. 沙盒验证用例设计（`Samples/Sandbox/Private/Main.cpp`）

在 `MahoSandbox` 中新增测试函数 **`TestMathAndWorldPlugin()`**，并在 `main()` 中调用。至少覆盖以下 **10 项核心断言**：

1. **`IMath` 数学自洽验证**：
   - `FMat4::Identity() * V == V`；
   - `FMat4::MakeTRS(Pos, {0, KPi * 0.5f, 0}, {2, 2, 2})` 变换点 `{1, 0, 0, 1}` 精确匹配预期坐标（误差 `< 1e-4f`）；
   - `FQuat::FromAxisAngle({0,1,0}, KPi * 0.5f).RotateVector({1,0,0})` 与 `RotationY` 结果一致；
   - `FMat4::Perspective(60° * KDegToRad, 16.0f / 9.0f, 0.1f, 100.0f)` 把近平面点 `(0, 0, -0.1, 1)` 映射到 NDC `z ≈ 0.0f`，把远平面点 `(0, 0, -100.0, 1)` 映射到 NDC `z ≈ 1.0f`，且 `M[1][1] < 0`（Vulkan Y 翻转）。
2. **`IRHI` 结构体防回归静态断言**：
   - `FRHITextureCopyRegion DefaultCopy{};` 断言 `DefaultCopy.Extent.Width == 0 && DefaultCopy.Extent.Height == 0 && DefaultCopy.Extent.Depth == 0`。
3. **匿名插件拓扑安装**：
   - 用 `FModuleManager`（绑定 `QuiescenceFence = [&](){ System.Wait(); }`）乱序 `InstallBatch({ "World", "Log" })`（**故意把 `World` 放 `Log` 前面**，验证拓扑自动排序，且完全不装 `Platform` 验证 CLI 兼容）；
   - 断言 `GetWorld() != nullptr && GetSceneMirror() != nullptr`。
4. **实体代次防悬垂复用**：
   - 创建实体 `E1`，销毁 `E1`，断言 `!World->IsAlive(E1)`；
   - 再创建 `E2`，断言 `E2.Index == E1.Index`（槽位复用）且 `E2.Generation > E1.Generation` 且 `!World->IsAlive(E1)`。
5. **1000 实体多核 `ParallelFor` 模拟 + 自定义外部 `IWorldSystem` + 跨帧 `K=2` 流水线**：
   - 创建 1 个主相机实体 + 1000 个带 `FTransformComponent`、`FVelocityComponent`、`FMeshRenderComponent` 的实体（其中前 10 个设 `bVisible = false` 验证过滤，其余 990 个可见）；
   - 注册一个自定义 `IWorldSystem`（例如 `FCustomPulseSystem`：用 `System.ParallelFor` 对 `Transform` 额外做一次确定性累加），验证外部系统能自动排在内置 `IntegrateMotion` 之后、在 `PublishSceneMirror` 之前，零数据竞争；
   - 连续驱动 `Frame = 1..20`（`Dt = 0.05`，`K = 2`），结束时 `System.Wait()`；
   - 断言：
     - 抽检多个实体的最终 `Position` 与 `RotationEuler` 与解析解误差 `< 1e-3f`；
     - `GetSceneMirror()->AcquireLatestSnapshot()` 非空、`Snapshot->FrameNumber == 20`、`Snapshot->Primitives.size() == 990`；
     - 快照中每个可见实体的 `ObjectMatrix` 平移列（`M[12], M[13], M[14]`）与该实体最终 `Position` 精确一致；
     - 相机 `ViewMatrix` 合理（无 NaN / Inf）。
6. **匿名插件安全卸载与服务注销**：
   - 先注销自定义 `IWorldSystem`，再 `Modules.UninstallAll()`；
   - 断言 `GetWorld() == nullptr && GetSceneMirror() == nullptr && Modules.InstalledCount() == 0`。

---

## 5. 本机编译与全矩阵验收命令

执行以下命令，确保 **5 个构建组合全部 0 Error / 0 Warning，且所有原有与新增测试 0 Failure**：

```powershell
cd Maho

# 1. 配置 & 构建 Runtime Debug / Release / Shipping
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping

# 2. 运行 Runtime 三档验证
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Release\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe

.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only --frames=10
.\build\runtime\bin\Debug\MahoWindowDemo.exe --headless --frames=10
.\build\runtime\bin\Shipping\MahoWindowDemo.exe --cli-only --frames=10
.\build\runtime\bin\Shipping\MahoWindowDemo.exe --headless --frames=10

# 3. 配置 & 构建 Editor Debug / Release
cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 4. 运行 Editor 验证
.\build\editor\bin\Debug\MahoSandbox.exe
.\build\editor\bin\Release\MahoSandbox.exe
```

---

## 6. 阶段完成定义（DoD）与交付汇报要求

全部满足以下条件即可宣布 **Step 2.1 完成**：
- [ ] 5 个纯接口头（`IMath.h` / `ISceneMirror.h` / `IWorld.h` / `IRHI.h` / `IRender.h`）全部落盘，零第三方头泄露；
- [ ] `World.dll` 编译为独立匿名插件，仅依赖 `MahoInterfaces` + `{ "Log", nullptr }`，无自有 `FTaskGraph`/`FWorkerPool`；
- [ ] `MahoSandbox` 新增 Step 2.1 测试组通过（1000 实体 `ParallelFor` + 外部 `IWorldSystem` + `FRenderSceneSnapshot` 发布 + 热卸载）；
- [ ] `runtime`（Debug / Release / Shipping）与 `editor`（Debug / Release）全 5 组合 0 Error、0 Warning、0 Test Failures；
- [ ] 汇报时给出：改动文件清单、关键设计确认、全矩阵测试输出摘要，以及下一步进入 **Step 2.2（`RHI.dll` Vulkan 1.3 + VMA）** 的接口就绪状态。
