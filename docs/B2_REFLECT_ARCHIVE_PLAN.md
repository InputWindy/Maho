# Maho — 架构底座 B2 执行文档（轻量反射 `Plugins/Common/Reflect` + 版本化双后端序列化 `Plugins/Common/Archive`）

> **目标**：零 UHT、零三方依赖地打造工业级 **轻量反射（`Reflect.dll`）+ 版本化双后端序列化（`Archive.dll`：Compact Binary + 人类/AI 可读 JSON）**，实现“一次声明字段元数据 → 二进制与 JSON 双格式自动序列化 + Schema 演进前向/后向兼容（少字段保默认、多字段安全跳过、乱序字段精确还原）+ 为后续自动 Inspector / Lua 绑定 / Undo 事务打下统一基石”。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**（SHA256 校验 0 差异）；
2. **零三方库、零 UHT、零跨插件 `.lib` 导入**：
   - `Plugins/Common/Reflect/`：`CMakeLists.txt` 仅 `PRIVATE_DEPS Log.Interfaces`（零 `Math`、零 `Asset`、零 `Windows.h`、零三方！）；
   - `Plugins/Common/Archive/`：`CMakeLists.txt` 仅 `INTERFACE_DEPS Reflect.Interfaces`、`PRIVATE_DEPS Log.Interfaces`（纯自研轻量 Binary + RFC-8259 JSON 编解码器，零 `nlohmann/json`、零三方！）；
   - `dumpbin /DEPENDENTS Reflect.dll` 与 `Archive.dll` 均仅 `MahoCore.dll + CRT + KERNEL32.dll`；
3. **跨 DLL 卸载安全**：
   - 任何注册了自定义类型（含 `Array` 操作函数指针）的插件，在 `Shutdown()` 时必须调用 `Reflect->UnregisterType(TypeId)` 清理条目，避免卸载后悬垂函数指针；
4. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 构建矩阵（`runtime` D/R/S + `editor` D/R）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Plugins/Common/Reflect/CMakeLists.txt`
2. `Plugins/Common/Reflect/Public/Reflect/IReflect.h`
3. `Plugins/Common/Reflect/Private/ReflectModule.cpp`
4. `Plugins/Common/Archive/CMakeLists.txt`
5. `Plugins/Common/Archive/Public/Archive/IArchive.h`
6. `Plugins/Common/Archive/Private/JsonCodec.h`（RFC-8259 轻量 JSON 词法/递归下降解析器 + 缩进美化输出器，支持 UTF-8 转义、NaN/Inf 保护、未知子树跳过）
7. `Plugins/Common/Archive/Private/BinaryCodec.h`（带魔数 `"MARC"`、SchemaVersion、按字段名 + 字节长度跳表存储的紧凑二进制流——**每个字段自带长度前缀，遇未知旧字段 O(1) 直接跳过！**）
8. `Plugins/Common/Archive/Private/ArchiveModule.cpp`

### 修改文件
1. `Plugins/Common/CMakeLists.txt`：追加 `add_subdirectory(Reflect)` 与 `add_subdirectory(Archive)`
2. `Projects/DefaultGame/Plugins/StandardAssets/`（`CMakeLists.txt` & `Private/StandardAssetsModule.cpp`）：可选探测 `GetReflectRegistry()`，启动时为 `FMaterialAsset`、`FPrefabNode`、`FPrefabAsset` 注册完整反射元数据，卸载时反序注销（不加硬模块依赖，保持纯 CLI 精简测试兼容）
3. `Projects/DefaultGame/Plugins/GameWorld/`（`CMakeLists.txt` & `Private/GameWorldModule.cpp`）：可选探测 `GetReflectRegistry()`，启动时为 `FTransformComponent`、`FVelocityComponent` 注册反射元数据，卸载时反序注销
4. `Samples/Sandbox/CMakeLists.txt` & `Private/Main.cpp`：新增 `TestReflectAndArchivePlugin()` 完整单测（覆盖全部基本类型、Vec2/3/4、Guid、Enum、嵌套 Struct、`std::vector<T>`、`bTransient` 跳过、**Schema 演进测试**、以及 `StandardAssets` + `VFS` 联合读写 JSON & Binary！）
5. `Samples/Scene3DDemo/Private/Main.cpp` & `Samples/EditorApp/Private/Main.cpp`：启动列表加入 `"Reflect"` 和 `"Archive"`（验证全量安装与卸载顺序安全、0 回归）
6. `docs/M5_FOUNDATION_HANDOFF.md` & `README.md`：追加 B2 交付明细与说明。

---

## 2. 精确接口与数据格式设计

### 2.1 `Plugins/Common/Reflect/Public/Reflect/IReflect.h`

```cpp
enum class EReflectFieldType : std::uint8_t
{
	Bool   = 0,
	Int32  = 1,
	UInt32 = 2,
	Int64  = 3,
	UInt64 = 4,
	Float  = 5,
	Double = 6,
	String = 7, ///< std::string
	Vec2   = 8, ///< 2 contiguous floats (8 B) -- 零 Math 头依赖!
	Vec3   = 9, ///< 3 contiguous floats (12 B)
	Vec4   = 10,///< 4 contiguous floats (16 B)
	Guid   = 11,///< 2 contiguous uint64_t (High, Low = 16 B) -- 零 Asset 头依赖!
	Enum   = 12,///< 底层 1/2/4/8 字节枚举，配 EnumEntries 列表
	Struct = 13,///< 嵌套已反射类型，SubTypeId = TypeToken<Sub>()
	Array  = 14,///< std::vector<Elem>，配 ElementType / SubTypeId + 3 个无状态函数指针
};

