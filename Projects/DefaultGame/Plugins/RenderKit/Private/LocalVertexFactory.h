/// @file
/// @brief `RenderKit.dll`'s standard vertex factory: the SoA four-stream `Default` layout and the
///        single-stream `PositionOnly` layout (depth prepass / shadow map).
///
/// This is a PRIVATE header on purpose: `FLocalVertexFactory` is an implementation of the public
/// `IVertexFactory` interface, so a consumer names it through
/// `GetRenderKit()->GetLocalVertexFactory()` / `FindVertexFactory(TypeToken<FLocalVertexFactoryTag>())`
/// and never through a C++ type that would drag `RenderKit.dll` into its PE import table.
#pragma once

#include <Render/VertexFactory.h>

namespace Maho::RenderKit
{

/// @brief The standard vertex factory: bounds a standard mesh to 4 SoA streams, compacts the streams
///        per pass TYPE, and binds exactly what it laid out.
///
/// `Default` contracts (the 4-stream contract of a standard mesh shader):
///   - `Location 0` <- `Position` (Float3, 12 B stream),
///   - `Location 1` <- `Normal`   (Float3, 12 B stream),
///   - `Location 2` <- `UV0`      (Float2,  8 B stream),
///   - `Location 3` <- `Tangent`  (Float4, 16 B stream, w = handedness).
/// `PositionOnly` contracts (a depth / shadow pass pays 12 B per vertex and binds one buffer):
///   - `Location 0` <- `Position` only.
///
/// Both modes deduplicate by `StreamIndex`, so the same code produces 4 bindings for today's SoA
/// geometry and 1 binding for an interleaved geometry -- the difference is data, not logic.
class FLocalVertexFactory final : public IVertexFactory
{
public:
	FLocalVertexFactory()           = default;
	~FLocalVertexFactory() override = default;

	[[nodiscard]] const void*      GetTypeId() const noexcept override;
	[[nodiscard]] std::string_view GetName() const noexcept override;

	[[nodiscard]] bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const noexcept override;

	[[nodiscard]] bool BuildInputLayout(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const override;

	bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const override;
};

} // namespace Maho::RenderKit