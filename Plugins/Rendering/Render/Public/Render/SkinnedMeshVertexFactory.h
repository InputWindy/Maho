/// @file
/// @brief `FSkinnedMeshVertexFactory` -- the SKINNED vertex-binding policy (task W1B.2, audit item M46).
///
/// This is the factory `Plugins/Rendering/Render/Public/Render/VertexFactory.h` reserved two attribute slots for:
/// `EVertexAttributeType::BoneIndices` (location 6, `UInt32` packing 4 x uint8) and
/// `EVertexAttributeType::BoneWeights` (location 7, `Float4`) are BOUND here, and
/// `EVertexAttributeType::PreviousPosition` (location 9) is the velocity half of the same record.
///
/// Two geometry SHAPES, one policy (`ESkinnedMeshVertexSourceType`):
///   1. `SkinnedCache` -- the ONE interleaved `FGpuSkinnedVertex` stream the compute skinning pass wrote
///      (`CurrPosition` @ 0, `PrevPosition` @ 16, `CurrNormal` @ 32, `CurrTangent` @ 48; stride 64). The
///      draw reads the current frame's deformed attributes at `location = 0/1/3` and the PREVIOUS
///      frame's position at `location = 9`, so a velocity / TAA pass never touches the bone palette.
///   2. `SourceStreams` -- the static bind-pose streams plus the packed bone indices / weights, for a
///      vertex shader that skins on the fly (or a CPU-side pre-skinned upload). Here the two reserved
///      attributes are bound directly.
///
/// Pass contract (`EVertexFactoryPassType`):
///   | Pass           | Attributes bound (in this order, compact binding slots)                      |
///   |----------------|---------------------------------------------------------------------------------|
///   | `Default`      | Position, Normal, Tangent, [UV0 when the geometry carries it]                    |
///   |                | + BoneIndices, BoneWeights for the `SourceStreams` shape                        |
///   | `PositionOnly` | Position                                                                        |
///   | `Velocity`     | Position, PreviousPosition                                                      |
///
/// @note UV0 is OPTIONAL and comes from wherever the geometry says: `FGpuSkinnedVertex` does not carry a
///       UV (skinning never moves one), so a `SkinnedCache` draw that needs texture coordinates adds the
///       mesh's STATIC uv stream to the same `FMeshGeometry` (8 streams are available) and points
///       `Elements[UV0].StreamIndex` at it. `BuildSkinnedGeometry` deliberately does not invent that
///       stream: it describes the cache it owns, and only the caller knows the mesh's UV layout.
/// @note A `SkinnedCache` geometry is validated with `IsSkinnedCacheLayoutConformant` before anything is
///       bound: the previous position is read at a FIXED byte offset, so a stride or element offset that
///       disagrees with the Animation ABI must be a clean rejection, not a draw with garbage vertices.
///
/// Why header-only (and why this file has no `.cpp`): an `IVertexFactory` is a POLICY object owned by
/// whoever registers it, and its vtable lives in that module. Keeping the implementation `inline` lets a
/// consumer (a project plugin, a sample, a test) instantiate it in its own translation unit while
/// `Render.dll` exports nothing new and no `.lib` is imported.
///
/// The motion-vector half of the contract is CPU-side and pure (`FSkinnedMotionVectorContract` +
/// `BuildSkinnedScreenMotionVector`): it consumes exactly the two positions the compute pass produced,
/// so a TAA consumer can be graded without a device.
#pragma once

#include <Animation/GpuSkinningTypes.h>
#include <Core/Base/TypeToken.h>
#include <Math/IMath.h>
#include <Render/VertexFactory.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief The process-unique type token of `FSkinnedMeshVertexFactory` (`TypeToken<...>()`).
/// @note A tag (not the class itself) so `GetTypeId()` can be answered by a `constexpr`-friendly call
///       from every module: `InternTypeToken` interns the same spelling across DLLs.
struct FSkinnedMeshVertexFactoryTag;

/// @brief Where a skinned draw's vertex data comes from.
enum class ESkinnedMeshVertexSourceType : std::uint8_t
{
	/// @brief Static bind-pose streams + `BoneIndices` / `BoneWeights` (VS skinning or a CPU pre-skin).
	SourceStreams = 0,
	/// @brief ONE interleaved `FGpuSkinnedVertex` stream -- the compute skinning cache (the fast path).
	SkinnedCache  = 1,
};

