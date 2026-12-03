/// @file
/// @brief `FJimaoVertexFactory` implementation: one pass-type -> attribute walk shared by
///        `BuildInputLayout` (the pipeline state) and `BindStreams` (the draw state), so the two can
///        never disagree about which compact binding slot a stream landed on.

#include "JimaoVertexFactory.h"

#include <Core/Base/TypeToken.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::JimaoRender
{

namespace
{

/// @brief One attribute of a pass type's contract, in binding order.
struct FPassAttribute
{
	EVertexAttributeType AttributeType;
};

/// @brief The attribute contract of one pass type (this table IS the whole policy of the factory).
[[nodiscard]] std::span<const FPassAttribute> GetPassAttributes(EVertexFactoryPassType PassType) noexcept
{
	// `Default`: the seven-attribute 《几猫》 contract. The locations are `GetVertexAttributeLocation`'s
	// canonical 1:1 mapping (position 0, normal 1, uv0 2, tangent 3, colour 5, bone indices 6, bone
	// weights 7), which is exactly what `JimaoRenderShaders.h`'s scene vertex stage declares.
	static constexpr std::array<FPassAttribute, 7> KDefault{ {
		{ EVertexAttributeType::Position },
		{ EVertexAttributeType::Normal },
		{ EVertexAttributeType::UV0 },
		{ EVertexAttributeType::Tangent },
		{ EVertexAttributeType::Color },
		{ EVertexAttributeType::BoneIndices },
		{ EVertexAttributeType::BoneWeights },
	} };
	// `PositionOnly`: the shadow-map contract -- one binding, one attribute, 12 B per vertex.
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
	std::vector<FRHIVertexBinding>   Bindings;
	std::vector<FRHIVertexAttribute> Attributes;
	/// @brief `BindingStreamIndex[Binding]` = which `FMeshGeometry::Streams` entry that slot binds.
	std::vector<std::uint32_t>       BindingStreamIndex;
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
			// All-or-nothing: a partially bound layout would leave a shader input undefined, which is a
			// validation error at draw time instead of a clean skip here.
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
			Slot                              = static_cast<std::uint32_t>(OutLayout.Bindings.size());
			StreamSlots[Element->StreamIndex] = Slot;
			OutLayout.Bindings.push_back(FRHIVertexBinding{ Slot, Stream.Stride, Stream.bPerInstance });
			OutLayout.BindingStreamIndex.push_back(Element->StreamIndex);
		}
		OutLayout.Attributes.push_back(FRHIVertexAttribute{
			GetVertexAttributeLocation(Required.AttributeType), Slot, Element->Format, Element->Offset });
	}

	return !OutLayout.Bindings.empty() && !OutLayout.Attributes.empty();
}

} // namespace

const void* FJimaoVertexFactory::GetTypeId() const noexcept
{
	return TypeToken<FJimaoVertexFactoryTag>();
}

std::string_view FJimaoVertexFactory::GetName() const noexcept
{
	return "JimaoVertexFactory";
}

bool FJimaoVertexFactory::SupportsGeometry(const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType) const noexcept
{
	FResolvedLayout Layout;
	return ResolveLayout(Geometry, PassType, Layout);
}

bool FJimaoVertexFactory::BuildInputLayout(const FMeshGeometry& Geometry,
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

bool FJimaoVertexFactory::BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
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

} // namespace Maho::JimaoRender