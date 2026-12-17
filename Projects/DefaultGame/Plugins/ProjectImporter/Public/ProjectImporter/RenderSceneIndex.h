/// Runtime scene index. No source decoder, cook or device is involved in opening
/// these bytes. The caller verifies the requested revision before decoding.
#pragma once

#include <ProjectImporter/RenderSceneIndexValidation.h>
#include <ProjectImporter/RenderSceneIndexWire.h>

namespace Maho
{

[[nodiscard]] inline bool EncodeRenderSceneIndex(const FRenderSceneIndex& Scene,
	std::vector<std::byte>& Out, std::string& Error)
{
	Error.clear();
	if (!RenderSceneDetail::ValidateGraph(Scene, {}, Error)) return false;
	RenderSceneDetail::FWriter Writer;
	BinaryData::AppendU32(Writer.Bytes, RenderSceneDetail::KMagic);
	BinaryData::AppendU32(Writer.Bytes, RenderSceneDetail::KVersion);
	RenderSceneDetail::VisitFields(Scene, Writer);
	if (Writer.InvalidField)
	{
		Error = std::string("invalid or oversized scene field ") + Writer.InvalidField;
		return false;
	}
	Out = std::move(Writer.Bytes);
	return true;
}

[[nodiscard]] inline bool DecodeRenderSceneIndex(std::span<const std::byte> Bytes,
	FRenderSceneIndex& Out, std::string& Error)
{
	Error.clear();
	RenderSceneDetail::FReader Reader{ BinaryData::FByteReader(Bytes) };
	std::uint32_t Magic{}, Version{};
	if (Bytes.size() > KMaxRenderSceneIndexBytes || !Reader.Read(Magic) || Magic != RenderSceneDetail::KMagic
		|| !Reader.Read(Version) || Version != RenderSceneDetail::KVersion)
	{
		Error = "bad render scene header, version or size";
		return false;
	}
	FRenderSceneIndex Scene;
	RenderSceneDetail::VisitFields(Scene, Reader);
	if (Reader.InvalidField || Reader.Input.Remaining())
	{
		Error = Reader.InvalidField ? std::string("invalid scene field ") + Reader.InvalidField : "trailing scene bytes";
		return false;
	}
	if (!RenderSceneDetail::ValidateGraph(Scene, {}, Error)) return false;
	Out = std::move(Scene);
	return true;
}

/// Directories must come from successful MVRS opens in Scene.Resources order.
/// The decoded producer tables are handed to streaming only after every alias,
/// section, texture role and directory digest agrees. No payload is fetched here.
[[nodiscard]] inline bool ValidateRenderSceneResources(const FRenderSceneIndex& Scene,
	std::span<const FVirtualResourceDirectory* const> Directories, std::vector<FRenderSceneDirectory>& Out,
	std::string& Error)
{
	Error.clear();
	if (Directories.size() != Scene.Resources.size())
	{
		Error = "wrong scene directory count";
		return false;
	}
	std::vector<FRenderSceneDirectory> Result;
	Result.reserve(Directories.size());
	for (std::size_t I = 0; I < Directories.size(); ++I)
	{
		const auto* D = Directories[I];
		const auto& R = Scene.Resources[I];
		const auto Fail = [&](std::string Message)
		{
			Error = std::move(Message) + " for scene resource " + R.Identity.BuildKey.ToHexString();
			return false;
		};
		if (!D || R.Identity != D->Identity || R.DirectoryHash != D->DirectoryHash)
			return Fail("directory mismatch");
		auto& Typed = Result.emplace_back();
		if (R.Identity.ProducerType == GeometryBuilder::Pages::KProducerType)
		{
			if (!GeometryBuilder::Pages::DecodeDirectory(*D, std::get<GeometryBuilder::Pages::FDirectory>(Typed)))
				return Fail("invalid GPAG directory");
		}
		else if (!TextureBuilder::DecodeDirectory(*D, Typed.emplace<TextureBuilder::FDirectory>()))
			return Fail("invalid TEX8 directory");
	}
	if (!RenderSceneDetail::ValidateGraph(Scene, Result, Error)) return false;
	Out = std::move(Result);
	return true;
}
} // namespace Maho
