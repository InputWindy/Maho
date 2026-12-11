/// @file
/// @brief The MULTI-STREAM mesh geometry the renderer uploads (`FMeshGeometry`) and the extensible
///        vertex factory (`IVertexFactory`) every render feature binds through.
///
/// Why this exists (and why a single interleaved vertex struct is not part of the engine): a modern
/// vertex pipeline is *several* buffers, not one. A depth prepass / shadow pass wants the position
/// stream only (12 B per vertex instead of 48), a normal-mapped opaque pass wants position + normal +
/// tangent + uv0 as four independent SoA streams (so an imported mesh is uploaded with zero CPU
/// repacking), and a future skinned or instanced pipeline wants streams this header has never heard of.
/// A hard-coded `Position / Normal / UV` struct in the public render interface makes all of that
/// impossible, so the vertex layout became DATA (`FMeshGeometry` + `FVertexStreamElement`) and the
/// binding POLICY became an interface (`IVertexFactory`).
///
/// Division of responsibility:
///   - `FMeshGeometry` = what the GPU actually holds: N vertex buffers with a stride, a set of
///     `(attribute -> stream, format, offset, location)` elements, one index buffer and the counts.
///     It is a pure value: every member is an 8-byte `FRHIBufferHandle`, so it crosses the DLL
///     boundary with no owning pointer and no `delete` in a foreign module.
///   - `IVertexFactory` = how a given pass TYPE maps that geometry onto a shader: it builds the
///     `FRHIVertexBinding` / `FRHIVertexAttribute` arrays (the pipeline state) and it binds the
///     streams (the draw state).
///
/// @note The engine registers NO factory: `FLocalVertexFactory` (the standard 4-stream / position-only
///       policy) lives in the project-side `RenderKit` plugin, and `FSkinnedMeshVertexFactory` (the
///       GPU-skinned cache policy, task W1B.2) lives in `Render/SkinnedMeshVertexFactory.h` — it is
///       header-only mechanism, so a consumer instantiates it in its own module. A project is free to
///       register a different one (skinning, instancing, a packed custom layout) and every feature above
///       it keeps working, because the pipeline state is DERIVED from the factory instead of written by
///       hand.
/// @note The one contract a `Default` pass assumes: a geometry either carries the four streams
///       (position, normal, tangent, uv0) or the uploader generated the missing ones, so a standard
///       factory's `Default` always produces exactly 4 bindings and 4 attributes matching a VS's
///       `location = 0..3`.
/// @note Beyond those four, the pipeline has a GENERIC extension layer: `KMaxAuxVertexSlots` auxiliary
///       slots (`AuxSlot0..3`) bound at `location = 3..6`, described by `FAuxVertexSlotDesc` -- physical
///       metadata only (`EAuxSlotInterpolationType` / `EAuxSlotTransformType`), never a business name.
///       A factory that does not know about them keeps binding the four `Default` streams unchanged, so
///       the layer is additive: what a slot MEANS is declared by the material that reads it.
#pragma once

#include <RHI/IRHI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief The semantic meaning of one vertex attribute (what a shader `location` receives).
///
/// This is the EXTENSION POINT of the vertex pipeline: `BoneIndices` / `BoneWeights` /
/// `PreviousPosition` / `Instance0` living here (instead of inside a factory) is what makes a skinning
/// or instancing factory possible without touching `IRender.h`.
/// @note Named `AttributeType`, never `Kind`: this is a type, not a resemblance.
enum class EVertexAttributeType : std::uint8_t
{
	Position    = 0, ///< Float3 (12 B) -- the only attribute a `PositionOnly` pass needs.
	Normal      = 1, ///< Float3 (12 B).
	Tangent     = 2, ///< Float4 (16 B: xyz = tangent, w = handedness +/-1).
	UV0         = 3, ///< Float2 (8 B).
	UV1         = 4, ///< Float2 (8 B) -- reserved.
	Color       = 5, ///< Float4 (16 B) -- reserved.
	/// @brief 4 bone indices packed into ONE `uint32` (`4 x uint8`, byte 0 = influence 0).
	/// @note Consumed by `FSkinnedMeshVertexFactory` (`location = 6`), which is the activation the two
	///       reserved slots below were always for. The GLSL side unpacks it exactly like
	///       `UnpackUintToUint4` in UE 5.6's `GpuSkinCommon.ush`.
	BoneIndices = 6,
	/// @brief 4 influence weights as `Float4` (16 B), index-aligned with `BoneIndices`.
	/// @note Consumed by `FSkinnedMeshVertexFactory` (`location = 7`).
	BoneWeights = 7,
	Instance0   = 8, ///< Per-instance custom stream 0 -- reserved for instancing.
	/// @brief The PREVIOUS frame's skinned position (`Float3`, 12 B) -- the velocity half of a skinned
	///        draw (`location = 9`, appended after `Instance0` so every earlier value is unchanged).
	///
	/// A GPU-skinned vertex already carries both frames in one interleaved record
	/// (`FGpuSkinnedVertex`), so a `Velocity` pass binds `Position` from it at offset 0 and
	/// `PreviousPosition` at offset 16 -- the motion-vector / TAA producer reads the pair without a
	/// second buffer, a second draw or a per-frame CPU copy.
	PreviousPosition = 9,
};

