/// One project policy for build-time variants and validation of deployed references.
#pragma once

#include <ProjectImporter/RenderAssetInputs.h>
#include <TextureBuilder/TextureFormat.h>

namespace Maho::DerivedRenderDetail
{
using ESemantic = TextureBuilder::ESemanticType;

/// Find a threshold with the same RGBA8 coverage as the shader's multiply-then-compare.
/// A rounded division can move the lowest passing code just outside the interval.
inline float AlphaThreshold(float Scale, float Cutoff)
{
	if (Cutoff == 0 || Cutoff > Scale) return 0;
	const float Ratio = Cutoff / Scale;
	float Previous = 0;
	for (unsigned Code = 1; Code <= 255; ++Code)
	{
		const float Alpha = static_cast<float>(Code) / 255.f;
		if (Alpha * Scale >= Cutoff)
			return Previous < Ratio && Ratio <= Alpha ? Ratio : Alpha;
		Previous = Alpha;
	}
	return 0;
}

template<class TTexture>
inline bool TextureUsage(const FProjectMaterialDesc& Material, std::string_view Field,
	const TTexture& Texture, ESemantic& Semantic, float& Threshold)
{
	Threshold = 0;
	if (Field == "normalTextureId") Semantic = ESemantic::Normal;
	else if (Field == "ormTextureId" || Field == "roughnessTextureId" || Field == "metallicTextureId"
		|| Field == "ambientOcclusionTextureId") Semantic = ESemantic::Data;
	else if (Field == "albedoTextureId" || Field == "emissiveTextureId" || Field == "rampTextureId")
	{
		Semantic = !Texture.bSrgbAuthored || Texture.Desc.bSrgb ? ESemantic::ColorSrgb : ESemantic::ColorLinear;
		// RGB-only consumers on this material can share its masked albedo mip chain.
		// The visibility test uses sampled alpha * base alpha >= cutoff. With a constant
		// pass/fail result there is no coverage threshold to preserve in the texture.
		constexpr std::uint32_t Masked = 1; // FProjectMaterialDesc::BlendModeType
		if (Material.BlendModeType == Masked && Texture.Desc.TextureId == Material.AlbedoTextureId)
		{
			const float Scale = Material.BaseColor.W;
			const float Cutoff = Material.AlphaCutoff;
			if (!(Scale >= 0 && Scale <= 1 && Cutoff >= 0 && Cutoff <= 1)) return false;
			Threshold = AlphaThreshold(Scale, Cutoff);
		}
	}
	else return false;
	return true;
}

inline TextureBuilder::FInput TextureSettings(std::uint32_t Width, std::uint32_t Height)
{
	TextureBuilder::FInput Input;
	Input.Width = Width;
	Input.Height = Height;
	// Project policy for manifests without a sampler or placement declaration. A single
	// tile fits in a regular image. Larger images share the repeat sampler's tile layout.
	Input.TileSize = 128;
	Input.BorderSize = 4;
	Input.AddressU = Input.AddressV = TextureBuilder::EAddressType::Repeat;
	Input.StorageType = Width <= Input.TileSize && Height <= Input.TileSize
		? TextureBuilder::EStorageType::Resident : TextureBuilder::EStorageType::Virtual;
	return Input;
}
} // namespace Maho::DerivedRenderDetail
