/// @file
/// @brief The lightweight, UHT-free reflection contract (`IReflectRegistry`) plus the header-only C++20
///        fluent builder (`TReflectTypeBuilder<T>`) that produces the metadata tables it stores.
///
/// One header declares a type's fields once; everything downstream (the `Archive` plugin's binary /
/// JSON codecs today, an automatic Inspector / a Lua binding / an undo transaction tomorrow) reads the
/// SAME table. There is no code generator, no UHT, no macro registration and no third-party dependency:
/// a plugin builds a `FReflectTypeDesc` with `TReflectTypeBuilder<T>` and hands it to
/// `GetReflectRegistry()->RegisterType(...)` at startup, and unregisters it on shutdown.
///
/// Design rules that are load-bearing:
///   - **Zero `Math`, zero `Asset`, zero third-party.** `Vec2/3/4` and `Guid` are described by their
///     BYTE SIZE (`2/3/4` contiguous floats, `2` contiguous `uint64_t`), never by a named engine type,
///     so this header compiles in any plugin that has no math and no asset layer. Only
///     `<Core/Base/TypeToken.h>` (identity) and `<Core/Module/ServiceRegistry.h>` (lookup) are
///     included from the engine, plus the standard library.
///   - **Offsets are measured, not assumed.** `TReflectTypeBuilder<T>` default-constructs a local `T`
///     and subtracts `&(Dummy.*Member) - &Dummy`, so it works for NON-standard-layout structs (those
///     containing `std::string` / `std::vector`) where `reinterpret_cast` on a null pointer would be
///     undefined behaviour. `T` must therefore be default-constructible; that is the only requirement.
///   - **Queries return VALUE COPIES.** `GetTypeDesc` / `GetTypeDescByName` copy the descriptor out
///     under a shared lock, so a consumer can never hold a pointer into storage that `UnregisterType`
///     frees -- or, worse, into code that a DLL unload has unmapped.
///   - **A plugin unregisters what it registered.** Descriptors carry `std::string` / `std::vector`
///     storage and (for `Array`) three function pointers whose code lives in the REGISTERING module, so
///     `Shutdown()` must call `UnregisterType` for every type it published, in reverse order.
#pragma once

#include <Core/Base/TypeToken.h>
#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief The wire/logical type of ONE reflected field.
///
/// The order is FROZEN: the `Archive` plugin writes this value as a `u8` into its binary records, so
/// inserting a value in the middle would silently corrupt every file written by an older build.
enum class EReflectFieldType : std::uint8_t
{
	Bool   = 0,  ///< `bool` (1 byte, always stored as 0/1)
	Int32  = 1,  ///< `std::int32_t`
	UInt32 = 2,  ///< `std::uint32_t`
	Int64  = 3,  ///< `std::int64_t`
	UInt64 = 4,  ///< `std::uint64_t`
	Float  = 5,  ///< IEEE-754 binary32
	Double = 6,  ///< IEEE-754 binary64
	String = 7,  ///< `std::string` (UTF-8 bytes)
	Vec2   = 8,  ///< 2 contiguous floats (8 B) -- zero `Math` header dependency
	Vec3   = 9,  ///< 3 contiguous floats (12 B)
	Vec4   = 10, ///< 4 contiguous floats (16 B)
	Guid   = 11, ///< 2 contiguous `uint64_t` (`High`, `Low` = 16 B) -- zero `Asset` header dependency
	Enum   = 12, ///< an `enum` backed by 1 / 2 / 4 / 8 bytes, described by `EnumEntries`
	Struct = 13, ///< a nested REFLECTED type, named by `SubTypeId == TypeToken<Sub>()`
	Array  = 14, ///< a `std::vector<Elem>`, described by `ElementType` / `ElementSize` + `ArrayOps`
};

/// @brief One `Name = Value` pair of an `Enum` field (a UI shows the name, a file may store either).
struct FReflectEnumEntry
{
	std::string  Name;        ///< the stable, file-facing name (`"Green"`)
	std::int64_t Value = 0;   ///< the enumerator's value, sign-extended into 64 bits
};

