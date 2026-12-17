/// Offline source attributes for independent inspection, build inputs and GPU readback comparison.
/// Pages here carry complete source records, with no clustering, simplification, mip or border generation.
#pragma once

#include <ProjectImporter/RenderAssetInputs.h>
#include <ProjectImporter/DerivedRenderResource.h>
#include <BinaryData/DerivedKey.h>

#include <array>
#include <bit>
#include <limits>
#include <type_traits>

namespace Maho
{

enum class ERenderInputStreamType : std::uint32_t
{
	Position = 1, Normal, Tangent, Uv0, Index, Aux0, Aux1, Aux2, Aux3, Rgba8
};

/// Each page spans whole elements of one stream. Images count rows and start
/// at the top. All other streams count vertices or indices. Aux values always
/// occupy float4, even where a source attribute declared fewer components.
struct FRenderInputRange
{
	std::uint64_t PageId = 0;
	ERenderInputStreamType StreamType{};
	std::uint32_t SectionIndex = 0;
	std::uint32_t NodeIndex = 0;
	std::uint32_t PrimitiveIndex = 0;
	std::uint32_t MaterialSlotIndex = 0;
	std::uint32_t SourceFlags = 0;
	std::uint32_t Stride = 0;
	std::uint32_t First = 0;
	std::uint32_t Count = 0;
	std::uint32_t Total = 0;
	std::uint32_t Width = 0; ///< For RGBA8 only. Height is Total.
	std::uint32_t SourceComponents = 0;
	std::uint32_t InterpolationType = 0;
	std::uint32_t TransformType = 0;
	std::string Attribute;
	std::string RoleType;

	[[nodiscard]] std::uint64_t ByteOffset() const { return std::uint64_t{ First } * Stride; }
	[[nodiscard]] bool operator==(const FRenderInputRange&) const = default;
};

namespace DerivedRenderDetail
{
using namespace BinaryData;
using EStream = ERenderInputStreamType;
using FBytes = std::span<const std::byte>;
inline constexpr std::uint32_t KMesh = 0x48534D52; // RMSH
inline constexpr std::uint32_t KImage = 0x474D4952; // RIMG
inline constexpr std::uint32_t KVersion = 1;
inline constexpr std::uint32_t KTargetBytes = 1u << 20; // Max 1 MiB per independent read unless one row exceeds it.

// The wire format is IEEE binary32 XY[ZW] or unsigned 32-bit LE, or byte RGBA.
// Zero-copy views are valid ONLY on hosts with this exact layout. Prove the
// scalar representation and every lane offset before borrowing any bytes.
static_assert(std::endian::native == std::endian::little && sizeof(float) == 4
	&& std::numeric_limits<float>::is_iec559);
static_assert(std::is_standard_layout_v<FVec2> && sizeof(FVec2) == 8
	&& offsetof(FVec2, X) == 0 && offsetof(FVec2, Y) == 4);
static_assert(std::is_standard_layout_v<FVec3> && sizeof(FVec3) == 12
	&& offsetof(FVec3, X) == 0 && offsetof(FVec3, Y) == 4 && offsetof(FVec3, Z) == 8);
static_assert(std::is_standard_layout_v<FVec4> && sizeof(FVec4) == 16
	&& offsetof(FVec4, X) == 0 && offsetof(FVec4, Y) == 4 && offsetof(FVec4, Z) == 8 && offsetof(FVec4, W) == 12);
static_assert(KStaticMeshMaxAuxSlots == 4);

struct FStream
{
	FRenderInputRange Range;
	FBytes Bytes;
};

struct FSource
{
	std::string_view AssetId;
	FVirtualResourceId Identity;
	std::vector<FStream> Streams;