struct FReflectEnumEntry
{
	std::string  Name;
	std::int64_t Value = 0;
};

struct FReflectFieldMeta
{
	std::string DisplayName;
	std::string Category;
	float       MinValue   = 0.0f;
	float       MaxValue   = 0.0f;
	float       DragSpeed  = 0.1f;
	bool        bHasRange  = false;
	bool        bReadOnly  = false;
	bool        bTransient = false; ///< true = 仅运行期/Inspector 可见，Archive 跳过不序列化
};

struct FReflectArrayOps
{
	std::size_t (*GetSize)(const void* VecPtr) noexcept = nullptr;
	void        (*Resize)(void* VecPtr, std::size_t NewCount) = nullptr;
	void*       (*GetElement)(void* VecPtr, std::size_t Index) noexcept = nullptr;
	const void* (*GetElementConst)(const void* VecPtr, std::size_t Index) noexcept = nullptr;
};

struct FReflectFieldDesc
{
	std::string                    Name;
	EReflectFieldType              FieldType       = EReflectFieldType::Bool;
	std::size_t                    Offset          = 0;
	std::size_t                    Size            = 0;
	const void*                    SubTypeId       = nullptr; ///< Struct 类型或 Array 元素 Struct 类型
	EReflectFieldType              ElementType     = EReflectFieldType::Bool; ///< Array 元素基础类型
	std::size_t                    ElementSize     = 0;
	std::vector<FReflectEnumEntry> EnumEntries;
	FReflectArrayOps               ArrayOps{};
	FReflectFieldMeta              Meta{};
};

struct FReflectTypeDesc
{
	const void*                    TypeId        = nullptr; ///< TypeToken<T>()
	std::string                    TypeName;
	std::uint32_t                  SchemaVersion = 1;
	std::size_t                    Size          = 0;
	std::size_t                    Alignment     = 1;
	std::vector<FReflectFieldDesc> Fields;