/// @brief The RHI vertex format an `EVertexAttributeType` is uploaded as.
[[nodiscard]] constexpr ERHIVertexFormat GetVertexAttributeFormat(EVertexAttributeType Type) noexcept
{
	switch (Type)
	{
	case EVertexAttributeType::Position:    return ERHIVertexFormat::Float3;
	case EVertexAttributeType::Normal:      return ERHIVertexFormat::Float3;
	case EVertexAttributeType::Tangent:     return ERHIVertexFormat::Float4;
	case EVertexAttributeType::UV0:         return ERHIVertexFormat::Float2;
	case EVertexAttributeType::UV1:         return ERHIVertexFormat::Float2;
	case EVertexAttributeType::Color:       return ERHIVertexFormat::Float4;
	case EVertexAttributeType::BoneIndices: return ERHIVertexFormat::UInt32;
	case EVertexAttributeType::BoneWeights: return ERHIVertexFormat::Float4;
	case EVertexAttributeType::Instance0:   return ERHIVertexFormat::Float4;
	case EVertexAttributeType::PreviousPosition: return ERHIVertexFormat::Float3;
	}
	return ERHIVertexFormat::Float3;
}

/// @brief The byte size of one `EVertexAttributeType` element (the stride of a SoA stream).
[[nodiscard]] constexpr std::uint32_t GetVertexAttributeByteSize(EVertexAttributeType Type) noexcept
{
	switch (Type)
	{
	case EVertexAttributeType::Position:    return 12;
	case EVertexAttributeType::Normal:      return 12;
	case EVertexAttributeType::Tangent:     return 16;
	case EVertexAttributeType::UV0:         return 8;
	case EVertexAttributeType::UV1:         return 8;
	case EVertexAttributeType::Color:       return 16;
	case EVertexAttributeType::BoneIndices: return 4;
	case EVertexAttributeType::BoneWeights: return 16;
	case EVertexAttributeType::Instance0:   return 16;
	case EVertexAttributeType::PreviousPosition: return 12;
	}
	return 12;
}

/// @brief One GPU vertex buffer of a mesh (an 8-byte handle + its stride; no owning pointer).
struct FVertexStream
{
	FRHIBufferHandle Buffer{};
	std::uint64_t    Offset       = 0;  ///< Byte offset of element 0 inside `Buffer`.
	std::uint32_t    Stride       = 0;  ///< Bytes per vertex (or per instance for a per-instance stream).
	bool             bPerInstance = false;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Buffer.IsValid() && Stride > 0;
	}
};

