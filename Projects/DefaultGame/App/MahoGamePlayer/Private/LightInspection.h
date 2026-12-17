/// Light-scene inspection uses production views and grid consumption.
/// Binary offsets are in bytes, record widths and lengths in u32s.
#pragma once

#include "ViewCullingInspection.h"

namespace Maho::Inspection::Published
{
inline void DescribeLights(std::ostream& Out,const FSceneLightCatalog& Catalog,U32 Slots,U32 LightsPerTile)
{
	using namespace GpuScene;
	Out << std::format(
		R"("lightGrid":{{"version":{},"lightVersion":{},"slots":{},"lightsPerTile":{},"tileSize":{},)"
		R"("headerWords":{},"entryWords":{},"tileWords":{},"pixelWords":{},"lightWords":{},"lights":)",
		KLightGridVersion,KLightVersion,Slots,LightsPerTile,KLightTileSize,
		KLightGridHeaderWords,KLightGridEntryWords,KLightTileWords,KLightPixelWords,KLightWords);
	Array(Out,Catalog.Defaults(),[&](const FLight& L)
	{
		Out << std::format(
			R"({{"lightId":{},"id":{},"lightType":{},"intensityUnit":{},"intensityUnitAuthored":{},"castShadow":{},)"
			R"("position":[{},{},{}],"direction":[{},{},{}],"color":[{},{},{}],"intensity":{},"radius":{},)"
			R"("sourceRadiusMeters":{},"innerConeDegrees":{},"outerConeDegrees":{},"volumetricScatteringIntensity":{}}})",
			JsonQuoted(Catalog.Name(L.Id)),L.Id,L.LightType,L.IntensityUnit,L.IntensityUnitAuthored,L.CastShadow,
			L.Position.X,L.Position.Y,L.Position.Z,L.Direction.X,L.Direction.Y,L.Direction.Z,L.Color.X,L.Color.Y,L.Color.Z,
			L.Intensity,L.Radius,L.SourceRadiusMeters,L.InnerConeDegrees,L.OuterConeDegrees,L.VolumetricScatteringIntensity);
	});
	Out << "},";
}

inline void EmitLights(std::ostream& Out,const GpuScene::FLightFrame& L)
{
	Out << std::format(
		R"(,"lightScene":{{"snapshot":{},"session":{},"revision":{},"uploadedBytes":{},"capacity":{},)"
		R"("highWater":{},"live":{},"retiring":{},"reused":{},"writes":)",
		L.Snapshot,L.Session,L.Revision,L.UploadedBytes,L.Capacity,L.HighWater,L.Live,L.Retiring,L.Reused);
	Array(Out,L.Writes,[&](const auto& W)
	{
		Out << std::format(R"({{"slot":{},"generation":{},"lastUse":{},"retiredAt":{},"removed":{}}})",
			W.Slot,W.Generation,W.LastUse,W.RetiredAt,W.Removed);
	});
	Out << '}';
}

template<class TReport>
bool EmitLightGrid(std::ostream& Out,const GpuScene::FLightGridFrame& Frame,
	const GpuScene::FLightGridResult& G,TReport& Report)
{
	Report.ReadbackBytes += Frame.ReadbackBytes;
	Out << std::format(
		R"(,"lightGrid":{{"version":{},"view":{},"width":{},"height":{},"sceneSnapshot":{},"geometrySnapshot":{},)"
		R"("textureSnapshot":{},"revision":{},"highWater":{},"live":{},"tileCapacity":{},"fault":{},)"
		R"("directional":{},"sky":{},"local":{},"rejected":{},"activeTiles":{},"overflowTiles":{},)"
		R"("covered":{},"overflowPixels":{},"tileCandidates":{},"localTests":{},"hits":{},"shadowHits":{},)"
		R"("readbackBytes":{},"tableWords":{},"gridWords":{},"pixelsWords":{},"header":)",
		G.Version,G.View,G.Width,G.Height,G.SceneSnapshot,G.GeometrySnapshot,G.TextureSnapshot,G.Revision,
		G.HighWater,G.Live,G.TileCapacity,G.Fault,G.Directional,G.Sky,G.Local,G.Rejected,G.ActiveTiles,
		G.OverflowTiles,G.Covered,G.OverflowPixels,G.TileCandidates,G.LocalTests,G.Hits,G.ShadowHits,
		Frame.ReadbackBytes,G.Table.size(),G.Grid.size(),G.Pixels.size());
	Words(Out,G.Header);
	if (Frame.Inspect && Report.Dump && Report.Error.empty())
	{
		const auto Block = [&](std::string_view Name,const auto& Data)
		{
			if (!Report.Error.empty()) return;
			Out << ",\"" << Name << "Offset\":" << Report.DumpBytes;
			(void)Report.Write(Data);
		};
		Block("table",G.Table);
		Block("grid",G.Grid);
		Block("pixels",G.Pixels);
	}
	Out << '}';
	return Report.Error.empty();
}

template<class TReport>
bool EmitDirectLight(std::ostream& Out,const GpuScene::FDirectFrame& Frame,
	const GpuScene::FDirectResult& L,TReport& Report)
{
	Report.ReadbackBytes += Frame.ReadbackBytes;
	Out << std::format(
		R"(,"directLight":{{"version":{},"view":{},"width":{},"height":{},"sceneSnapshot":{},"geometrySnapshot":{},)"
		R"("textureSnapshot":{},"revision":{},"highWater":{},"live":{},"tileCapacity":{},"fault":{},)"
		R"("covered":{},"withNormal":{},"backFacing":{},"mirrored":{},"outside":{},"overflow":{},)"
		R"("unresolved":{},"coincident":{},"lit":{},"consumed":{},"directionalTests":{},"localTests":{},)"
		R"("contributions":{},"readbackBytes":{},"termsWords":{},"pixelsWords":{},"header":)",
		L.Version,L.View,L.Width,L.Height,L.SceneSnapshot,L.GeometrySnapshot,L.TextureSnapshot,L.Revision,
		L.HighWater,L.Live,L.TileCapacity,L.Fault,L.Covered,L.WithNormal,L.BackFacing,L.Mirrored,L.Outside,
		L.Overflow,L.Unresolved,L.Coincident,L.Lit,L.Consumed,L.DirectionalTests,L.LocalTests,L.Contributions,
		Frame.ReadbackBytes,L.Terms.size(),L.Pixels.size());
	Words(Out,L.Header);
	if (Frame.Inspect && Report.Dump && Report.Error.empty())
	{
		Out << R"(,"termsOffset":)" << Report.DumpBytes;
		if (Report.Write(L.Terms))
		{
			Out << R"(,"pixelsOffset":)" << Report.DumpBytes;
			(void)Report.Write(L.Pixels);
		}
	}
	Out << '}';
	return Report.Error.empty();
}

// The direct evaluator owns the one combined readback lane. Its bytes
// were charged once by EmitDirectLight, including these optional blocks.
template<class TReport>
bool EmitShadow(std::ostream& Out,const GpuScene::FDirectFrame& Frame,
	const GpuScene::FDirectResult& L,TReport& Report,U64& Requests)
{
	Requests += L.ShadowHeader[21];
	Out << std::format(
		R"(,"shadow":{{"bufferWords":{},"termsWords":{},"pixelsWords":{},"header":)",
		L.Shadow.size(),L.ShadowTerms.size(),L.ShadowPixels.size());
	Words(Out,L.ShadowHeader);
	Out << R"(,"report":)";
	Words(Out,L.ShadowReport);
	if (Frame.Inspect && Report.Dump && Report.Error.empty())
	{
		Out << R"(,"bufferOffset":)" << Report.DumpBytes;
		if (Report.Write(L.Shadow))
		{
			Out << R"(,"termsOffset":)" << Report.DumpBytes;
			if (Report.Write(L.ShadowTerms))
			{
				Out << R"(,"pixelsOffset":)" << Report.DumpBytes;
				(void)Report.Write(L.ShadowPixels);
			}
		}
	}
	Out << '}';
	if (Frame.Vsm.Budget.Pages)
	{
		Out << std::format(R"(,"vsm":{{"metaWords":{},"depthWords":{},"header":)",L.Vsm.Meta.size(),L.Vsm.Depth.size());
		Words(Out,L.Vsm.Header);
		if (Frame.Inspect && Report.Dump && Report.Error.empty())
		{
			Out << R"(,"metaOffset":)" << Report.DumpBytes;
			if (Report.Write(L.Vsm.Meta))
			{
				Out << R"(,"depthOffset":)" << Report.DumpBytes;
				if (!L.Vsm.Depth.empty()) (void)Report.Write(L.Vsm.Depth);
			}
		}
		Out << '}';
	}
	return Report.Error.empty();
}

inline void DescribeIndirect(std::ostream& Out,const GpuScene::FSkySource& Sky)
{
	using namespace GpuScene;
	Out << std::format(
		R"("indirectLight":{{"version":{},"headerWords":{},"pixelWords":{},"present":{},)"
		R"("color":[{},{},{}],"lower":[{},{},{}],"intensity":{}}},)",
		KIndirectVersion,KIndirectHeaderWords,KIndirectPixelWords,Sky.Present,
		Sky.Color.X,Sky.Color.Y,Sky.Color.Z,Sky.Lower.X,Sky.Lower.Y,Sky.Lower.Z,Sky.Intensity);
}

template<class TReport>
bool EmitIndirectLight(std::ostream& Out,const GpuScene::FIndirectFrame& Frame,
	const GpuScene::FIndirectResult& L,TReport& Report)
{
	Report.ReadbackBytes += Frame.ReadbackBytes;
	Out << std::format(
		R"(,"indirectLight":{{"version":{},"view":{},"width":{},"height":{},"sceneSnapshot":{},"geometrySnapshot":{},)"
		R"("textureSnapshot":{},"revision":{},"skyRevision":{},"present":{},"fault":{},"covered":{},"withNormal":{},)"
		R"("indirectLit":{},"consumed":{},"combinedLit":{},"directLit":{},"evaluatedPixels":{},"composedPixels":{},)"
		R"("readbackBytes":{},"irradianceWords":{},"pixelsWords":{},"header":)",
		L.Version,L.View,L.Width,L.Height,L.SceneSnapshot,L.GeometrySnapshot,L.TextureSnapshot,
		L.Revision,L.Sky.Revision,L.Sky.Present,L.Fault,L.Covered,L.WithNormal,L.IndirectLit,L.Consumed,
		L.CombinedLit,L.DirectLit,L.EvaluatedPixels,L.ComposedPixels,Frame.ReadbackBytes,L.Irradiance.size(),L.Pixels.size());
	Words(Out,L.Header);
	if (Frame.Inspect && Report.Dump && Report.Error.empty())
	{
		Out << R"(,"irradianceOffset":)" << Report.DumpBytes;
		if (Report.Write(L.Irradiance))
		{
			Out << R"(,"pixelsOffset":)" << Report.DumpBytes;
			(void)Report.Write(L.Pixels);
		}
	}
	Out << '}';
	return Report.Error.empty();
}
} // namespace Maho::Inspection::Published