	bool Key(const FRenderAssetInputs& Inputs, std::size_t Index, bool bTexture, FContentHasher& Settings)
	{
		if (Index == 0 || Index >= Inputs.Reads.size()) return false;
		Identity.ProducerType = bTexture ? KImage : KMesh;
		Identity.ProducerVersion = KVersion;
		Settings.AppendU32(KTargetBytes);
		return BuildDerivedKey({ bTexture ? "Maho.Source.Image" : "Maho.Source.Mesh", KVersion,
			bTexture ? "StandardAssets.PNG.RGBA8.v1" : "GLB2.Sections.SignedBasis.Derivatives.v1",
			"LE.IEEE754.binary32", Inputs.Reads[Index].Sha256, Settings.Finalize256(), {} }, Identity.BuildKey);
	}

	bool Describe(const FRenderAssetInputs& Inputs, const FRenderAssetTexture& Texture)
	{
		AssetId = Texture.Desc.TextureId;
		const auto& Image = Texture.Image;
		if (!Image.IsValid() || Image.Width > UINT32_MAX / 4) return false;
		FRenderInputRange Row;
		Row.StreamType = EStream::Rgba8;
		Row.Stride = Image.Width * 4;
		Row.Width = Image.Width;
		Row.Total = Image.Height;
		Row.SourceComponents = 4;
		Row.SourceFlags = (Texture.Desc.bSrgb ? 1u : 0u) | (Texture.Desc.bNormalMap ? 2u : 0u);
		Streams.push_back({ Row, Image.Rgba8 });
		FContentHasher Settings;
		Settings.AppendU32(Row.SourceFlags);
		return Key(Inputs, Texture.ReadIndex, true, Settings);
	}

	bool Describe(const FRenderAssetInputs& Inputs, const FRenderAssetMesh& Mesh)
	{
		AssetId = Mesh.Desc.MeshId;
		if (Mesh.Sections.empty() || Mesh.Sections.size() > UINT32_MAX) return false;
		FContentHasher Settings;
		std::array<const FProjectVertexSlotBinding*, KStaticMeshMaxAuxSlots> Bindings{};
		for (const auto& Binding : Mesh.Desc.VertexSlotBindings)
		{
			if (Binding.SlotIndex >= Bindings.size() || Bindings[Binding.SlotIndex]) return false;
			Bindings[Binding.SlotIndex] = &Binding;
		}
		for (const auto* Binding : Bindings)
		{
			if (!Binding) continue;
			Settings.AppendU8(Binding->SlotIndex);
			Settings.AppendText(Binding->GltfAttribute);
			Settings.AppendText(Binding->RoleType);
			Settings.AppendText(Binding->InterpolationType);
			Settings.AppendText(Binding->TransformType);
		}
		for (std::size_t Index = 0; Index < Mesh.Sections.size(); ++Index)
		{
			const auto& Section = Mesh.Sections[Index];
			const auto& Geo = Section.Geometry;
			if (!Geo.IsValid() || Geo.Positions.size() > UINT32_MAX || Geo.Indices.size() > UINT32_MAX
				|| Geo.Normals.empty() || Geo.Tangents.empty() || Geo.UV0.empty() || Geo.Indices.size() % 3) return false;
			FRenderInputRange Base;
			Base.SectionIndex = static_cast<std::uint32_t>(Index);
			Base.NodeIndex = Section.NodeIndex;
			Base.PrimitiveIndex = Section.PrimitiveIndex;
			Base.MaterialSlotIndex = Section.MaterialSlotIndex;
			Base.SourceFlags = Section.SourceFlags();
			const auto Add = [&]<class T>(EStream StreamType, const std::vector<T>& Values) -> FRenderInputRange&
			{
				auto& Stream = Streams.emplace_back();
				Stream.Bytes = std::as_bytes(std::span(Values));
				Stream.Range = Base;
				Stream.Range.StreamType = StreamType;
				Stream.Range.Stride = static_cast<std::uint32_t>(sizeof(T));
				Stream.Range.Total = static_cast<std::uint32_t>(Values.size());
				Stream.Range.SourceComponents = Stream.Range.Stride / 4;
				return Stream.Range;
			};
			Add(EStream::Position, Geo.Positions);
			Add(EStream::Normal, Geo.Normals);
			Add(EStream::Tangent, Geo.Tangents);
			Add(EStream::Uv0, Geo.UV0);
			Add(EStream::Index, Geo.Indices);
			for (std::uint32_t Slot = 0; Slot < KStaticMeshMaxAuxSlots; ++Slot)
			{
				const auto& Aux = Geo.AuxSlots[Slot];
				if (Aux.Values.empty()) continue;
				auto& Row = Add(static_cast<EStream>(static_cast<std::uint32_t>(EStream::Aux0) + Slot), Aux.Values);
				Row.SourceComponents = Aux.ComponentCount;
				Row.InterpolationType = static_cast<std::uint32_t>(Aux.InterpolationType);
				Row.TransformType = static_cast<std::uint32_t>(Aux.TransformType);
				if (const auto* Binding = Bindings[Slot])
				{
					Row.Attribute = Binding->GltfAttribute;
					Row.RoleType = Binding->RoleType;
				}
			}
		}
		return Key(Inputs, Mesh.ReadIndex, false, Settings);
	}