/// @brief The shader input location an `EVertexAttributeType` feeds (the canonical 1:1 mapping).
///
/// It is a property of the ATTRIBUTE TYPE, not of the pass: `PositionOnly` binds position at location 0
/// and `Default` binds position at location 0 too, so a shader that declares `location = 0` reads the
/// same data under either pass. Keeping the mapping here (instead of in a factory) is what lets two
/// factories agree without sharing code.
[[nodiscard]] constexpr std::uint32_t GetVertexAttributeLocation(EVertexAttributeType Type) noexcept
{
	switch (Type)
	{
	case EVertexAttributeType::Position:    return 0;
	case EVertexAttributeType::Normal:      return 1;
	case EVertexAttributeType::UV0:         return 2;
	case EVertexAttributeType::Tangent:     return 3;
	case EVertexAttributeType::UV1:         return 4;
	case EVertexAttributeType::Color:       return 5;
	case EVertexAttributeType::BoneIndices: return 6;
	case EVertexAttributeType::BoneWeights: return 7;
	case EVertexAttributeType::Instance0:   return 8;
	case EVertexAttributeType::PreviousPosition: return 9;
	}
	return 0;
}

// ── The GENERIC auxiliary vertex slot layer (`AuxSlot0..3`, `location = 3..6`) ────────────────────
//
// The historical `EVertexAttributeType` above is a CLOSED, semantically named set: every time a content
// pipeline wanted one more per-vertex channel it had to invent another enumerator AND another hard-coded
// meaning here (`UV1`, `Color`, ...). That is the wrong axis of extension -- a DCC operator pipeline emits
// `COLOR_0`, `TEXCOORD_1`, baked semantic masks (`[Curvature, AO, UpMask, Ground]`) and baked smooth
// outline normals from ONE generic mechanism, and the engine must not grow an enumerator per artist
// convention.
//
// So the extension strategy is inverted: FOUR generic slots whose PHYSICAL metadata is all the renderer
// knows --
//   * `EAuxSlotInterpolationType` -- the math a cluster-LOD (QEM) edge collapse must use, mirroring
//     `ENanoInterpolationType` in `<NanoMesh/INanoMesh.h>` 1:1, so the simplification of a mesh preserves
//     every slot with the correct rule instead of averaging unit vectors / discrete ids;
//   * `EAuxSlotTransformType` -- how the slot follows the object transform (`None` = a plain
//     scalar/mask/UV passthrough, `Direction` = by the normal matrix, `Tangent4` = `xyz` by the basis
//     matrix plus `w` times the mirror sign).
// The BUSINESS meaning (which slot is the tangent, which one is a vertex tint, which one is a semantic
// mask) is declared by the MATERIAL, never here: that is what stops a baked semantic mask from being
// silently multiplied into `BaseLinear` as if it were an RGB vertex colour.
//
// Physical format: a slot is ONE `Float4` stream per vertex (SoA). The fixed base layers
// (`location = 0..2`: position / normal / uv0) are unaffected, and the slots are lazily allocated
// downstream, so a mesh that uses no slot costs zero bytes of stream and zero bytes of bandwidth.

/// @brief How many generic auxiliary vertex slots a mesh may carry (`location = 3..6`).
inline constexpr std::uint32_t KMaxAuxVertexSlots = 4u;

/// @brief How one auxiliary slot is carried through a geometric simplification (a QEM edge collapse).
///
/// The ordinals are deliberately identical to `ENanoInterpolationType` (`<NanoMesh/INanoMesh.h>`), so the
/// mapping between the two headers is a value-preserving `static_cast` instead of a translation table that
/// can drift. `Render.dll` still does not depend on `NanoMesh`.
enum class EAuxSlotInterpolationType : std::uint8_t
{
	/// @brief Component-wise lerp (UVs, masks, arbitrary scalars).
	Linear              = 0,
	/// @brief Lerp the vector part then re-normalize (a DIRECTION: normals, outline normals).
	NormalizedDirection = 1,
	/// @brief Lerp `xyz` then re-normalize; keep the dominant endpoint's `w` (a tangent's handedness).
	TangentVec4         = 2,
	/// @brief Copy from the dominant endpoint without blending (ids, enums, packed indices).
	Discrete            = 3,
};

/// @brief How one auxiliary slot follows the instance's object -> world transform.
enum class EAuxSlotTransformType : std::uint8_t
{
	/// @brief Pass the value through untouched (masks, UVs, ids, packed data).
	None      = 0,
	/// @brief Transform the `xyz` part by the inverse-transpose (normal) matrix: a direction.
	Direction = 1,
	/// @brief Transform `xyz` by the basis matrix and multiply `w` by the mirror sign: a tangent frame.
	Tangent4  = 2,
};