	[[nodiscard]] const FReflectFieldDesc* FindField(std::string_view FieldName) const noexcept;
};
```

- **`IReflectRegistry`（`GetReflectRegistry()`）**：
  - `RegisterType(FReflectTypeDesc Desc) -> bool`（同 `TypeId` 或同 `TypeName` 冲突时拒绝）
  - `UnregisterType(const void* TypeId) -> bool`
  - `FindType(const void* TypeId) const noexcept -> const FReflectTypeDesc*`（注意：返回指向稳定存储或改为 `bool CopyType(TypeId, FReflectTypeDesc& Out)` —— **强烈推荐同时提供 `bool GetTypeDesc(const void* TypeId, FReflectTypeDesc& OutDesc) const` + `bool GetTypeDescByName(std::string_view Name, FReflectTypeDesc& OutDesc) const` 值拷贝快照**，彻底线程安全、零悬垂指针！）
  - `HasType(const void* TypeId) const noexcept -> bool`
  - `ListTypes() const -> std::vector<FReflectTypeDesc>`
  - `GetTypeCount() const noexcept -> std::size_t`
- **零宏/极简 C++20 Fluent Builder `TReflectTypeBuilder<T>`**（纯头文件内联，支持链式调用）：
  ```cpp
  Maho::TReflectTypeBuilder<FMaterialAsset>("FMaterialAsset", /*SchemaVersion=*/1)
      .Field("Name", &FMaterialAsset::Name)
      .FieldVec4("BaseColor", &FMaterialAsset::BaseColor)
      .FieldVec3("EmissiveColor", &FMaterialAsset::EmissiveColor)
      .Field("Metallic", &FMaterialAsset::Metallic, { .MinValue = 0.0f, .MaxValue = 1.0f, .bHasRange = true })
      .Field("Roughness", &FMaterialAsset::Roughness, { .MinValue = 0.0f, .MaxValue = 1.0f, .bHasRange = true })
      .Field("bDoubleSided", &FMaterialAsset::bDoubleSided)
      .Field("bAlphaBlend", &FMaterialAsset::bAlphaBlend)
      .FieldGuid("AlbedoTextureGuid", &FMaterialAsset::AlbedoTextureGuid)
      .Register(*Reflect);
  ```
  - 自动从成员指针类型推导 `Bool / Int32 / UInt32 / Int64 / UInt64 / Float / Double / String / Enum / Struct / std::vector<Elem>` 的偏移量（`reinterpret_cast<std::size_t>(&(static_cast<const T*>(nullptr)->*MemberPtr))` 或使用栈上默认实例取差值 `(uintptr_t)&Dummy.*Member - (uintptr_t)&Dummy` —— **推荐用默认构造局部对象取差值，完全避免 UB 且兼容非标准布局含 `std::string`/`std::vector` 的结构体！**）和大小！

### 2.2 `Plugins/Common/Archive/Public/Archive/IArchive.h`

```cpp
enum class EArchiveFormatType : std::uint8_t
{
	Binary = 0, ///< 紧凑自描述二进制 ("MARC" 魔数 + SchemaVersion + 字段名/类型/长度跳表)
	Json   = 1, ///< 人类 & AI 可直接阅读/diff 的 UTF-8 JSON (带 "$type" 与 "$version")
};

struct FArchiveResult
{
	bool          bSucceeded    = false;
	std::uint32_t SourceVersion = 0; ///< 反序列化时读出的源 SchemaVersion
	std::uint32_t FieldsRead    = 0; ///< 成功匹配并写入目标结构体的字段数
	std::uint32_t FieldsSkipped = 0; ///< 源数据中存在但目标 Schema 已删除/未知而被安全跳过的字段数
	std::string   ErrorMessage;
};

class IArchiveService
{
public:
	virtual ~IArchiveService() = default;

	virtual FArchiveResult SerializeRaw(const void* Instance, const void* TypeId,
		EArchiveFormatType Format, std::vector<std::byte>& OutBytes) const = 0;

	virtual FArchiveResult DeserializeRaw(void* OutInstance, const void* TypeId,
		EArchiveFormatType Format, std::span<const std::byte> Bytes) const = 0;

	// 便捷 JSON 字符串与 C++20 模板糖：
	template <typename T>
	FArchiveResult Serialize(const T& Value, EArchiveFormatType Format, std::vector<std::byte>& OutBytes) const;

	template <typename T>
	FArchiveResult Deserialize(T& OutValue, EArchiveFormatType Format, std::span<const std::byte> Bytes) const;

	template <typename T>
	FArchiveResult SerializeJson(const T& Value, std::string& OutJson) const;

