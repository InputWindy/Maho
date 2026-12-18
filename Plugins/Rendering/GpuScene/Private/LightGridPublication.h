/// Bind a tiled list and its camera constants to both of the original
/// publishers. Equal revision numbers in different scenes are unrelated.
#pragma once

#include <GpuScene/ILightGrid.h>
#include "DepthPublication.h"
#include "LightPublication.h"

namespace Maho::GpuScene::Detail::Lights
{
struct FGridWork
{
	U32 SceneLo{}, SceneHi{}, GeometryLo{}, GeometryHi{}, TextureLo{}, TextureHi{}, RevisionLo{}, RevisionHi{};
	U32 View{}, Width{}, Height{}, HighWater{}, Live{}, TileCapacity{}, Inspect{};
	FVec3 Eye, Right, Up, Forward;
	float ScaleX{}, ScaleY{}, DepthA{}, DepthB{};
	U32 PackedJitter{};
};

constexpr U32 Tiles(U32 Extent) { return Extent?1u+(Extent-1u)/KLightTileSize:0u; }
constexpr U64 GridWords(U32 Count,U32 HighWater,U32 TileCapacity)
{
	return KLightGridHeaderWords+3ull*HighWater*KLightGridEntryWords+Count*(U64(KLightTileWords)+TileCapacity);
}
constexpr U64 PixelWords(U32 Count,U32 HighWater,bool Inspect)
{
	return U64(Count)*(KLightPixelWords+(Inspect?(HighWater+31u)/32u:0u));
}

struct FGridSize
{
	U32 Groups{};
	U64 Grid{}, Pixels{};

	explicit FGridSize(const FLightGridFrame& F)
		: Groups(Tiles(F.Width)*Tiles(F.Height)), Grid(GridWords(Groups,F.HighWater,F.TileCapacity)),
		  Pixels(PixelWords(F.Width*F.Height,F.HighWater,F.Inspect)) {}
};

struct FGridRecording
{
	std::shared_ptr<const Depth::FDepthRecording> Source;
	std::shared_ptr<const FLightRecording> Lights;
	FLightGridFrame Published; // before attaching Recording
	FGridWork Work;
};

[[nodiscard]] inline bool MatchesGrid(IRDGBuilder& G,std::size_t Slot,const FView& Camera,
	const FDepthFrame& Source,const FLightFrame& Lights,FLightGridFrame Frame)
{
	const auto R = std::move(Frame.Recording);
	if (!R || R->Source!=Source.Recording || R->Lights!=Lights.Recording || R->Published!=Frame ||
		!Depth::MatchesDepth(G,Slot,Camera,Source) ||
		!MatchesLights(G,Slot,Source.Recording->Inputs->Scene,Lights)) return false;
	const FGridSize Size(Frame);
	return G.GetBufferSize(Frame.Table)==4ull*Lights.Capacity*KLightWords &&
		G.GetBufferSize(Frame.Grid)==4*Size.Grid && G.GetBufferSize(Frame.Pixels)==4*Size.Pixels;
}
} // namespace Maho::GpuScene::Detail::Lights