/// @brief Presentation + policy metadata for one field (the Inspector / Archive shared view).
///
/// Aggregates with default member initializers, so a caller can spell only what it cares about:
/// `{ .MinValue = 0.0f, .MaxValue = 1.0f, .bHasRange = true }`.
struct FReflectFieldMeta
{
	std::string DisplayName;          ///< human label (defaults to the field name)
	std::string Category;             ///< Inspector grouping (`"Appearance"`, `"Physics"`, ...)
	float       MinValue   = 0.0f;    ///< drag-clamp lower bound (only when `bHasRange`)
	float       MaxValue   = 0.0f;    ///< drag-clamp upper bound (only when `bHasRange`)
	float       DragSpeed  = 0.1f;    ///< per-pixel drag rate of a numeric widget
	bool        bHasRange  = false;   ///< whether `MinValue` / `MaxValue` are meaningful
	bool        bReadOnly  = false;   ///< shown but not editable
	bool        bTransient = false;   ///< runtime-only: the Archive codecs SKIP it in both directions
};

/// @brief The type-erased operations an `Array` field needs (no template argument leaks into the table).
///
/// All four are stateless free functions supplied by `TReflectTypeBuilder::FieldArray<E>`, so they are
/// valid for any `std::vector<E>` without the descriptor knowing `E`.
struct FReflectArrayOps
{
	/// @brief Number of elements currently in the vector (`nullptr` for a malformed descriptor).
	std::size_t (*GetSize)(const void* VecPtr) noexcept = nullptr;

	/// @brief Resizes the vector to `NewCount` (grow = value-initialized, shrink = destroys the tail).
	void (*Resize)(void* VecPtr, std::size_t NewCount) = nullptr;

	/// @brief Mutable address of element `Index`, or `nullptr` when it is out of range.
	void* (*GetElement)(void* VecPtr, std::size_t Index) noexcept = nullptr;

	/// @brief Const address of element `Index`, or `nullptr` when it is out of range.
	const void* (*GetElementConst)(const void* VecPtr, std::size_t Index) noexcept = nullptr;
};

/// @brief Everything the codecs / an Inspector need to know about ONE field of a type.
struct FReflectFieldDesc
{
	std::string                    Name;                                     ///< stable field name
	EReflectFieldType              FieldType = EReflectFieldType::Bool;      ///< logical type
	std::size_t                    Offset    = 0;                            ///< byte offset inside the owner
	std::size_t                    Size      = 0;                            ///< `sizeof` the member
	const void*                    SubTypeId = nullptr;                      ///< Struct type, or Array element Struct type
	EReflectFieldType              ElementType = EReflectFieldType::Bool;    ///< Array element logical type
	std::size_t                    ElementSize = 0;                          ///< `sizeof` one element
	std::vector<FReflectEnumEntry> EnumEntries;                              ///< Enum only: value -> name
	FReflectArrayOps               ArrayOps{};                               ///< Array only: size / resize / index
	FReflectFieldMeta              Meta{};                                   ///< presentation + policy
};

/// @brief The complete, self-describing shape of ONE reflected C++ type.
struct FReflectTypeDesc
{
	const void*                    TypeId        = nullptr; ///< `TypeToken<T>()`, process-unique
	std::string                    TypeName;                ///< stable, file-facing name (`"FMaterialAsset"`)
	std::uint32_t                  SchemaVersion = 1;       ///< bumped when a field is added / removed
	std::size_t                    Size          = 0;       ///< `sizeof(T)`
	std::size_t                    Alignment     = 1;       ///< `alignof(T)`

	/// @brief The fields in DECLARATION order (the order a codec writes them in).
	std::vector<FReflectFieldDesc> Fields;

	/// @brief Finds a field by name, or returns `nullptr`. Linear: a reflected type has tens of fields.
	[[nodiscard]] const FReflectFieldDesc* FindField(std::string_view FieldName) const noexcept;
};

/// @brief Finds one field of this description by its stable name.
inline const FReflectFieldDesc* FReflectTypeDesc::FindField(std::string_view FieldName) const noexcept
{
	for (const FReflectFieldDesc& Field : Fields)
	{
		if (Field.Name == FieldName)
		{
			return &Field;
		}
	}
	return nullptr;
}

