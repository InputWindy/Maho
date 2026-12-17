#pragma once

#include <BinaryData/ByteStream.h>

#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>

namespace Maho::RenderInputFixture
{

inline constexpr std::string_view Manifest = R"({
	"worldName":"Fixture",
	"meshes":[
		{"meshId":"Mesh","glbPath":"mesh.glb","vertexSlotBindings":[
			{"slotIndex":1,"gltfAttribute":"COLOR_0","roleType":"BakedColor","interpolationType":"Linear","transformType":"None"},
			{"slotIndex":2,"gltfAttribute":"TEXCOORD_1"}]},
		{"meshId":"Unused","glbPath":"broken.glb"}],
	"textures":[{"textureId":"Tint","pngPath":"tint.png","srgb":true,"isNormalMap":false},
		{"textureId":"Unused","pngPath":"missing.png"}],
	"materials":[{"materialId":"Unused","albedoTextureId":"Unused"},
		{"materialId":"Leaf","albedoTextureId":"Tint","emissiveTextureId":"Tint","metallicFactor":0,
		"roughnessFactor":0,"blendModeType":"Masked","twoSided":true,"alphaCutoff":0.75,
		"tangentSlot":255,"vertexTintSlot":255,"outlineNormalSlot":255}],
	"instances":[{"instanceId":"A","meshId":"Mesh","materialIds":["Unused","Leaf"],"scale":[-1,1,1]},
		{"instanceId":"B","meshId":"Mesh","materialIds":["Unused","Leaf"],"position":[1,2,3]},
		{"instanceId":"Broken","meshId":"Unused","materialIds":["Unused"]}]
})";

inline constexpr std::string_view Glb = R"({
	"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],
	"nodes":[{"mesh":0,"scale":[-2,1,1],"translation":[3,0,0]}],
	"meshes":[{"primitives":[
		{"attributes":{"POSITION":0,"COLOR_0":1,"TEXCOORD_1":2,"TEXCOORD_0":2},"indices":3,"material":1},
		{"attributes":{"POSITION":0,"COLOR_0":1,"TEXCOORD_1":2},"material":1}
	]}],"materials":[{},{}],
	"buffers":[{"byteLength":76}],
	"bufferViews":[{"buffer":0,"byteLength":76}],
	"accessors":[
		{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},
		{"bufferView":0,"componentType":5121,"count":3,"type":"VEC4","normalized":true,"byteOffset":36},
		{"bufferView":0,"componentType":5126,"count":3,"type":"VEC2","byteOffset":48},
		{"bufferView":0,"componentType":5121,"count":3,"type":"SCALAR","byteOffset":72}]
})";

inline std::vector<std::byte> BuildGlb(std::string Text = std::string(Glb))
{
	using namespace BinaryData;
	while (Text.size() % 4) Text.push_back(' ');
	const auto Size = static_cast<std::uint32_t>(Text.size());
	std::vector<std::byte> Bytes;
	for (const auto V : { 0x46546C67u, 2u, Size + 104u, Size, 0x4E4F534Au }) AppendU32(Bytes, V);
	for (char C : Text) AppendByte(Bytes, static_cast<std::uint8_t>(C));
	AppendU32(Bytes, 76);
	AppendU32(Bytes, 0x004E4942u);
	for (const float V : { 0.f,0.f,0.f, 1.f,0.f,0.f, 0.f,1.f,0.f }) AppendF32(Bytes, V);
	for (const auto V : { 0xff0000ffu, 0xff00ff00u, 0xffff0000u }) AppendU32(Bytes, V);
	for (const float V : { 0.f,0.f, 1.f,0.f, 0.f,1.f }) AppendF32(Bytes, V);
	AppendU32(Bytes, 0x00020100u);
	return Bytes;
}

inline bool Save(const std::filesystem::path& Path, std::span<const std::byte> Data)
{
	std::ofstream File(Path, std::ios::binary | std::ios::trunc);
	File.write(reinterpret_cast<const char*>(Data.data()), static_cast<std::streamsize>(Data.size()));
	File.close();
	return static_cast<bool>(File);
}

inline bool SaveManifest(const std::filesystem::path& Root, std::string_view Text)
{
	return Save(Root / "world_scene_manifest.json", std::as_bytes(std::span(Text)));
}

inline bool Write(const std::filesystem::path& Root)
{
	// 2 x 2 RGBA, alpha values 17, 42, 128, 255. No encoder service required in the test process.
	constexpr std::uint8_t Png[] = {
		137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 0, 2,
		0, 0, 0, 2, 8, 6, 0, 0, 0, 114, 182, 13, 36, 0, 0, 0, 29, 73, 68, 65,
		84, 120, 1, 1, 18, 0, 237, 255, 0, 255, 0, 0, 17, 0, 255, 0, 42, 0, 0, 0,
		255, 128, 255, 255, 255, 255, 49, 247, 7, 181, 117, 10, 11, 185, 0, 0, 0, 0, 73, 69,
		78, 68, 174, 66, 96, 130 };
	std::error_code Ec;
	std::filesystem::create_directories(Root, Ec);
	return !Ec && SaveManifest(Root, Manifest) && Save(Root / "mesh.glb", BuildGlb())
		&& Save(Root / "tint.png", std::as_bytes(std::span(Png)))
		&& Save(Root / "broken.glb", std::as_bytes(std::span(Png)));
}

} // namespace Maho::RenderInputFixture