/// @brief The physical description of one generic auxiliary slot: WHICH slot it is and HOW to handle it.
///
/// This is metadata only -- it carries no payload, because the payload is a GPU stream
/// (`FVertexStream` / `FVertexStreamUploadDesc`, one `Float4` stream per slot). A caller fills one struct per
/// populated slot and hands it alongside the geometry, so a pass that wants to read `aSlot{i}` knows the
/// location (`GetAuxSlotLocation`) and the CPU-side producer knows nothing about shaders.
struct FAuxVertexSlotDesc
{
	/// @brief The slot index in `[0, KMaxAuxVertexSlots)`; `location = 3 + SlotIndex`.
	std::uint8_t SlotIndex = 0;

	/// @brief The interpolation a simplification must apply to this slot.
	EAuxSlotInterpolationType InterpolationType = EAuxSlotInterpolationType::Linear;

	/// @brief How the slot follows the object transform.
	EAuxSlotTransformType TransformType = EAuxSlotTransformType::None;

	/// @brief How many of the four floats are meaningful (`1..4`); the rest are padding.
	std::uint8_t ComponentCount = 4;
};

/// @brief The shader input location an auxiliary slot index feeds: `AuxSlot0..3` -> `location = 3..6`.
///
/// The base layer is fixed and dense (`0` = position, `1` = normal, `2` = uv0), so the slots start right
/// after it and a shader can declare `layout(location = 3 + SLOT)` with a compile-time constant. `3` is
/// also where `EVertexAttributeType::Tangent` has always lived, which is not a coincidence: the tangent IS
/// `AuxSlot0`, and keeping the two mappings identical is what lets today's four-stream shaders keep working
/// while the slot layer grows underneath them.
[[nodiscard]] constexpr std::uint32_t GetAuxSlotLocation(std::uint32_t SlotIndex) noexcept
{
	return 3u + SlotIndex;
}

/// @brief One attribute of a mesh: which stream supplies it, how it is formatted and where.
///
/// `StreamIndex` indexes `FMeshGeometry::Streams`, NOT the RHI binding slot: a vertex factory is free
/// to compact, reorder or share streams when it derives the pipeline's `FRHIVertexBinding` list (that
/// is what keeps a future interleaved layout and today's SoA layout on the same interface).
struct FVertexStreamElement
{
	EVertexAttributeType AttributeType = EVertexAttributeType::Position;
	std::uint32_t        StreamIndex   = 0;
	ERHIVertexFormat     Format        = ERHIVertexFormat::Float3;
	std::uint32_t        Offset        = 0; ///< Byte offset of the attribute inside one stream element.
};

/// @brief Everything the GPU holds for one uploaded mesh: N vertex streams, the elements and indices.
///
/// A pure value type: fixed-capacity arrays of 8-byte handles, so it is copied freely across a DLL
/// boundary (that is why it has no `std::vector` and no owning pointer).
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
		return StreamCount > 0 && ElementCount > 0 && IndexBuffer.IsValid() && IndexCount > 0
			&& VertexCount > 0;
	}

	/// @brief The element feeding `Type`, or `nullptr` when this geometry does not carry it.
	[[nodiscard]] const FVertexStreamElement* FindElement(EVertexAttributeType Type) const noexcept
	{
		for (std::uint32_t Index = 0; Index < ElementCount && Index < KMaxElements; ++Index)
		{
			if (Elements[Index].AttributeType == Type)
			{
				return &Elements[Index];
			}
		}
		return nullptr;
	}

	/// @brief The stream backing `Type` (convenience for a factory / a diagnostic), or `nullptr`.
	[[nodiscard]] const FVertexStream* FindStream(EVertexAttributeType Type) const noexcept
	{
		const FVertexStreamElement* Element = FindElement(Type);
		if (Element == nullptr || Element->StreamIndex >= StreamCount)
		{
			return nullptr;
		}
		return &Streams[Element->StreamIndex];
	}
};

/// @brief One vertex stream to upload: raw bytes + the stride they are laid out with.
///
/// `Data.size()` MUST be exactly `VertexCount * Stride`: the uploader rejects a stream it cannot
/// interpret instead of uploading a truncated buffer.
struct FVertexStreamUploadDesc
{
	std::span<const std::byte> Data;
	std::uint32_t              Stride       = 0;
	bool                       bPerInstance = false;
};