/// @brief The process-wide reflection table (`Reflect.dll`), reached through `GetReflectRegistry()`.
///
/// Every query is thread-safe and returns a VALUE SNAPSHOT; there is deliberately no API that hands out
/// a pointer into the table, because a concurrent `UnregisterType` (or a plugin unload) would turn it
/// into a dangling read.
class IReflectRegistry
{
public:
	virtual ~IReflectRegistry() = default;

	/// @brief Publishes `Desc` (copied). Rejects a null id, an empty name or size, a field that escapes
	///        the type's extent, a type-id or type-name collision.
	/// @return `true` only when the table now contains the type.
	virtual bool RegisterType(FReflectTypeDesc Desc) = 0;

	/// @brief Removes the type owned by `TypeId`.
	/// @return `false` when no such type is registered.
	virtual bool UnregisterType(const void* TypeId) = 0;

	/// @brief Copies the descriptor of `TypeId` into `OutDesc`.
	/// @return `false` (leaving `OutDesc` untouched) when the type is not registered.
	[[nodiscard]] virtual bool GetTypeDesc(const void* TypeId, FReflectTypeDesc& OutDesc) const = 0;

	/// @brief Copies the descriptor named `TypeName` into `OutDesc` (the name a file carries).
	/// @return `false` (leaving `OutDesc` untouched) when the name is not registered.
	[[nodiscard]] virtual bool GetTypeDescByName(std::string_view TypeName,
		FReflectTypeDesc& OutDesc) const = 0;

	/// @brief Whether `TypeId` is registered (an O(n) lookup over the table).
	[[nodiscard]] virtual bool HasType(const void* TypeId) const noexcept = 0;

	/// @brief A snapshot of every registered descriptor, in registration order.
	[[nodiscard]] virtual std::vector<FReflectTypeDesc> ListTypes() const = 0;

	/// @brief How many types are registered right now.
	[[nodiscard]] virtual std::size_t GetTypeCount() const noexcept = 0;
};

/// @brief The reflection table, or `nullptr` when `Reflect.dll` is not installed.
[[nodiscard]] inline IReflectRegistry* GetReflectRegistry() noexcept
{
	return GetService<IReflectRegistry>();
}

/// @brief `AlwaysFalse<M>` -- the standard dependent-false trick, so an unsupported field type fails
///        at instantiation time with the message below instead of at declaration time.
template <typename>
inline constexpr bool KReflectAlwaysFalse = false;

/// @brief Recognizes `std::vector<E, A>` and extracts `E`.
template <typename T>
struct TReflectIsVector : std::false_type
{
	using ElementType = void;
};

/// @brief The `std::vector<E, A>` specialization (`ElementType` is `E`).
template <typename E, typename A>
struct TReflectIsVector<std::vector<E, A>> : std::true_type
{
	using ElementType = E;
};

/// @brief Maps a member type onto its `EReflectFieldType` (`Struct` for any other class type).
template <typename M>
[[nodiscard]] constexpr EReflectFieldType DeduceReflectFieldType() noexcept
{
	if constexpr (std::is_same_v<M, bool>)
	{
		return EReflectFieldType::Bool;
	}
	else if constexpr (std::is_same_v<M, std::int32_t>)
	{
		return EReflectFieldType::Int32;
	}
	else if constexpr (std::is_same_v<M, std::uint32_t>)
	{
		return EReflectFieldType::UInt32;
	}
	else if constexpr (std::is_same_v<M, std::int64_t>)
	{
		return EReflectFieldType::Int64;
	}
	else if constexpr (std::is_same_v<M, std::uint64_t>)
	{
		return EReflectFieldType::UInt64;
	}
	else if constexpr (std::is_same_v<M, float>)
	{
		return EReflectFieldType::Float;
	}
	else if constexpr (std::is_same_v<M, double>)
	{
		return EReflectFieldType::Double;
	}
	else if constexpr (std::is_same_v<M, std::string>)
	{
		return EReflectFieldType::String;
	}
	else if constexpr (std::is_enum_v<M>)
	{
		return EReflectFieldType::Enum;
	}
	else if constexpr (TReflectIsVector<M>::value)
	{
		return EReflectFieldType::Array;
	}
	else if constexpr (std::is_class_v<M>)
	{
		return EReflectFieldType::Struct;
	}
	else
	{
		static_assert(KReflectAlwaysFalse<M>,
			"Reflect: this member type is not supported by the fluent builder (only bool / int32 / uint32 / "
			"int64 / uint64 / float / double / std::string / enum / std::vector<Elem> / a reflected class; "
			"use FieldVec2/FieldVec3/FieldVec4/FieldGuid/FieldEnum/FieldStruct/FieldArray for the rest)");
		return EReflectFieldType::Bool;
	}
}

