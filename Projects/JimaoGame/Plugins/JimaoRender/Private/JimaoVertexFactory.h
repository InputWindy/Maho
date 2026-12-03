/// @file
/// @brief `FJimaoVertexFactory` — 《几猫》's OWN `IVertexFactory`, owned by `JimaoRender.dll`.
///
/// Why the plugin registers its own policy instead of borrowing `RenderKit`'s: the project must stay
/// completely decoupled from `Projects/DefaultGame/` (`dumpbin /DEPENDENTS JimaoRender.dll` may only
/// name `MahoCore.dll` + the CRT + `KERNEL32.dll`), so the standard `FLocalVertexFactory` is not
/// reachable. It is also the right place for the policy: 《几猫》 draws a SEVEN-attribute vertex
/// contract (position / normal / uv0 / tangent / colour / bone indices / bone weights), which is what
/// lets ONE opaque pipeline serve both the static and the skinned draws.
#pragma once

#include <Render/VertexFactory.h>

#include <cstdint>
#include <string_view>

namespace Maho::JimaoRender
{

/// @brief The stable type identity of this factory (`TypeToken<FJimaoVertexFactoryTag>()`).
struct FJimaoVertexFactoryTag
{
};

/// @brief 《几猫》's vertex-binding policy: 7 attributes for `Default`, position only for `PositionOnly`.
///
/// The compact-slot rule is inherited from the engine's design: walking the pass type's ordered
/// attribute list, the first time a `StreamIndex` appears it takes the next free RHI binding slot, so
/// today's one-attribute-per-stream (SoA) geometry maps `stream i -> binding i` and an interleaved
/// geometry would collapse into one binding with several offsets — no code change, only data.
class FJimaoVertexFactory final : public IVertexFactory
{
public:
	[[nodiscard]] const void* GetTypeId() const noexcept override;
	[[nodiscard]] std::string_view GetName() const noexcept override;

	[[nodiscard]] bool SupportsGeometry(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const noexcept override;

	[[nodiscard]] bool BuildInputLayout(const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const override;

	bool BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
		EVertexFactoryPassType PassType = EVertexFactoryPassType::Default) const override;
};

} // namespace Maho::JimaoRender