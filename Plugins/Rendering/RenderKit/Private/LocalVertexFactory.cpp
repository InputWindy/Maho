/// @file
/// @brief Implementation of `FLocalVertexFactory`: one pass-type -> attribute walk shared by
///        `BuildInputLayout` and `BindStreams`, so the pipeline state and the draw state can never
///        disagree about which compact binding slot a stream landed on.
///
/// The compact-slot rule (the only non-obvious part): a pass type names an ORDERED list of attributes.
/// Walking that list, the first time a `StreamIndex` is seen it receives the next free RHI binding slot;
/// a repeat of the same stream reuses it. With today's SoA geometry (one attribute per stream) this is
/// the identity mapping `stream i -> binding i`. With an interleaved geometry it collapses to ONE
/// binding holding several attributes at different `Offset`s -- no code change, only different data.

#include "LocalVertexFactory.h"

#include <Core/Base/TypeToken.h>
#include <RenderKit/IRenderKit.h>

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::RenderKit
{

namespace
{

/// @brief One attribute of a pass type's contract, in binding order.
struct FPassAttribute
{
	EVertexAttributeType AttributeType;
};

/// @brief The attribute contract of one pass type (the table is the whole policy of this factory).
[[nodiscard]] std::span<const FPassAttribute> GetPassAttributes(EVertexFactoryPassType PassType) noexcept
{
	// `Default`: position, normal, uv0, tangent -- the exact 1:1 match with the standard VS
	// (`location = 0..3`, see `GetVertexAttributeLocation`).
	static constexpr std::array<FPassAttribute, 4> KDefault{ {
		{ EVertexAttributeType::Position },
		{ EVertexAttributeType::Normal },
		{ EVertexAttributeType::UV0 },
		{ EVertexAttributeType::Tangent },
	} };
	// `PositionOnly`: the depth / shadow contract -- one binding, one attribute, 12 B per vertex.
	static constexpr std::array<FPassAttribute, 1> KPositionOnly{ {
		{ EVertexAttributeType::Position },
	} };

	switch (PassType)
	{
	case EVertexFactoryPassType::Default:      return KDefault;
	case EVertexFactoryPassType::PositionOnly: return KPositionOnly;
	}
	return {};
}

/// @brief Sentinel of "this stream has no binding slot yet".
inline constexpr std::uint32_t KUnassignedSlot = 0xFFFFFFFFu;

/// @brief A fully resolved layout: the pipeline state PLUS the stream each binding came from.
struct FResolvedLayout
{
	std::vector<FRHIVertexBinding> Bindings;
	std::vector<FRHIVertexAttribute> Attributes;
	/// @brief `BindingStreamIndex[Binding]` = which `FMeshGeometry::Streams` entry that slot binds.
	std::vector<std::uint32_t> BindingStreamIndex;
};

/// @brief Resolves `Geometry` for `PassType`; `false` (and a cleared output) when it cannot serve it.
[[nodiscard]] bool ResolveLayout(const FMeshGeometry& Geometry, EVertexFactoryPassType PassType,
	FResolvedLayout& OutLayout)
{
	OutLayout.Bindings.clear();
	OutLayout.Attributes.clear();
	OutLayout.BindingStreamIndex.clear();

	if (!Geometry.IsValid())
	{
		return false;
	}

	const std::span<const FPassAttribute> Contract = GetPassAttributes(PassType);
	if (Contract.empty())
	{
		return false;
	}

	std::array<std::uint32_t, FMeshGeometry::KMaxStreams> StreamSlots{};
	StreamSlots.fill(KUnassignedSlot);

	for (const FPassAttribute& Required : Contract)
	{
		const FVertexStreamElement* Element = Geometry.FindElement(Required.AttributeType);
		if (Element == nullptr || Element->StreamIndex >= Geometry.StreamCount)
		{
			// A pass type is all-or-nothing: a partially bound layout would leave a shader input
			// undefined, which is a validation error at draw time instead of a clean skip here.
			OutLayout.Bindings.clear();
			OutLayout.Attributes.clear();
			OutLayout.BindingStreamIndex.clear();
			return false;
		}

		const FVertexStream& Stream = Geometry.Streams[Element->StreamIndex];
		if (!Stream.IsValid())
		{
			OutLayout.Bindings.clear();
			OutLayout.Attributes.clear();
			OutLayout.BindingStreamIndex.clear();
			return false;
		}

		std::uint32_t Slot = StreamSlots[Element->StreamIndex];
		if (Slot == KUnassignedSlot)
		{
			Slot = static_cast<std::uint32_t>(OutLayout.Bindings.size());
			StreamSlots[Element->StreamIndex] = Slot;
			OutLayout.Bindings.push_back(
				FRHIVertexBinding{ Slot, Stream.Stride, Stream.bPerInstance });
			OutLayout.BindingStreamIndex.push_back(Element->StreamIndex);
		}
		OutLayout.Attributes.push_back(FRHIVertexAttribute{
			GetVertexAttributeLocation(Required.AttributeType), Slot, Element->Format, Element->Offset });
	}

	return !OutLayout.Bindings.empty() && !OutLayout.Attributes.empty();
}

} // namespace

const void* FLocalVertexFactory::GetTypeId() const noexcept
{
	return TypeToken<FLocalVertexFactoryTag>();
}

std::string_view FLocalVertexFactory::GetName() const noexcept
{
	return "LocalVertexFactory";
}

bool FLocalVertexFactory::SupportsGeometry(const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType) const noexcept
{
	FResolvedLayout Layout;
	return ResolveLayout(Geometry, PassType, Layout);
}

bool FLocalVertexFactory::BuildInputLayout(const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const
{
	OutLayout.Bindings.clear();
	OutLayout.Attributes.clear();

	FResolvedLayout Layout;
	if (!ResolveLayout(Geometry, PassType, Layout))
	{
		return false;
	}

	OutLayout.Bindings   = std::move(Layout.Bindings);
	OutLayout.Attributes = std::move(Layout.Attributes);
	return true;
}

bool FLocalVertexFactory::BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType) const
{
	FResolvedLayout Layout;
	if (!ResolveLayout(Geometry, PassType, Layout) || !Geometry.IndexBuffer.IsValid())
	{
		return false;
	}

	for (std::size_t Index = 0; Index < Layout.Bindings.size(); ++Index)
	{
		const FRHIVertexBinding& Binding = Layout.Bindings[Index];
		const FVertexStream&     Stream  = Geometry.Streams[Layout.BindingStreamIndex[Index]];
		Commands.BindVertexBuffer(Binding.Binding, Stream.Buffer, Stream.Offset);
	}
	Commands.BindIndexBuffer(Geometry.IndexBuffer, 0, Geometry.bIndex32);
	return true;
}

} // namespace Maho::RenderKit