/// @brief The stateless `Array` operations for `std::vector<E>` (this is what makes `Array` type-erased).
template <typename E>
[[nodiscard]] inline FReflectArrayOps MakeReflectArrayOps() noexcept
{
	FReflectArrayOps Ops;
	Ops.GetSize = [](const void* VecPtr) noexcept -> std::size_t
	{
		return static_cast<const std::vector<E>*>(VecPtr)->size();
	};
	Ops.Resize = [](void* VecPtr, std::size_t NewCount)
	{
		static_cast<std::vector<E>*>(VecPtr)->resize(NewCount);
	};
	Ops.GetElement = [](void* VecPtr, std::size_t Index) noexcept -> void*
	{
		auto* Vector = static_cast<std::vector<E>*>(VecPtr);
		return (Vector != nullptr && Index < Vector->size())
			? static_cast<void*>(std::addressof((*Vector)[Index]))
			: nullptr;
	};
	Ops.GetElementConst = [](const void* VecPtr, std::size_t Index) noexcept -> const void*
	{
		const auto* Vector = static_cast<const std::vector<E>*>(VecPtr);
		return (Vector != nullptr && Index < Vector->size())
			? static_cast<const void*>(std::addressof((*Vector)[Index]))
			: nullptr;
	};
	return Ops;
}

/// @brief The header-only, macro-free C++20 fluent builder for `TReflectTypeDesc`.
///
/// ```cpp
/// Maho::TReflectTypeBuilder<FMaterialAsset>("FMaterialAsset", 1)
///     .Field("Name", &FMaterialAsset::Name)
///     .FieldVec4("BaseColor", &FMaterialAsset::BaseColor)
///     .FieldVec3("EmissiveColor", &FMaterialAsset::EmissiveColor)
///     .Field("Metallic", &FMaterialAsset::Metallic, { .MinValue = 0.0f, .MaxValue = 1.0f, .bHasRange = true })
///     .Field("bDoubleSided", &FMaterialAsset::bDoubleSided)
///     .FieldGuid("AlbedoTextureGuid", &FMaterialAsset::AlbedoTextureGuid)
///     .Register(Reflect);   // `Reflect` may be `IReflectRegistry*` (a null probe registers nothing)
/// ```
///
/// `T` must be default-constructible: every offset is measured on a local instance, which is what keeps
/// the builder correct for structs with `std::string` / `std::vector` members (non-standard layout).
template <typename T>
class TReflectTypeBuilder
{
	static_assert(std::is_default_constructible_v<T>,
		"TReflectTypeBuilder<T> measures field offsets on a default-constructed local T, so T must be "
		"default-constructible (this is what keeps it UB-free for std::string / std::vector members)");

public:
	/// @brief Starts a descriptor for `T`.
	/// @param InTypeName      Stable, file-facing name (what `Archive` writes as `"$type"`).
	/// @param InSchemaVersion Bumped whenever a field is added / removed (feeds schema evolution).
	explicit TReflectTypeBuilder(std::string_view InTypeName, std::uint32_t InSchemaVersion = 1)
	{
		Desc.TypeId        = TypeToken<T>();
		Desc.TypeName      = std::string(InTypeName);
		Desc.SchemaVersion = InSchemaVersion;
		Desc.Size          = sizeof(T);
		Desc.Alignment     = alignof(T);
	}

	/// @brief Sets the schema version (chainable alternative to the constructor argument).
	TReflectTypeBuilder& WithSchemaVersion(std::uint32_t InSchemaVersion) noexcept
	{
		Desc.SchemaVersion = InSchemaVersion;
		return *this;
	}