/// @brief Everything a motion-vector / TAA consumer needs for ONE skinned draw, in pure value form.
///
/// The current and the previous position of a vertex come from the SAME `FGpuSkinnedVertex`, so the
/// transform pair below is the only extra state a velocity pass needs: the object's current and previous
/// `LocalToWorld` (a character that moved/rotated between frames) and the two view-projections (a camera
/// that moved). Jitter is carried in PIXELS because that is how the TAA pass injects it.
struct FSkinnedMotionVectorContract
{
	FMat4         CurrentLocalToWorld{};
	FMat4         PreviousLocalToWorld{};
	FMat4         CurrentViewProj{};
	FMat4         PreviousViewProj{};
	FRHIExtent2D  Viewport{};
	FVec2         CurrentJitterPixels{};
	FVec2         PreviousJitterPixels{};
	/// @brief `false` (the default) means "no previous frame": every velocity is reported as zero,
	///        which is the documented "a stale motion vector is worse than no motion" rule.
	bool          bHasPreviousFrame = false;
};

/// @brief The skinned vertex factory: one pass-type -> attribute walk shared by `BuildInputLayout` and
///        `BindStreams`, so the pipeline state and the draw state can never disagree.
class FSkinnedMeshVertexFactory final : public IVertexFactory
{
public:
	/// @brief Builds the factory for one geometry shape.
	/// @param InSourceType `SkinnedCache` for the compute output, `SourceStreams` for bind-pose streams.
	explicit FSkinnedMeshVertexFactory(
		ESkinnedMeshVertexSourceType InSourceType = ESkinnedMeshVertexSourceType::SkinnedCache) noexcept
		: SourceType(InSourceType)
	{
	}

	/// @brief The interleaved stride of one `FGpuSkinnedVertex` (`64` bytes).
	[[nodiscard]] static constexpr std::uint32_t GetSkinnedVertexStride() noexcept
	{
		return KGpuSkinnedVertexStride;
	}

	/// @brief The geometry shape this instance binds.
	[[nodiscard]] ESkinnedMeshVertexSourceType GetSourceType() const noexcept
	{
		return SourceType;
	}

	// ── IVertexFactory ────────────────────────────────────────────────────────────────────────