/// @brief The upload request of ONE mesh: the streams, their elements, the indices and the counts.
///
/// This is the only shape in which geometry enters the renderer, so a caller that already owns SoA
/// CPU arrays wraps them with `std::as_bytes` and pays ZERO repacking on the way to
/// `vkCmdCopyBuffer`.
struct FMeshGeometryUploadDesc
{
	std::span<const FVertexStreamUploadDesc> Streams;
	std::span<const FVertexStreamElement>    Elements;
	std::span<const std::uint32_t>           Indices;
	std::uint32_t                            VertexCount = 0;
	std::string_view                         DebugName;
};

/// @brief Which vertex-input contract a draw uses (the pass TYPE, not the geometry's type).
///
/// Splitting the pass from the geometry is the whole point of the factory: the SAME `FMeshGeometry`
/// can be drawn as `Default` by the opaque pass and as `PositionOnly` by a depth prepass, without the
/// depth pass paying for three streams it never reads.
///
/// `Velocity` was APPENDED (`= 2`) so both pre-existing values keep the number they always had: a
/// factory that only knows `Default` / `PositionOnly` is free to reject it (every `IVertexFactory`
/// answers `false` for a pass it cannot serve), which is exactly what keeps this an extension instead of
/// a breaking change.
enum class EVertexFactoryPassType : std::uint8_t
{
	Default      = 0, ///< Position (loc 0) + Normal (loc 1) + UV0 (loc 2) + Tangent (loc 3).
	PositionOnly = 1, ///< Position (loc 0) ONLY -- depth prepass / shadow map (12 B per vertex).
	/// @brief Position (loc 0) + PreviousPosition (loc 9) -- the motion-vector / TAA velocity pass.
	///
	/// A velocity pass needs BOTH frames of the same vertex and nothing else, so it binds two
	/// attributes (24 B of the 64 B skinned record) instead of the four a `Default` opaque pass reads.
	/// @note This is the `EVertexFactoryPassType::PreviousPosition` slot the Wave-B animation
	///       architecture named; it is spelled `Velocity` because the pass is defined by what it
	///       PRODUCES (a screen-space velocity for TAA), not by which attribute it happens to read.
	Velocity     = 2,
};

/// @brief The pipeline vertex-input state a factory derived from a geometry + pass type.
struct FVertexInputLayout
{
	std::vector<FRHIVertexBinding>   Bindings;
	std::vector<FRHIVertexAttribute> Attributes;
};

/// @brief The vertex-binding policy of a pass type (implemented by a project-side factory, extensible).
///
/// A factory is DYNAMIC state owned by whoever registers it: the registering plugin owns the object and
/// `UnregisterVertexFactory` is the caller's promise that it still exists. That is why registration
/// stores a raw pointer and never deletes it, and why the registering module MUST unregister before it
/// unloads (the object's vtable lives in that module).
class IVertexFactory
{
public:
	virtual ~IVertexFactory() = default;

	/// @brief The process-unique type token of this factory (`TypeToken<Tag>()`), for lookup.
	[[nodiscard]] virtual const void* GetTypeId() const noexcept = 0;

	/// @brief A stable, human-readable name (logs / diagnostics).
	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief Whether this factory can bind `Geometry` for `PassType`.
	[[nodiscard]] virtual bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const noexcept = 0;

	/// @brief Derives the pipeline's vertex bindings / attributes for `Geometry` at `PassType`.
	/// @param OutLayout Cleared first; empty when the geometry cannot serve this pass type.
	/// @return `false` when a required attribute is missing, so a caller can skip the draw instead of
	///         creating a pipeline whose shader reads an unbound location.
	[[nodiscard]] virtual bool BuildInputLayout(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const = 0;

	/// @brief Binds the geometry's vertex streams and its index buffer for `PassType`.
	/// @return `false` when the geometry cannot serve this pass type (nothing was bound).
	/// @note The binding slots are the SAME compact slots `BuildInputLayout` produced, so the pipeline
	///       state and the draw state can never disagree.
	virtual bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const = 0;
};

} // namespace Maho