	/// @brief Declares one field, deducing its `EReflectFieldType` from the member pointer's type.
	///
	/// `std::vector<E>` becomes `Array` (with `ElementType` / `ArrayOps` filled in) and any other class
	/// type becomes `Struct` (`SubTypeId == TypeToken<M>()`). `Vec2/3/4` and `Guid` must use their own
	/// helpers, because their semantic meaning is the byte layout, not the C++ type name.
	template <typename M>
	TReflectTypeBuilder& Field(std::string_view Name, M T::* Member, FReflectFieldMeta Meta = {})
	{
		if constexpr (TReflectIsVector<M>::value)
		{
			return FieldArray(Name, Member, std::move(Meta));
		}
		else
		{
			FReflectFieldDesc Field = MakeField(Name, Member, DeduceReflectFieldType<M>(), sizeof(M),
				std::move(Meta));
			if constexpr (DeduceReflectFieldType<M>() == EReflectFieldType::Struct)
			{
				Field.SubTypeId = TypeToken<M>();
			}
			Desc.Fields.push_back(std::move(Field));
			return *this;
		}
	}

	/// @brief Declares a 2-float field (`FVec2`-shaped: 8 contiguous bytes, `X` at +0 and `Y` at +4).
	template <typename M>
	TReflectTypeBuilder& FieldVec2(std::string_view Name, M T::* Member, FReflectFieldMeta Meta = {})
	{
		static_assert(std::is_trivially_copyable_v<M> && sizeof(M) == 2 * sizeof(float),
			"FieldVec2 needs a trivially copyable member of exactly two contiguous floats (FVec2)");
		return AddFixedField(Name, Member, EReflectFieldType::Vec2, sizeof(M), std::move(Meta));
	}

	/// @brief Declares a 3-float field (`FVec3`-shaped: 12 contiguous bytes).
	template <typename M>
	TReflectTypeBuilder& FieldVec3(std::string_view Name, M T::* Member, FReflectFieldMeta Meta = {})
	{
		static_assert(std::is_trivially_copyable_v<M> && sizeof(M) == 3 * sizeof(float),
			"FieldVec3 needs a trivially copyable member of exactly three contiguous floats (FVec3)");
		return AddFixedField(Name, Member, EReflectFieldType::Vec3, sizeof(M), std::move(Meta));
	}

	/// @brief Declares a 4-float field (`FVec4`-shaped: 16 contiguous bytes).
	template <typename M>
	TReflectTypeBuilder& FieldVec4(std::string_view Name, M T::* Member, FReflectFieldMeta Meta = {})
	{
		static_assert(std::is_trivially_copyable_v<M> && sizeof(M) == 4 * sizeof(float),
			"FieldVec4 needs a trivially copyable member of exactly four contiguous floats (FVec4)");
		return AddFixedField(Name, Member, EReflectFieldType::Vec4, sizeof(M), std::move(Meta));
	}

	/// @brief Declares a 128-bit guid field (`FAssetGuid`-shaped: `High` at +0, `Low` at +8).
	template <typename M>
	TReflectTypeBuilder& FieldGuid(std::string_view Name, M T::* Member, FReflectFieldMeta Meta = {})
	{
		static_assert(std::is_trivially_copyable_v<M> && sizeof(M) == 16,
			"FieldGuid needs a trivially copyable 16-byte member (two uint64_t halves, High then Low)");
		return AddFixedField(Name, Member, EReflectFieldType::Guid, sizeof(M), std::move(Meta));
	}

	/// @brief Declares an `enum` field, with the value -> name table a UI / a JSON document needs.
	template <typename M>
	TReflectTypeBuilder& FieldEnum(std::string_view Name, M T::* Member,
		std::vector<FReflectEnumEntry> Entries, FReflectFieldMeta Meta = {})
	{
		static_assert(std::is_enum_v<M>, "FieldEnum needs an enum member");
		static_assert(sizeof(M) <= 8, "FieldEnum supports 1 / 2 / 4 / 8 byte enumerations");
		FReflectFieldDesc Field = MakeField(Name, Member, EReflectFieldType::Enum, sizeof(M), std::move(Meta));
		Field.EnumEntries = std::move(Entries);
		Desc.Fields.push_back(std::move(Field));
		return *this;
	}

