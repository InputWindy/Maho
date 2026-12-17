/// Curved indexed GLB with UVs and tint for production GPAG tests.
#pragma once

#include "RenderAssetInputFixture.h"

#include <format>

namespace Maho::RenderInputFixture
{
template<unsigned KSide>
std::vector<std::byte> Grid()
{
	constexpr unsigned GridFaceCount = KSide*KSide*2;
	using namespace BinaryData;
	constexpr unsigned V = (KSide+1)*(KSide+1), Bytes = 24*V+12*GridFaceCount;
	std::string Json = std::format(
		R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[0]}}],"nodes":[{{"mesh":0}}],)"
		R"("meshes":[{{"primitives":[{{"attributes":{{"POSITION":0,"COLOR_0":1,"TEXCOORD_0":2,"TEXCOORD_1":2}},)"
		R"("indices":3,"material":1}}]}}],"materials":[{{}},{{}}],"buffers":[{{"byteLength":{}}}],)"
		R"("bufferViews":[{{"buffer":0,"byteLength":{}}}],"accessors":[)"
		R"({{"bufferView":0,"componentType":5126,"count":{},"type":"VEC3"}},)"
		R"({{"bufferView":0,"componentType":5121,"count":{},"type":"VEC4","normalized":true,"byteOffset":{}}},)"
		R"({{"bufferView":0,"componentType":5126,"count":{},"type":"VEC2","byteOffset":{}}},)"
		R"({{"bufferView":0,"componentType":5125,"count":{},"type":"SCALAR","byteOffset":{}}}]}})",
		Bytes,Bytes,V,V,12*V,V,16*V,3*GridFaceCount,24*V);
	while (Json.size()%4) Json.push_back(' ');
	const auto N = static_cast<unsigned>(Json.size());
	std::vector<std::byte> Out;
	for (auto Word : {0x46546C67u,2u,28u+N+Bytes,N,0x4E4F534Au}) AppendU32(Out,Word);
	for (char C : Json) AppendByte(Out,static_cast<std::uint8_t>(C));
	AppendU32(Out,Bytes);
	AppendU32(Out,0x004E4942u);
	for (unsigned I=0; I<V; ++I)
	{
		const float X = static_cast<float>(I%(KSide+1))/KSide, Y = static_cast<float>(I/(KSide+1))/KSide;
		for (auto P : {X,Y,(X*X+Y*Y)*0.25f}) AppendF32(Out,P);
	}
	for (unsigned I=0; I<V; ++I) AppendU32(Out,0xffffffffu);
	for (unsigned I=0; I<V; ++I)
	{
		AppendF32(Out,static_cast<float>(I%(KSide+1))/KSide);
		AppendF32(Out,static_cast<float>(I/(KSide+1))/KSide);
	}
	for (unsigned Y=0; Y<KSide; ++Y)
		for (unsigned X=0; X<KSide; ++X)
		{
			const unsigned A = Y*(KSide+1)+X;
			for (auto I : {A,A+1,A+KSide+1,A+1,A+KSide+2,A+KSide+1}) AppendU32(Out,I);
		}
	return Out;
}

} // namespace Maho::RenderInputFixture