	template<class TVisit>
	bool Visit(TVisit Visitor) const
	{
		std::uint64_t Id = 0;
		for (const auto& Stream : Streams)
		{
			auto Row = Stream.Range;
			if (!Row.Stride || std::uint64_t{ Row.Stride } * Row.Total != Stream.Bytes.size()) return false;
			const auto PerPage = (std::max)(1u, KTargetBytes / Row.Stride);
			while (Row.First < Row.Total)
			{
				Row.PageId = ++Id;
				Row.Count = (std::min)(PerPage, Row.Total - Row.First);
				const auto Range = Stream.Bytes.subspan(static_cast<std::size_t>(Row.ByteOffset()),
					static_cast<std::size_t>(Row.Count) * Row.Stride);
				if (!Visitor(Row, Range)) return false;
				Row.First += Row.Count;
			}
		}
		return Id != 0;
	}
};

// Metadata v1 starts with a u32 section count (zero for an image), followed
// by one record per directory page in physical order. All words
// are LE. Attribute and role are length-prefixed UTF-8. Source flags are defined
// by the corresponding producer above. Page payloads never span two streams.
inline void Encode(const FRenderInputRange& Row, std::vector<std::byte>& Out)
{
	AppendU64(Out, Row.PageId);
	for (const auto Word : { static_cast<std::uint32_t>(Row.StreamType), Row.SectionIndex, Row.NodeIndex,
		Row.PrimitiveIndex, Row.MaterialSlotIndex, Row.SourceFlags, Row.Stride, Row.First, Row.Count, Row.Total,
		Row.Width, Row.SourceComponents, Row.InterpolationType, Row.TransformType }) AppendU32(Out, Word);
	for (std::string_view Text : { std::string_view(Row.Attribute), std::string_view(Row.RoleType) })
	{
		AppendU32(Out, static_cast<std::uint32_t>(Text.size()));
		const auto Bytes = std::as_bytes(std::span(Text));
		Out.insert(Out.end(), Bytes.begin(), Bytes.end());
	}
}

inline bool Decode(FByteReader& Reader, FRenderInputRange& Row)
{
	std::uint32_t Type{};
	if (!Reader.ReadU64(Row.PageId)) return false;
	for (auto* Word : { &Type, &Row.SectionIndex, &Row.NodeIndex, &Row.PrimitiveIndex, &Row.MaterialSlotIndex,
		&Row.SourceFlags, &Row.Stride, &Row.First, &Row.Count, &Row.Total, &Row.Width, &Row.SourceComponents,
		&Row.InterpolationType, &Row.TransformType })
		if (!Reader.ReadU32(*Word)) return false;
	Row.StreamType = static_cast<EStream>(Type);
	for (auto* Text : { &Row.Attribute, &Row.RoleType })
	{
		std::uint32_t Size{};
		FBytes Bytes;
		if (!Reader.ReadU32(Size) || !Reader.ReadBytes(Size, Bytes)) return false;
		Text->assign(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
	}
	if (!Row.Count || Row.First >= Row.Total || Row.Count > Row.Total - Row.First
		|| !Row.SourceComponents || Row.SourceComponents > 4) return false;
	const bool bPlain = Row.Attribute.empty() && Row.RoleType.empty() && !Row.InterpolationType && !Row.TransformType;
	if (Row.StreamType == EStream::Rgba8)
		return Row.Width && Row.Stride == std::uint64_t{ Row.Width } * 4 && Row.SourceComponents == 4
			&& Row.SourceFlags < 4 && !Row.SectionIndex && !Row.NodeIndex && !Row.PrimitiveIndex
			&& !Row.MaterialSlotIndex && bPlain;
	constexpr std::uint32_t Strides[] = { 0, 12, 12, 16, 8, 4, 16, 16, 16, 16 };
	if (!Type || Type >= std::size(Strides) || Strides[Type] != Row.Stride || Row.Width || Row.SourceFlags >= 64) return false;
	if (Row.StreamType < EStream::Aux0)
		return bPlain && Row.SourceComponents == Row.Stride / 4 && (Row.StreamType != EStream::Index || Row.Total % 3 == 0);
	return Row.InterpolationType <= 3 && Row.TransformType <= 2
		&& ((Row.TransformType != 1 && Row.InterpolationType != 1) || Row.SourceComponents >= 3)
		&& ((Row.TransformType != 2 && Row.InterpolationType != 2) || Row.SourceComponents == 4);
}
} // namespace DerivedRenderDetail

/// Reconstruct element/row ranges using only an authenticated directory.
[[nodiscard]] inline bool ReadRenderInputRanges(const FVirtualResourceDirectory& Dir,
	std::vector<FRenderInputRange>& Out)
{
	using namespace DerivedRenderDetail;
	Out.clear();
	if (Dir.Identity.ProducerVersion != KVersion || Dir.Pages.empty()
		|| (Dir.Identity.ProducerType != KMesh && Dir.Identity.ProducerType != KImage)) return false;
	BinaryData::FByteReader Reader(Dir.Metadata);
	std::uint32_t SectionCount{};
	if (!Reader.ReadU32(SectionCount) || (SectionCount == 0) != (Dir.Identity.ProducerType == KImage)) return false;
	std::uint32_t SeenSections{};
	std::uint32_t Vertices{};
	std::vector<FRenderInputRange> Ranges;
	for (const auto& Page : Dir.Pages)
	{
		FRenderInputRange Row;
		if (!Decode(Reader, Row) || Row.PageId != Page.Id || Page.Id != Ranges.size() + 1
			|| !Page.Dependencies.empty() || Page.LogicalBytes != std::uint64_t{ Row.Count } * Row.Stride
			|| Page.GpuBytes != Page.LogicalBytes
			|| (Row.StreamType == EStream::Rgba8) != (Dir.Identity.ProducerType == KImage)) return false;
		if (Row.First)
		{
			if (Ranges.empty()) return false;
			auto Previous = Ranges.back();
			if (Previous.First + Previous.Count != Row.First) return false;
			Previous.First = Row.First;
			Previous.Count = Row.Count;
			Previous.PageId = Row.PageId;
			if (Previous != Row) return false;
		}
		else if (!Ranges.empty())
		{
			const auto& Previous = Ranges.back();
			if (Previous.First + Previous.Count != Previous.Total
				|| std::tie(Previous.SectionIndex, Previous.StreamType) >= std::tie(Row.SectionIndex, Row.StreamType)) return false;
		}
		if (SectionCount && Row.First == 0)
		{
			if (Row.StreamType == EStream::Position)
			{
				if (Row.SectionIndex != SeenSections || SeenSections == SectionCount
					|| (!Ranges.empty() && Ranges.back().StreamType < EStream::Index)) return false;
				++SeenSections;
				Vertices = Row.Total;
			}
			else
			{
				if (Ranges.empty()) return false;
				const auto& Previous = Ranges.back();
				if (Row.SectionIndex != Previous.SectionIndex || Row.NodeIndex != Previous.NodeIndex
					|| Row.PrimitiveIndex != Previous.PrimitiveIndex || Row.MaterialSlotIndex != Previous.MaterialSlotIndex
					|| Row.SourceFlags != Previous.SourceFlags || (Row.StreamType != EStream::Index && Row.Total != Vertices)
					|| (Previous.StreamType < EStream::Index && static_cast<std::uint32_t>(Previous.StreamType) + 1
						!= static_cast<std::uint32_t>(Row.StreamType))) return false;
			}
		}
		Ranges.push_back(std::move(Row));
	}
	if (Reader.Remaining() || Ranges.back().First + Ranges.back().Count != Ranges.back().Total
		|| SeenSections != SectionCount || Ranges.back().StreamType < EStream::Index) return false;
	Out = std::move(Ranges);
	return true;
}

namespace DerivedRenderDetail
{
// A valid file with this key must also describe exactly this decoded snapshot.
// Even on a hit, compare logical hashes without re-encoding or recompressing the data.
inline bool Matches(const FSource& Source, const FVirtualResourceDirectory& Dir)
{
	std::vector<FRenderInputRange> Ranges;
	if (Dir.Identity != Source.Identity || !ReadRenderInputRanges(Dir, Ranges)) return false;
	std::size_t Index{};
	return Source.Visit([&](const FRenderInputRange& Row, FBytes Bytes)
	{
		if (Index >= Ranges.size() || Ranges[Index] != Row || Dir.Pages[Index].LogicalHash != ComputeSha256(Bytes))
			return false;
		++Index;
		return true;
	}) && Index == Ranges.size();
}

inline bool Pack(const FSource& Source, std::vector<std::byte>& Image)
{
	std::vector<std::byte> Metadata;
	AppendU32(Metadata, Source.Identity.ProducerType == KImage ? 0u : Source.Streams.back().Range.SectionIndex + 1);
	FVirtualResourceBuild Build;
	Build.Identity = Source.Identity;
	if (!Source.Visit([&](const FRenderInputRange& Row, FBytes Bytes)
	{
		Encode(Row, Metadata);
		Build.Pages.push_back({ Row.PageId, Row.PageId, Bytes.size(), Bytes, {} });
		return true;
	})) return false;
	Build.Metadata = Metadata;
	return BuildVirtualResource(Build, Image);
}
} // namespace DerivedRenderDetail

/// One immutable file per source digest + producer settings. Different IDs
/// sharing a key retain all aliases. Instance transforms and materials are not
/// inputs to local-space geometry or to an original image.
[[nodiscard]] inline bool BuildDerivedRenderInputs(const FRenderAssetInputs& Inputs,
	const std::filesystem::path& CacheRoot, std::vector<FDerivedRenderResource>& Out, std::string* OutError)
{
	using namespace DerivedRenderDetail;
	Out.clear();
	if (OutError) OutError->clear();
	const auto Fail = [OutError](std::string Reason)
	{
		if (OutError) *OutError = std::move(Reason);
		return false;
	};
	if (CacheRoot.empty() || (Inputs.Meshes.empty() && Inputs.Textures.empty())) return Fail("empty cache root or asset selection");
	FResourceBatch Batch(CacheRoot);
	const auto Build = [&](const auto& Asset)
	{
		FSource Source;
		if (!Source.Describe(Inputs, Asset)) return Fail("invalid render asset source: " + std::string(Source.AssetId));
		const std::string Id(Source.AssetId);
		std::size_t Index{};
		std::string Error;
		if (!Batch.Resolve(Id, Source.Identity.ProducerType == KImage, Source.Identity,
			[&](auto& Image) { return Pack(Source, Image); }, nullptr, Index, Error))
			return Fail(std::move(Error));
		// Source keys describe original file digests. Check every decoded snapshot, aliases included.
		return Matches(Source, Batch.Resources[Index].Directory) || Fail("derived key conflict: " + Id);
	};
	for (const auto& Mesh : Inputs.Meshes) if (!Build(Mesh)) return false;
	for (const auto& Texture : Inputs.Textures) if (!Build(Texture)) return false;
	Out = std::move(Batch.Resources);
	return true;
}

} // namespace Maho
