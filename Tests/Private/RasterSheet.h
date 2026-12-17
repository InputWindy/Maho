/// One GPAG sheet and its section bindings, shared by raster and
/// per-pixel device tests. Camera faces -Z with finite reverse depth.
#pragma once

#include "VertexFactoryDevice.h"

namespace Maho::Test::RasterSheet
{
using namespace Maho::GpuScene;
namespace GH = GeometryBuilder::Hierarchy;
inline constexpr U64 Session = (23ull<<32)+17, Generation = (31ull<<32)+11;
inline constexpr FView Camera{47,0,{0,0,2},{0,0,0},KPi*0.5f,1,5,8,8,0};
inline constexpr U32 NearDepth = std::bit_cast<U32>(0.375f)+1, RearDepth = std::bit_cast<U32>(0.0625f)+1;

inline GH::FHierarchy Quad()
{
	GH::FHierarchy H;
	auto& L = H.Leaves;
	L.VertexCount = L.PositionCount = 4;
	L.TriangleCount = 2;
	L.ClusterCount = 1;
	auto& S = L.Sections.emplace_back();
	S.VertexCount = 4;
	S.TriangleCount = 2;
	S.MaterialSlotIndex = 7;
	S.StreamMask = S.SourceFlags = 4;
	auto& C = H.Clusters.emplace_back();
	constexpr FVec3 P[4]{{-1,-1,0},{1,-1,0},{1,1,0},{-1,1,0}};
	for (U32 I=0; I<4; ++I)
	{
		auto& V = C.Vertices.emplace_back();
		V.SourceVertex = V.PositionId = I;
		V.Position = P[I];
		V.Uv0 = {(P[I].X+1)/2,(1-P[I].Y)/2};
	}
	C.Triangles.push_back({0,0,{0,1,2}});
	C.Triangles.push_back({0,1,{0,2,3}});
	C.Bounds = GeometryBuilder::Detail::Measure(C);
	auto& N = H.Nodes.emplace_back();
	N.LodCenter = C.Bounds.Center;
	N.LodRadius = C.Bounds.Radius;
	H.Roots.push_back(0);
	return H;
}

enum EBindingType : U32 { Opaque, Equal, Below, Translucent, TwoSided, Leaf, Count };

inline FCatalog Catalog(bool Textured)
{
	FCatalog C;
	C.Instances = {{Session,1},{Session,2}};
	C.Geometries.push_back({Generation,{7}});
	for (U32 I=0; I<Count; ++I) C.BindingSets.push_back({0,{{7,I,{33,I}}}});
	C.Materials.resize(Count);
	for (auto I : {Equal,Below,Leaf})
	{
		auto& M = C.Materials[I];
		M.BlendModeType = 1;
		M.AlphaCutoff = 0.5f;
	}
	C.Materials[Equal].BaseColor.W = 0.5f;
	C.Materials[Below].BaseColor.W = std::nextafter(0.5f,0.f);
	C.Materials[Translucent].BlendModeType = 2;
	C.Materials[TwoSided].TwoSided = true;
	if (Textured) C.Materials[Leaf].Textures[0] = {0,0,Generation};
	return C;
}

inline FChange Plane(U32 Id,EBindingType Binding,float Distance)
{
	FChange C;
	C.EntityIndex = Id+1;
	C.EntityGeneration = 7;
	C.Instance = Id;
	C.BindingSet = Binding;
	C.Position.Z = Camera.Position.Z-Distance;
	C.Scale = {Distance,Distance,1};
	return C;
}

} // namespace Maho::Test::RasterSheet