	/// @brief Declares a nested reflected struct field (`SubTypeId == TypeToken<M>()`).
	template <typename M>
	TReflectTypeBuilder& FieldStruct(std::string_view Name, M T::* Member, FReflectFieldMeta Meta = {})
	{
		static_assert(std::is_class_v<M>, "FieldStruct needs a class member");
		FReflectFieldDesc Field = MakeField(Name, Member, EReflectFieldType::Struct, sizeof(M), std::move(Meta));
		Field.SubTypeId = TypeToken<M>();
		Desc.Fields.push_back(std::move(Field));
		return *this;
	}

	/// @brief Declares a `std::vector<E>` field (the element type is deduced from the member type).
	template <typename M>
	TReflectTypeBuilder& FieldArray(std::string_view Name, M T::* Member, FReflectFieldMeta Meta = {})
	{
		static_assert(TReflectIsVector<M>::value, "FieldArray needs a std::vector<E> member");
		using Element = typename TReflectIsVector<M>::ElementType;
		static_assert(!std::is_same_v<Element, bool>,
			"std::vector<bool> is a bitset, not an array: use std::vector<std::uint8_t> instead");

		FReflectFieldDesc Field = MakeField(Name, Member, EReflectFieldType::Array, sizeof(M), std::move(Meta));
		Field.ElementType = DeduceReflectFieldType<Element>();
		Field.ElementSize = sizeof(Element);
		if constexpr (DeduceReflectFieldType<Element>() == EReflectFieldType::Struct)
		{
			Field.SubTypeId = TypeToken<Element>();
		}
		Field.ArrayOps = MakeReflectArrayOps<Element>();
		Desc.Fields.push_back(std::move(Field));
		return *this;
	}

	/// @brief Publishes the descriptor into `Registry`.
	/// @return Whatever `IReflectRegistry::RegisterType` answered (`false` on a collision / invalid desc).
	bool Register(IReflectRegistry& Registry) const
	{
		return Registry.RegisterType(Desc);
	}

	/// @brief Publishes the descriptor, or does nothing when the optional plugin is absent.
	/// @return `true` only when the type was actually registered.
	bool Register(IReflectRegistry* Registry) const
	{
		return Registry != nullptr && Registry->RegisterType(Desc);
	}

	/// @brief The descriptor as built so far (read-only, e.g. for a unit test to inspect offsets).
	[[nodiscard]] const FReflectTypeDesc& GetDesc() const noexcept
	{
		return Desc;
	}

private:
	/// @brief Measures `Member`'s byte offset on a default-constructed local `T` -- never through a null
	///        pointer, so non-standard-layout structs (`std::string` / `std::vector` members) are legal.
	template <typename M>
	[[nodiscard]] FReflectFieldDesc MakeField(std::string_view Name, M T::* Member,
		EReflectFieldType FieldType, std::size_t Size, FReflectFieldMeta Meta) const
	{
		T Dummy{};
		const auto* Base = reinterpret_cast<const std::byte*>(std::addressof(Dummy));
		const auto* Slot = reinterpret_cast<const std::byte*>(std::addressof(Dummy.*Member));

		FReflectFieldDesc Field;
		Field.Name      = std::string(Name);
		Field.FieldType = FieldType;
		Field.Offset    = static_cast<std::size_t>(Slot - Base);
		Field.Size      = Size;
		if (Meta.DisplayName.empty())
		{
			Meta.DisplayName = Field.Name;
		}
		Field.Meta = std::move(Meta);
		return Field;
	}

	/// @brief The `Vec2/3/4` / `Guid` path: the byte layout IS the type, so only the size is recorded.
	template <typename M>
	[[nodiscard]] TReflectTypeBuilder& AddFixedField(std::string_view Name, M T::* Member,
		EReflectFieldType FieldType, std::size_t Size, FReflectFieldMeta Meta)
	{
		Desc.Fields.push_back(MakeField(Name, Member, FieldType, Size, std::move(Meta)));
		return *this;
	}

	FReflectTypeDesc Desc;
};

} // namespace Maho