	[[nodiscard]] const void* GetTypeId() const noexcept override
	{
		return TypeToken<FSkinnedMeshVertexFactoryTag>();
	}

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return (SourceType == ESkinnedMeshVertexSourceType::SkinnedCache) ? "SkinnedMeshVertexFactory"
																		  : "SkinnedMeshVertexFactory.Source";
	}

	[[nodiscard]] bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const noexcept override
	{
		// Allocation-free on purpose: this is the `noexcept` question a caller asks before it commits to a
		// pipeline, and a `std::vector` here could throw out of a `noexcept` override.
		if (!Geometry.IsValid())
		{
			return false;
		}
		if (SourceType == ESkinnedMeshVertexSourceType::SkinnedCache && !IsSkinnedCacheLayoutConformant(Geometry))
		{
			return false;
		}

		std::array<std::uint32_t, FMeshGeometry::KMaxStreams> StreamOfBinding{};
		const std::uint32_t BindingCount = ResolveBindingStreams(Geometry, PassType, StreamOfBinding);
		if (BindingCount == 0u)
		{
			return false;
		}
		for (std::uint32_t Binding = 0; Binding < BindingCount; ++Binding)
		{
			if (StreamOfBinding[Binding] >= Geometry.StreamCount
				|| !Geometry.Streams[StreamOfBinding[Binding]].IsValid())
			{
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] bool BuildInputLayout(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const override
	{
		OutLayout.Bindings.clear();
		OutLayout.Attributes.clear();
		return ResolveLayout(Geometry, PassType, OutLayout.Bindings, OutLayout.Attributes);
	}

	bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const override
	{
		if (!Geometry.IndexBuffer.IsValid())
		{
			return false;
		}

		std::vector<FRHIVertexBinding>   Bindings;
		std::vector<FRHIVertexAttribute> Attributes;
		if (!ResolveLayout(Geometry, PassType, Bindings, Attributes))
		{
			return false;
		}

		// The compact binding slot a stream landed on is recomputed from the SAME walk, so the draw state
		// and the pipeline state can never disagree about which stream feeds which location.
		std::array<std::uint32_t, FMeshGeometry::KMaxStreams> StreamOfBinding{};
		const std::uint32_t Count = ResolveBindingStreams(Geometry, PassType, StreamOfBinding);
		if (Count != Bindings.size())
		{
			return false;
		}
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			const FVertexStream& Stream = Geometry.Streams[StreamOfBinding[Index]];
			Commands.BindVertexBuffer(Bindings[Index].Binding, Stream.Buffer, Stream.Offset);
		}
		Commands.BindIndexBuffer(Geometry.IndexBuffer, 0, Geometry.bIndex32);
		return true;
	}

	// ── Layout construction helpers (what the compute pass + a caller use to build the geometry) ────

	/// @brief Writes the FOUR `FVertexStreamElement`s of one `FGpuSkinnedVertex` stream, in ABI order.
	///
	/// Element order is (Position @ 0, PreviousPosition @ 16, Normal @ 32, Tangent @ 48) and every
	/// attribute points at `StreamIndex` with the format `GetVertexAttributeFormat` freezes. The offsets
	/// come from `offsetof` on the Animation POD, never from a hand-written number.
	/// @return Number of elements written (`4`), or `0` when `OutElements` is too small.
	[[nodiscard]] static std::uint32_t MakeSkinnedCacheElements(std::uint32_t StreamIndex,
		std::span<FVertexStreamElement> OutElements) noexcept
	{
		if (OutElements.size() < 4u)
		{
			return 0u;
		}
		const auto Add = [StreamIndex](FVertexStreamElement& Element, EVertexAttributeType Type,
							 std::uint32_t Offset) noexcept
		{
			Element.AttributeType = Type;
			Element.StreamIndex   = StreamIndex;
			Element.Format        = GetVertexAttributeFormat(Type);
			Element.Offset        = Offset;
		};

		Add(OutElements[0], EVertexAttributeType::Position,
			static_cast<std::uint32_t>(offsetof(FGpuSkinnedVertex, CurrPosition)));
		Add(OutElements[1], EVertexAttributeType::PreviousPosition,
			static_cast<std::uint32_t>(offsetof(FGpuSkinnedVertex, PrevPosition)));
		Add(OutElements[2], EVertexAttributeType::Normal,
			static_cast<std::uint32_t>(offsetof(FGpuSkinnedVertex, CurrNormal)));
		Add(OutElements[3], EVertexAttributeType::Tangent,
			static_cast<std::uint32_t>(offsetof(FGpuSkinnedVertex, CurrTangent)));
		return 4u;
	}

	/// @brief Whether `Geometry` really is an interleaved `FGpuSkinnedVertex` stream (offsets + stride).
	///
	/// A `SkinnedCache` factory reads `PrevPosition` at a FIXED byte offset, so a geometry whose stride or
	/// element offset disagrees with the Animation ABI would draw garbage instead of failing. Every shape
	/// check is done here, once, and `SupportsGeometry` / `BindStreams` both derive from it.
	[[nodiscard]] static bool IsSkinnedCacheLayoutConformant(const FMeshGeometry& Geometry) noexcept
	{
		const FVertexStreamElement* Position = Geometry.FindElement(EVertexAttributeType::Position);
		if (Position == nullptr || Position->StreamIndex >= Geometry.StreamCount)
		{
			return false;
		}
		const FVertexStream& Stream = Geometry.Streams[Position->StreamIndex];
		if (!Stream.IsValid() || Stream.Stride != KGpuSkinnedVertexStride || Position->Offset != 0u)
		{
			return false;
		}

		const struct
		{
			EVertexAttributeType Type;
			std::uint32_t        Offset;
		} Expected[] = {
			{ EVertexAttributeType::PreviousPosition,
				static_cast<std::uint32_t>(offsetof(FGpuSkinnedVertex, PrevPosition)) },
			{ EVertexAttributeType::Normal,
				static_cast<std::uint32_t>(offsetof(FGpuSkinnedVertex, CurrNormal)) },
			{ EVertexAttributeType::Tangent,
				static_cast<std::uint32_t>(offsetof(FGpuSkinnedVertex, CurrTangent)) },
		};
		for (const auto& Entry : Expected)
		{
			const FVertexStreamElement* Element = Geometry.FindElement(Entry.Type);
			if (Element == nullptr)
			{
				continue; // absent is legal for a PositionOnly / velocity-only draw
			}
			if (Element->StreamIndex != Position->StreamIndex || Element->Offset != Entry.Offset
				|| Element->Format != GetVertexAttributeFormat(Entry.Type))
			{
				return false;
			}
		}
		return true;
	}

	// ── Motion-vector contract (the CPU half of "expose both frames to TAA") ───────────────────────

	/// @brief Clips one local-space position through `LocalToWorld` then `ViewProj` (`clip = VP * W * p`).
	[[nodiscard]] static FVec4 ProjectSkinnedLocalPosition(const FMat4& ViewProj,
		const FMat4& LocalToWorld, const FVec3& LocalPosition) noexcept
	{
		return ViewProj * (LocalToWorld * FVec4{ LocalPosition, 1.0f });
	}

	/// @brief Screen-space velocity, in PIXELS, between the current and the previous skinned position.
	///
	/// `OutVelocityPixels` is `(dx, dy)` in the viewport's pixel space with the JITTER DELTA REMOVED, so a
	/// TAA pass that jitters its projection gets the true scene motion. `false` means "no previous frame,
	/// or a degenerate projection": nothing was written and the caller must treat the velocity as zero.
	[[nodiscard]] static bool BuildSkinnedScreenMotionVector(const FSkinnedMotionVectorContract& Contract,
		const FVec3& CurrentLocalPosition, const FVec3& PreviousLocalPosition, FVec2& OutVelocityPixels) noexcept
	{
		if (!Contract.bHasPreviousFrame || Contract.Viewport.Width == 0u || Contract.Viewport.Height == 0u)
		{
			return false;
		}
		const float HalfWidth  = 0.5f * static_cast<float>(Contract.Viewport.Width);
		const float HalfHeight = 0.5f * static_cast<float>(Contract.Viewport.Height);

		const FVec4 CurrClip = ProjectSkinnedLocalPosition(Contract.CurrentViewProj,
			Contract.CurrentLocalToWorld, CurrentLocalPosition);
		const FVec4 PrevClip = ProjectSkinnedLocalPosition(Contract.PreviousViewProj,
			Contract.PreviousLocalToWorld, PreviousLocalPosition);
		if (!(std::fabs(CurrClip.W) > 1.0e-8f) || !(std::fabs(PrevClip.W) > 1.0e-8f))
		{
			return false;
		}

		// NDC -> pixels is `* 0.5 * extent`; the jitter (already in pixels) is subtracted afterwards, so it
		// never leaks into the scene velocity a temporal filter integrates.
		OutVelocityPixels.X = (HalfWidth * ((CurrClip.X / CurrClip.W) - (PrevClip.X / PrevClip.W)))
			- (Contract.CurrentJitterPixels.X - Contract.PreviousJitterPixels.X);
		OutVelocityPixels.Y = (HalfHeight * ((CurrClip.Y / CurrClip.W) - (PrevClip.Y / PrevClip.W)))
			- (Contract.CurrentJitterPixels.Y - Contract.PreviousJitterPixels.Y);
		return std::isfinite(OutVelocityPixels.X) && std::isfinite(OutVelocityPixels.Y);
	}

private:
	/// @brief One attribute of a pass contract, in the order it must be bound.
	struct FAttributeRequirement
	{
		EVertexAttributeType AttributeType;
		/// @brief Appended only when the geometry carries it (an optional attribute never fails a pass).
		bool                 bOptional;
	};

	/// @brief The attribute contract of one (shape, pass type) pair -- the WHOLE policy of this factory.
	[[nodiscard]] std::span<const FAttributeRequirement> GetPassContract(
		EVertexFactoryPassType PassType) const noexcept
	{
		using A = EVertexAttributeType;

		// `Default` over the COMPUTE OUTPUT: the deformed geometry plus, when present, the static UV
		// stream (skinning never moves a UV, so it stays in the bind-pose stream).
		static constexpr std::array<FAttributeRequirement, 4> KCacheDefault{ {
			{ A::Position, false },
			{ A::Normal, false },
			{ A::Tangent, false },
			{ A::UV0, true },
		} };
		// `Default` over the BIND-POSE streams: the two reserved skinning attributes are bound here.
		static constexpr std::array<FAttributeRequirement, 6> KSourceDefault{ {
			{ A::Position, false },
			{ A::Normal, false },
			{ A::Tangent, false },
			{ A::UV0, true },
			{ A::BoneIndices, false },
			{ A::BoneWeights, false },
		} };
		// The depth / shadow contract: ONE attribute, 12 B of the 64 B record.
		static constexpr std::array<FAttributeRequirement, 1> KPositionOnly{ {
			{ A::Position, false },
		} };
		// The velocity contract: the current and the previous frame of the SAME vertex.
		static constexpr std::array<FAttributeRequirement, 2> KVelocity{ {
			{ A::Position, false },
			{ A::PreviousPosition, false },
		} };

		switch (PassType)
		{
		case EVertexFactoryPassType::PositionOnly: return KPositionOnly;
		case EVertexFactoryPassType::Velocity:     return KVelocity;
		case EVertexFactoryPassType::Default:
			return (SourceType == ESkinnedMeshVertexSourceType::SkinnedCache) ? std::span<const FAttributeRequirement>(KCacheDefault)
																			 : std::span<const FAttributeRequirement>(KSourceDefault);
		}
		return {};
	}

	/// @brief The compact binding slot each required attribute's stream lands on, in binding order.
	///
	/// Recomputes the walk `ResolveLayout` performs (the "first time a stream is seen it gets the next
	/// free slot" rule) and returns the count. `OutStreamOfBinding` must hold `KMaxStreams` entries.
	[[nodiscard]] std::uint32_t ResolveBindingStreams(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType,
		std::array<std::uint32_t, FMeshGeometry::KMaxStreams>& OutStreamOfBinding) const noexcept
	{
		static constexpr std::uint32_t KUnassignedSlot = 0xFFFFFFFFu;
		std::array<std::uint32_t, FMeshGeometry::KMaxStreams> Slots{};
		Slots.fill(KUnassignedSlot);
		for (auto& Entry : OutStreamOfBinding)
		{
			Entry = KUnassignedSlot;
		}

		const std::span<const FAttributeRequirement> Contract = GetPassContract(PassType);
		std::uint32_t Count = 0u;
		for (const FAttributeRequirement& Required : Contract)
		{
			const FVertexStreamElement* Element = Geometry.FindElement(Required.AttributeType);
			if (Element == nullptr || Element->StreamIndex >= Geometry.StreamCount)
			{
				if (Required.bOptional)
				{
					continue;
				}
				return 0u;
			}
			if (Slots[Element->StreamIndex] == KUnassignedSlot)
			{
				if (Count >= FMeshGeometry::KMaxStreams)
				{
					return 0u;
				}
				Slots[Element->StreamIndex] = Count;
				OutStreamOfBinding[Count]   = Element->StreamIndex;
				++Count;
			}
		}
		return Count;
	}

	/// @brief Resolves the whole pipeline layout for one (shape, pass type) pair.
	[[nodiscard]] bool ResolveLayout(const FMeshGeometry& Geometry, EVertexFactoryPassType PassType,
		std::vector<FRHIVertexBinding>& OutBindings,
		std::vector<FRHIVertexAttribute>& OutAttributes) const
	{
		OutBindings.clear();
		OutAttributes.clear();

		if (!Geometry.IsValid())
		{
			return false;
		}
		if (SourceType == ESkinnedMeshVertexSourceType::SkinnedCache && !IsSkinnedCacheLayoutConformant(Geometry))
		{
			return false;
		}

		std::array<std::uint32_t, FMeshGeometry::KMaxStreams> StreamOfBinding{};
		const std::uint32_t BindingCount = ResolveBindingStreams(Geometry, PassType, StreamOfBinding);
		if (BindingCount == 0u)
		{
			return false;
		}

		// One binding per participating stream (a repeat of the same stream reuses its slot).
		for (std::uint32_t Binding = 0; Binding < BindingCount; ++Binding)
		{
			const FVertexStream& Stream = Geometry.Streams[StreamOfBinding[Binding]];
			if (!Stream.IsValid())
			{
				OutBindings.clear();
				OutAttributes.clear();
				return false;
			}
			OutBindings.push_back(FRHIVertexBinding{ Binding, Stream.Stride, Stream.bPerInstance });
		}

		const std::span<const FAttributeRequirement> Contract = GetPassContract(PassType);
		for (const FAttributeRequirement& Required : Contract)
		{
			const FVertexStreamElement* Element = Geometry.FindElement(Required.AttributeType);
			if (Element == nullptr || Element->StreamIndex >= Geometry.StreamCount)
			{
				if (Required.bOptional)
				{
					continue;
				}
				OutBindings.clear();
				OutAttributes.clear();
				return false;
			}
			const std::uint32_t Slot = StreamSlot(StreamOfBinding, BindingCount, Element->StreamIndex);
			if (Slot == KUnassignedSlotValue)
			{
				OutBindings.clear();
				OutAttributes.clear();
				return false;
			}
			OutAttributes.push_back(FRHIVertexAttribute{ GetVertexAttributeLocation(Required.AttributeType),
				Slot, Element->Format, Element->Offset });
		}

		return !OutBindings.empty() && !OutAttributes.empty();
	}

	static constexpr std::uint32_t KUnassignedSlotValue = 0xFFFFFFFFu;

	[[nodiscard]] static std::uint32_t StreamSlot(
		const std::array<std::uint32_t, FMeshGeometry::KMaxStreams>& StreamOfBinding,
		std::uint32_t BindingCount, std::uint32_t StreamIndex) noexcept
	{
		for (std::uint32_t Binding = 0; Binding < BindingCount; ++Binding)
		{
			if (StreamOfBinding[Binding] == StreamIndex)
			{
				return Binding;
			}
		}
		return KUnassignedSlotValue;
	}

	ESkinnedMeshVertexSourceType SourceType = ESkinnedMeshVertexSourceType::SkinnedCache;
};

} // namespace Maho