	template <typename T>
	FArchiveResult DeserializeJson(T& OutValue, std::string_view Json) const;
};
```

- **Binary 格式设计要点（前向/后向兼容关键！）**：
  - 头：`Magic[4] = "MARC"` + `FormatVersion(u32)=1` + `TypeName(len+utf8)` + `SchemaVersion(u32)`；
  - 对象体：`FieldCount(u32)` + 每字段 `{ FieldName(len+utf8), WireFieldType(u8), ValueByteSize(u32), ValueBytes[ValueByteSize] }`；
  - 因为每个字段都有 `FieldName + ValueByteSize`：**未知/废弃字段只需 `Offset += ValueByteSize` 零成本跳过**，缺省新字段自然保持 `OutValue` 的 C++ 初始默认值，字段顺序任意改变也能 100% 精准匹配！
- **JSON 格式设计要点**：
  - 根对象：`{ "$type": "FMaterialAsset", "$version": 1, "Name": "...", "BaseColor": [1, 1, 1, 1], "AlbedoTextureGuid": "0123...abcd", ... }`；
  - 未知 key 递归跳过任意 JSON 值（对象/数组/字符串/数字/布尔/null）并递增 `FieldsSkipped`；
  - `Enum` 优先按枚举名写字符串（读时同时兼容字符串名和整数！）；
  - `Guid` 按 32 位小写十六进制字符串读写（16 字节 `High` + `Low` 无损往返）。

---

## 3. 验收清单（全部本机实测）

1. **`MahoSandbox` 新增 `TestReflectAndArchivePlugin()`（5 矩阵全绿）**：
   - 覆盖全类型往返（Binary & JSON 双格式逐字段精确比对）：`Bool / Int32 / UInt32 / Int64 / UInt64 / Float / Double / String / Vec2 / Vec3 / Vec4 / Guid / Enum / 嵌套 Struct / std::vector<int> / std::vector<NestedStruct>`；
   - **`bTransient` 校验**：标为 `bTransient = true` 的字段不出现在 JSON/Binary 中，反序列化不覆盖目标内存；
   - **Schema 演进双向硬断言（Binary & JSON 各跑一次！）**：
     - V1 结构体（含 `A`, `B`, `OldRemoved`）序列化 → 用 V2 结构体（删了 `OldRemoved`，新增带默认值 `NewAdded = 42`、且把 `B` 排在 `A` 前面）反序列化 → 断言 `bSucceeded == true`、`SourceVersion == 1`、`FieldsSkipped == 1`、`A` 与 `B` 精确还原、`NewAdded == 42`！
   - **错误输入容错**：损坏的 JSON、错误魔数的 Binary、截断的 Binary、未注册类型 → 全部安全返回 `bSucceeded == false` 且 `ErrorMessage` 非空、绝不崩溃；
   - **跨插件联合闭环**：验证 `StandardAssets` 启动后自动注册 `FMaterialAsset` / `FPrefabNode` / `FPrefabAsset`，用 `Archive->SerializeJson` 写入 `VFS` 内存挂载 `/Memory/mat.json` 再读回反序列化逐字段精确还原，且卸载 `StandardAssets` 后自动注销无残留！
2. **全 5 矩阵重新 configure + 编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
3. **PE 导入表与红线核查**：
   - `Reflect.dll` 与 `Archive.dll` 仅依赖 `MahoCore.dll + CRT + KERNEL32.dll`（零三方、零跨插件 `.lib`）；
   - `Engine/Core/` 与 `Engine/Runtime/` SHA256 零改动；`build/runtime/bin` 零 `*Editor*` / `*Assimp*`；
4. **全量真机回归**：`MahoSandbox`（×5）、`MahoEditorApp`（Desktop/Mobile/Release/Headless 全开关）、`MahoScene3DDemo`（Desktop/Mobile/Shipping）、`MahoRHIDemo`、`MahoWindowDemo` 全部 **0 Failures / 0 Validation Error / 0 Validation Warning**；
5. 更新 `docs/M5_FOUNDATION_HANDOFF.md` 追加 B2 交付明细，更新 `README.md`，清理临时日志。
