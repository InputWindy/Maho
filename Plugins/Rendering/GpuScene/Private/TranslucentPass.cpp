/// Sorted forward translucency and Single Layer Water.
///
/// One copy compute pass isolates every read from the forward write, then a real
/// Vulkan graphics pass draws the items back-to-front (water first). The frame
/// graph transports the opaque scene colour/depth, the item/vertex tables and an
/// analytic / 3D fog pair; this plugin never names Atmosphere or PostProcess.
#include "TranslucentPass.h"

#include <PageStreaming/PageTransfer.h>
#include <Shader/IShaderProgramLibrary.h>

#include <array>
#include <memory>
#include <span>
#include <vector>

namespace Maho::GpuScene
{
namespace
{
using namespace Detail::Translucent;
namespace Page = PageStreaming;

constexpr U32 KBlendVariantCount = 8; // 4 blend modes x { TwoSided, CullBack }

const char* const KGraphicsPipelineNames[KBlendVariantCount] = {
	"GpuScene.Translucent.AlphaTwoSided",
	"GpuScene.Translucent.AlphaCullBack",
	"GpuScene.Translucent.PremultipliedTwoSided",
	"GpuScene.Translucent.PremultipliedCullBack",
	"GpuScene.Translucent.AdditiveTwoSided",
	"GpuScene.Translucent.AdditiveCullBack",
	"GpuScene.Translucent.ModulateTwoSided",
	"GpuScene.Translucent.ModulateCullBack",
};

bool Fail(std::string& Error, const char* Message)
{
	Error = Message;
	return false;
}

ERHIBlendModeType ToRhiBlend(ETranslucentBlendType Blend)
{
	switch (Blend)
	{
	case ETranslucentBlendType::AlphaBlend: return ERHIBlendModeType::AlphaBlend;
	case ETranslucentBlendType::Additive: return ERHIBlendModeType::Additive;
	case ETranslucentBlendType::Modulate: return ERHIBlendModeType::Modulate;
	case ETranslucentBlendType::PremultipliedAlpha:
	default: return ERHIBlendModeType::PremultipliedAlpha;
	}
}

struct FDraw
{
	U32 FirstIndex{};
	U32 IndexCount{};
	U32 ItemIndex{}; // sorted GPU item index, pushed as a constant
	U32 PipelineIndex{};
};

struct FSlotBuffers
{
	FRHIBufferHandle Vertices;
	FRHIBufferHandle Indices;
	FRHIBufferHandle Items;
	FRHIBufferHandle Frame;
	FRHIBufferDesc VertexDesc;
	FRHIBufferDesc IndexDesc;
	FRHIBufferDesc ItemDesc;
	FRHIBufferDesc FrameDesc;
};

class FTranslucentPass final : public ITranslucentPass
{
	IRHI* Rhi{};
	U64 Device{};
	FTranslucentPassConfig Config{};
	FRHIComputePipelineHandle CopyPipeline{};
	std::array<FRHIPipelineHandle, KBlendVariantCount> Pipelines{};
	FRHITextureHandle FallbackVolume{};
	FRHITextureDesc FallbackDesc{};
	std::vector<FSlotBuffers> Slots;
	Page::FPageTransferRing Upload;
	/// One outstanding upload ticket per frame slot. The ring releases a lane
	/// only after the frame that recorded it has completed, so the pass must
	/// keep the ticket and retire it before reusing the slot.
	std::vector<Page::FTransferTicket> UploadTickets;
	bool Recording{};

	bool Current() const
	{
		return Rhi && Rhi->IsInitialized() && Rhi->GetDeviceGeneration() == Device;
	}

	void ReleaseHandles(IRHI* Hardware)
	{
		const bool Live = Hardware && Hardware->IsInitialized()
			&& Hardware->GetDeviceGeneration() == Device;
		for (FRHIPipelineHandle& Pipeline : Pipelines)
		{
			if (Live && Pipeline.IsValid()) Hardware->DestroyPipeline(Pipeline);
			Pipeline = {};
		}
		if (CopyPipeline.IsValid())
		{
			if (Live) Hardware->DestroyComputePipeline(CopyPipeline);
			CopyPipeline = {};
		}
		for (FSlotBuffers& Slot : Slots)
		{
			if (Live && Slot.Vertices.IsValid()) Hardware->DestroyBuffer(Slot.Vertices);
			if (Live && Slot.Indices.IsValid()) Hardware->DestroyBuffer(Slot.Indices);
			if (Live && Slot.Items.IsValid()) Hardware->DestroyBuffer(Slot.Items);
			if (Live && Slot.Frame.IsValid()) Hardware->DestroyBuffer(Slot.Frame);
			Slot = {};
		}
		if (FallbackVolume.IsValid())
		{
			if (Live) Hardware->DestroyTexture(FallbackVolume);
			FallbackVolume = {};
		}
		FallbackDesc = {};
	}

public:
	bool Initialize(const FTranslucentPassConfig& InConfig, std::string& Error) override
	{
		Error.clear();
		if (Rhi) return Fail(Error, "Translucent pass already open");
		if (!InConfig.MaxVertices || !InConfig.MaxIndices || !InConfig.MaxItems)
			return Fail(Error, "Translucent pass requires non-zero vertex, index and item capacity");
		auto* Hardware = GetRHI();
		auto* Render = GetRenderService();
		auto* Library = GetShaderProgramLibrary();
		const U64 Generation = Hardware && Hardware->IsInitialized()
			? Hardware->GetDeviceGeneration() : 0;
		if (!Generation || !Hardware->GetFramesInFlight() || Hardware->GetFramesInFlight() >= UINT32_MAX
			|| !Render || !Library || !Library->IsLibraryLoaded())
			return Fail(Error, "Translucent pass requires a device, renderer and shader library");

		const U64 VertexBytes = U64(InConfig.MaxVertices) * KTranslucentVertexStride_Vertices;
		const U64 IndexBytes = U64(InConfig.MaxIndices) * sizeof(U32);
		const U64 ItemBytes = U64(InConfig.MaxItems) * KTranslucentItemStride_Items;
		const U64 FrameBytes = KTranslucentFrameBlockBytes;
		const U64 StagingBytes = VertexBytes + IndexBytes + ItemBytes + FrameBytes;
		if (!StagingBytes || (StagingBytes % 4u) != 0)
			return Fail(Error, "Translucent pass buffer size overflow");

		Rhi = Hardware;
		Device = Generation;
		Config = InConfig;
		FallbackDesc.Width = 1;
		FallbackDesc.Height = 1;
		FallbackDesc.MipLevels = 1;
		FallbackDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		FallbackDesc.Usage = ERHITextureUsage::Sampled;
		FallbackDesc.DebugName = "GpuScene.Translucent.FallbackVolume";
		FallbackDesc.Depth = 1;
		FallbackDesc.Dimension = ERHITextureDimension::Texture3D;

		const auto Cleanup = [&](const char* Message)
		{
			(void)Upload.Close();
			UploadTickets.clear();
			ReleaseHandles(Hardware);
			Slots.clear();
			Config = {};
			Rhi = nullptr;
			Device = 0;
			return Fail(Error, Message);
		};

		FProgramKey Key;
		std::vector<U32> CopySpirv;
		std::vector<U32> VertexSpirv;
		std::vector<U32> FragmentSpirv;
		if (!Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.Translucent.Copy"),
				EShaderStageType::Compute, {}, CopySpirv, &Key, &Error) || CopySpirv.empty() || !Key.IsValid())
			return Cleanup("Could not acquire GpuScene.Translucent.Copy");
		if (!Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.Translucent.Vert"),
				EShaderStageType::Vertex, {}, VertexSpirv, &Key, &Error) || VertexSpirv.empty() || !Key.IsValid())
			return Cleanup("Could not acquire GpuScene.Translucent.Vert");
		if (!Library->AcquireProgramForDevice(FProgramId::FromName("GpuScene.Translucent.Frag"),
				EShaderStageType::Fragment, {}, FragmentSpirv, &Key, &Error) || FragmentSpirv.empty() || !Key.IsValid())
			return Cleanup("Could not acquire GpuScene.Translucent.Frag");

		FRHIComputePipelineDesc CopyDesc{};
		CopyDesc.ComputeSpirv = CopySpirv;
		CopyDesc.PushConstantBytes = KTranslucentCopyWorkBlockBytes;
		CopyDesc.SampledTextureBindingCount = 2;
		CopyDesc.StorageImageBindingCount = 3;
		CopyDesc.DebugName = "GpuScene.Translucent.Copy";
		CopyPipeline = Hardware->CreateComputePipeline(CopyDesc);
		if (!CopyPipeline.IsValid())
			return Cleanup("Could not create the translucent copy pipeline");

		for (U32 Blend = 0; Blend < 4; ++Blend)
		{
			for (U32 Side = 0; Side < 2; ++Side)
			{
				const U32 Index = Blend * 2u + Side;
				FRHIGraphicsPipelineDesc Graphics{};
				Graphics.VertexSpirv = VertexSpirv;
				Graphics.FragmentSpirv = FragmentSpirv;
				Graphics.ColorFormat = ERHIFormat::R16G16B16A16_SFloat;
				Graphics.DepthFormat = ERHIFormat::Unknown;
				Graphics.PushConstantBytes = KTranslucentWorkBlockBytes;
				Graphics.UniformBindingCount = 1;
				Graphics.SampledTextureBindingCount = 4;
				Graphics.StorageBufferBindingCount = 2;
				Graphics.BlendMode = ToRhiBlend(static_cast<ETranslucentBlendType>(Blend));
				Graphics.bDepthTest = false;
				Graphics.bDepthWrite = false;
				Graphics.DepthCompareOp = ERHICompareOp::GreaterOrEqual;
				Graphics.CullMode = Side == 0 ? ERHICullMode::None : ERHICullMode::Back;
				Graphics.FrontFace = ERHIFrontFace::Clockwise;
				Graphics.DebugName = KGraphicsPipelineNames[Index];
				Pipelines[Index] = Hardware->CreateGraphicsPipeline(Graphics);
				if (!Pipelines[Index].IsValid())
					return Cleanup("Could not create a translucent forward graphics pipeline");
			}
		}

		FallbackVolume = Hardware->CreateTexture(FallbackDesc);
		if (!FallbackVolume.IsValid())
			return Cleanup("Could not create the translucent 3D fallback volume");

		const U32 Frames = static_cast<U32>(Hardware->GetFramesInFlight());
		Slots.resize(Frames);
		UploadTickets.assign(Frames, {});
		for (FSlotBuffers& Slot : Slots)
		{
			Slot.VertexDesc = { VertexBytes,
				ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst,
				ERHIMemoryUsage::GpuOnly, "Translucent.Vertices" };
			Slot.IndexDesc = { IndexBytes,
				ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst,
				ERHIMemoryUsage::GpuOnly, "Translucent.Indices" };
			Slot.ItemDesc = { ItemBytes,
				ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst,
				ERHIMemoryUsage::GpuOnly, "Translucent.Items" };
			Slot.FrameDesc = { FrameBytes,
				ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst,
				ERHIMemoryUsage::GpuOnly, "Translucent.Frame" };
			Slot.Vertices = Hardware->CreateBuffer(Slot.VertexDesc);
			Slot.Indices = Hardware->CreateBuffer(Slot.IndexDesc);
			Slot.Items = Hardware->CreateBuffer(Slot.ItemDesc);
			Slot.Frame = Hardware->CreateBuffer(Slot.FrameDesc);
			if (!Slot.Vertices.IsValid() || !Slot.Indices.IsValid() || !Slot.Items.IsValid()
				|| !Slot.Frame.IsValid())
				return Cleanup("Could not allocate the translucent per-frame-slot buffers");
		}
		if (!Upload.Initialize(*Hardware, Page::ETransfer::Upload,
				{ Frames + 1u, 4u, StagingBytes }))
			return Cleanup("Could not allocate the translucent upload ring");
		return true;
	}

	bool Close() override
	{
		if (Recording) return false;
		if (!Upload.Close()) return false;
		UploadTickets.clear();
		ReleaseHandles(Rhi);
		Slots.clear();
		Config = {};
		Rhi = nullptr;
		Device = 0;
		return true;
	}

	bool Record(IRDGBuilder& Graph, std::size_t SlotIndex, const FView& Camera,
		FRDGTextureHandle SceneColorIn, FRDGTextureHandle SceneDepthIn, FRDGTextureHandle OutColor,
		const FTranslucentSceneInput& Input, FTranslucentPassFrame& Out, std::string& Error) override
	{
		Error.clear();
		Out = {};
		const auto Reject = [&](const char* Reason)
		{
			Graph.FailFrame();
			if (Error.empty()) Error = Reason;
			return false;
		};
		if (!Current() || Recording) return Reject("Translucent pass unavailable or busy");
		FMat4 Rotation, Projection;
		if (!Camera.Matrices(Rotation, Projection) || !Camera.Width || !Camera.Height)
			return Reject("Translucent pass requires a valid camera");
		if (!SceneColorIn.IsValid() || !SceneDepthIn.IsValid() || !OutColor.IsValid()
			|| SceneColorIn == OutColor || SceneDepthIn == OutColor || SceneColorIn == SceneDepthIn)
			return Reject("Translucent pass requires three distinct textures");
		const auto ColorExtent = Graph.GetTextureExtent(SceneColorIn);
		const auto DepthExtent = Graph.GetTextureExtent(SceneDepthIn);
		const auto OutExtent = Graph.GetTextureExtent(OutColor);
		if (ColorExtent.Width != Camera.Width || ColorExtent.Height != Camera.Height
			|| DepthExtent.Width != Camera.Width || DepthExtent.Height != Camera.Height
			|| OutExtent.Width != Camera.Width || OutExtent.Height != Camera.Height)
			return Reject("Translucent pass texture extent mismatch");
		if (Graph.GetTextureFormat(SceneColorIn) != ERHIFormat::R16G16B16A16_SFloat
			|| Graph.GetTextureFormat(SceneDepthIn) != ERHIFormat::R32_SFloat
			|| Graph.GetTextureFormat(OutColor) != ERHIFormat::R16G16B16A16_SFloat)
			return Reject("Translucent pass texture format mismatch");
		if (SlotIndex >= Slots.size())
			return Reject("Translucent pass frame slot out of range");
		if (Input.Vertices.size() > Config.MaxVertices || Input.Indices.size() > Config.MaxIndices
			|| Input.Items.size() > Config.MaxItems)
			return Reject("Translucent scene exceeds the configured capacity");

		for (const FTranslucentSurfaceItem& Item : Input.Items)
		{
			if (static_cast<U32>(Item.SurfaceType) > static_cast<U32>(ETranslucentSurfaceType::Water)
				|| static_cast<U32>(Item.BlendType) > static_cast<U32>(ETranslucentBlendType::Modulate))
				return Reject("Invalid translucent surface or blend type");
			if (!Item.IndexCount) continue;
			if (U64(Item.FirstIndex) + Item.IndexCount > Input.Indices.size())
				return Reject("Translucent item index range is out of bounds");
			for (U32 Index = 0; Index < Item.IndexCount; ++Index)
				if (Input.Indices[Item.FirstIndex + Index] >= Input.Vertices.size())
					return Reject("Translucent index is out of bounds");
		}

		const auto Sorted = SortTranslucentItems(Input.Items, Camera, Input.SortType, Input.SortAxis);

		std::vector<FTranslucentVertexGpu> GpuVertices;
		GpuVertices.reserve(Input.Vertices.size());
		for (const FTranslucentVertex& Vertex : Input.Vertices)
		{
			FTranslucentVertexGpu Gpu{};
			Gpu.Position = FVec4{ Vertex.Position.X, Vertex.Position.Y, Vertex.Position.Z, 1.0f };
			Gpu.Normal = FVec4{ Vertex.Normal.X, Vertex.Normal.Y, Vertex.Normal.Z, 0.0f };
			Gpu.Uv = FVec4{ Vertex.Uv.X, Vertex.Uv.Y, 0.0f, 0.0f };
			Gpu.Color = Vertex.Color;
			GpuVertices.push_back(Gpu);
		}
		std::vector<U32> GpuIndices(Input.Indices.begin(), Input.Indices.end());

		std::vector<FTranslucentItemGpu> GpuItems;
		GpuItems.reserve(Sorted.size());
		std::vector<FDraw> Draws;
		Draws.reserve(Sorted.size());
		FTranslucentPassResult Result;
		Result.SortedItems = static_cast<U32>(Sorted.size());
		for (U32 SortedIndex = 0; SortedIndex < static_cast<U32>(Sorted.size()); ++SortedIndex)
		{
			const FTranslucentSurfaceItem& Item = Input.Items[Sorted[SortedIndex].ItemIndex];
			if (Item.SurfaceType == ETranslucentSurfaceType::Water) ++Result.WaterCount;
			else ++Result.StandardCount;
			FTranslucentItemGpu Gpu{};
			Gpu.BaseColor = FVec4{ Item.BaseColor.X, Item.BaseColor.Y, Item.BaseColor.Z, Item.Opacity };
			Gpu.Emissive = FVec4{ Item.Emissive.X, Item.Emissive.Y, Item.Emissive.Z, 0.0f };
			Gpu.Surface = FVec4{ Item.IndexOfRefraction, Item.RefractionStrength, Item.Roughness,
				Item.SpecularF0 };
			Gpu.WaterAbsorption = FVec4{ Item.Water.AbsorptionCoeff.X, Item.Water.AbsorptionCoeff.Y,
				Item.Water.AbsorptionCoeff.Z, Item.Water.IndexOfRefraction };
			Gpu.WaterScattering = FVec4{ Item.Water.ScatteringCoeff.X, Item.Water.ScatteringCoeff.Y,
				Item.Water.ScatteringCoeff.Z, Item.Water.RefractionStrength };
			Gpu.WaterSurface = FVec4{ Item.Water.Roughness, Item.Water.SpecularF0,
				Item.Water.RefractionDepthFadeMeters, Item.Water.UnderwaterColorScale };
			Gpu.SurfaceType = static_cast<U32>(Item.SurfaceType);
			Gpu.BlendType = static_cast<U32>(Item.BlendType);
			Gpu.TwoSided = Item.TwoSided ? 1u : 0u;
			Gpu.CameraUnderWater = Item.Water.bCameraUnderWater ? 1u : 0u;
			GpuItems.push_back(Gpu);
			const bool bSkipWater = !Config.bEnableWater
				&& Item.SurfaceType == ETranslucentSurfaceType::Water;
			if (bSkipWater || !Item.IndexCount)
			{
				++Result.SkippedItems;
				continue;
			}
			FDraw& Draw = Draws.emplace_back();
			Draw.FirstIndex = Item.FirstIndex;
			Draw.IndexCount = Item.IndexCount;
			Draw.ItemIndex = SortedIndex;
			Draw.PipelineIndex = static_cast<U32>(Item.BlendType) * 2u + (Item.TwoSided ? 0u : 1u);
			++Result.DrawnItems;
			Result.DrawnTriangles += Item.IndexCount / 3u;
		}

		FTranslucentFrameUniform Uniform{};
		Uniform.ViewProj = Projection * FMat4::LookAt(Camera.Position, Camera.Target, FVec3{ 0.0f, 1.0f, 0.0f });
		Uniform.ViewRotation = Rotation;
		Uniform.CameraPosition = FVec4{ Camera.Position.X, Camera.Position.Y, Camera.Position.Z, 0.0f };
		const float NearZ = Camera.NearZ;
		const float FarZ = Camera.FarZ;
		const float DepthA = NearZ / (FarZ - NearZ);
		const float DepthB = (FarZ * NearZ) / (FarZ - NearZ);
		Uniform.DepthParams = FVec4{ DepthA, DepthB, NearZ, FarZ };
		Uniform.Ambient = FVec4{ Input.AmbientColor.X, Input.AmbientColor.Y, Input.AmbientColor.Z, 0.0f };
		Uniform.SunColorIntensity = FVec4{ Input.SunColor.X, Input.SunColor.Y, Input.SunColor.Z,
			Input.SunIntensity };
		Uniform.SunDirection = FVec4{ Input.SunDirection.X, Input.SunDirection.Y, Input.SunDirection.Z, 0.0f };
		const FTranslucentFogParams& Fog = Input.Fog;
		Uniform.FogDensityParams = FVec4{ Fog.FogDensity, Fog.FogHeightFalloff, Fog.FogBaseHeight,
			Fog.StartDistance };
		Uniform.FogInscattering = FVec4{ Fog.FogInscatteringColor.X, Fog.FogInscatteringColor.Y,
			Fog.FogInscatteringColor.Z, Fog.MaxOpacity };
		Uniform.FogSunDirection = FVec4{ Fog.SunDirection.X, Fog.SunDirection.Y, Fog.SunDirection.Z,
			Fog.SunInscatteringExponent };
		Uniform.FogSunInscattering = FVec4{ Fog.SunInscatteringColor.X, Fog.SunInscatteringColor.Y,
			Fog.SunInscatteringColor.Z, Fog.VolumetricFogMaxDistance };
		Uniform.AerialPerspectiveColor = FVec4{ Fog.AerialPerspectiveColor.X, Fog.AerialPerspectiveColor.Y,
			Fog.AerialPerspectiveColor.Z, Fog.AerialPerspectiveDistanceScale };
		Uniform.AerialPerspectiveExtinction = FVec4{ Fog.AerialPerspectiveExtinction.X,
			Fog.AerialPerspectiveExtinction.Y, Fog.AerialPerspectiveExtinction.Z, 0.0f };
		Uniform.FroxelZParams = Fog.FroxelZParams;
		Uniform.ApZParams = Fog.ApZParams;
		const bool bFog = Config.bEnableFog;
		const bool bUseFroxel = bFog && Fog.bApplyVolumetricFog && Fog.VolumetricFogVolume.IsValid();
		const bool bUseApVolume = bFog && Fog.bApplyAerialPerspective && Fog.AerialPerspectiveVolume.IsValid();
		Uniform.FogFlags = FVec4{
			bFog && Fog.bApplyHeightFog ? 1.0f : 0.0f,
			bFog && Fog.bApplyAerialPerspective ? 1.0f : 0.0f,
			bUseFroxel ? 1.0f : 0.0f,
			bUseApVolume ? 1.0f : 0.0f };
		Uniform.Viewport = FVec4{ static_cast<float>(Camera.Width), static_cast<float>(Camera.Height),
			1.0f / static_cast<float>(Camera.Width), 1.0f / static_cast<float>(Camera.Height) };
		Uniform.ViewForward = FVec4{ Fog.ViewForward.X, Fog.ViewForward.Y, Fog.ViewForward.Z, 0.0f };
		Uniform.PassFlags = FVec4{
			Config.bEnableRefraction ? 1.0f : 0.0f,
			Config.bEnableWater ? 1.0f : 0.0f,
			bFog ? 1.0f : 0.0f,
			0.0f };
		Uniform.JitterPixels = FVec4{ Camera.JitterPixels.X, Camera.JitterPixels.Y, 0.0f, 0.0f };

		FRHITextureDesc ColorCopyDesc{};
		ColorCopyDesc.Width = Camera.Width;
		ColorCopyDesc.Height = Camera.Height;
		ColorCopyDesc.Format = ERHIFormat::R16G16B16A16_SFloat;
		ColorCopyDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
		ColorCopyDesc.DebugName = "Scene.Translucent.ColorCopy";
		FRHITextureDesc DepthCopyDesc{};
		DepthCopyDesc.Width = Camera.Width;
		DepthCopyDesc.Height = Camera.Height;
		DepthCopyDesc.Format = ERHIFormat::R32_SFloat;
		DepthCopyDesc.Usage = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
		DepthCopyDesc.DebugName = "Scene.Translucent.DepthCopy";
		const FRDGTextureHandle ColorCopy = Graph.CreateTransientTexture(ColorCopyDesc);
		const FRDGTextureHandle DepthCopy = Graph.CreateTransientTexture(DepthCopyDesc);
		if (!ColorCopy.IsValid() || !DepthCopy.IsValid())
			return Reject("Translucent transient texture budget exhausted");

		FSlotBuffers& Slot = Slots[SlotIndex];
		const FRDGBufferHandle VertexGraph = Graph.ImportExternalBuffer("Translucent.Vertices",
			Slot.Vertices, Slot.VertexDesc, ERHIBufferState::ShaderRead);
		const FRDGBufferHandle IndexGraph = Graph.ImportExternalBuffer("Translucent.Indices",
			Slot.Indices, Slot.IndexDesc, ERHIBufferState::IndexInput);
		const FRDGBufferHandle ItemGraph = Graph.ImportExternalBuffer("Translucent.Items",
			Slot.Items, Slot.ItemDesc, ERHIBufferState::ShaderRead);
		const FRDGBufferHandle FrameGraph = Graph.ImportExternalBuffer("Translucent.Frame",
			Slot.Frame, Slot.FrameDesc, ERHIBufferState::UniformRead);
		if (!VertexGraph.IsValid() || !IndexGraph.IsValid() || !ItemGraph.IsValid() || !FrameGraph.IsValid())
			return Reject("Translucent buffer import failed");

		if (SlotIndex < UploadTickets.size() && UploadTickets[SlotIndex].Generation)
		{
			if (!Upload.Ready(UploadTickets[SlotIndex]))
				return Reject("Translucent upload lane still pending");
			if (!Upload.Retire(UploadTickets[SlotIndex]))
				return Reject("Translucent upload lane retirement failed");
			UploadTickets[SlotIndex] = {};
		}
		Page::FTransferTicket Ticket;
		if (!Upload.Open(SlotIndex, Ticket))
			return Reject("Translucent upload lane busy");
		const auto Target = [](FRDGBufferHandle Buffer)
		{
			Page::FPageTarget Result;
			Result.Buffer = Buffer;
			return Result;
		};
		U64 Position = 0;
		bool Staged = true;
		if (!GpuVertices.empty())
			Staged = Staged && Upload.Stage(Ticket, Graph, Target(VertexGraph),
				std::as_bytes(std::span<const FTranslucentVertexGpu>(GpuVertices)), Position);
		if (Staged && !GpuIndices.empty())
			Staged = Upload.Stage(Ticket, Graph, Target(IndexGraph),
				std::as_bytes(std::span<const U32>(GpuIndices)), Position);
		if (Staged && !GpuItems.empty())
			Staged = Upload.Stage(Ticket, Graph, Target(ItemGraph),
				std::as_bytes(std::span<const FTranslucentItemGpu>(GpuItems)), Position);
		if (Staged)
			Staged = Upload.Stage(Ticket, Graph, Target(FrameGraph),
				std::as_bytes(std::span<const FTranslucentFrameUniform>(&Uniform, 1)), Position);
		if (!Staged || !Upload.Record(Ticket, Graph))
		{
			(void)Upload.Cancel(Ticket);
			return Reject("Translucent upload staging or recording failed");
		}
		UploadTickets[SlotIndex] = Ticket;

		// Pass 1: isolate every read from the forward write. The copies are the
		// read-only snapshots the forward fragment stage samples.
		const auto CopyPipelineValue = CopyPipeline;
		const std::array<U32, 2> CopyWork{ Camera.Width, Camera.Height };
		if (!Graph.AddPass("Translucent.CopyScene",
			[=](IRDGPassBuilder& B) -> FRDGExecuteFn
			{
				B.ReadTexture(SceneColorIn, ERHITextureState::ShaderRead);
				B.ReadTexture(SceneDepthIn, ERHITextureState::ShaderRead);
				B.WriteTexture(ColorCopy, ERHITextureState::StorageWrite);
				B.WriteTexture(DepthCopy, ERHITextureState::StorageWrite);
				B.WriteTexture(OutColor, ERHITextureState::StorageWrite);
				return [=](const FRDGPassContext& C)
				{
					auto& List = C.CommandList;
					List.BindComputePipeline(CopyPipelineValue);
					List.PushComputeConstants(CopyPipelineValue, 0,
						KTranslucentCopyWorkBlockBytes, CopyWork.data());
					List.BindSampledTexture(0, C.GetRHITexture(SceneColorIn),
						ERHISamplerType::NearestClamp);
					List.BindSampledTexture(1, C.GetRHITexture(SceneDepthIn),
						ERHISamplerType::NearestClamp);
					List.BindStorageTexture(0, C.GetRHITexture(ColorCopy));
					List.BindStorageTexture(1, C.GetRHITexture(DepthCopy));
					List.BindStorageTexture(2, C.GetRHITexture(OutColor));
					List.Dispatch((Camera.Width + 7u) / 8u, (Camera.Height + 7u) / 8u, 1u);
				};
			}).IsValid())
			return Reject("Translucent copy pass recording failed");

		// Pass 2: the actual Vulkan graphics forward pass. No depth attachment:
		// the fragment stage performs the exact reverse-Z read-only test against
		// the isolated R32_SFloat snapshot, so the primary depth is never written.
		auto DrawList = std::make_shared<std::vector<FDraw>>(std::move(Draws));
		if (!DrawList->empty())
		{
			const bool bNeedFallback = !bUseFroxel || !bUseApVolume;
			FRDGTextureHandle FallbackGraph{};
			FRDGTextureHandle FroxelGraph{};
			FRDGTextureHandle ApGraph{};
			if (bUseFroxel) FroxelGraph = Fog.VolumetricFogVolume;
			if (bUseApVolume) ApGraph = Fog.AerialPerspectiveVolume;
			if (bNeedFallback)
			{
				FallbackGraph = Graph.ImportExternalTexture("Scene.Translucent.FallbackVolume",
					FallbackVolume, FallbackDesc, ERHITextureState::Undefined);
				if (!FallbackGraph.IsValid())
					return Reject("Translucent 3D fallback volume import failed");
			}
			const auto PipeNames = Pipelines;
			if (!Graph.AddPass("Translucent.Forward",
				[=](IRDGPassBuilder& B) -> FRDGExecuteFn
				{
					B.ReadTexture(ColorCopy, ERHITextureState::ShaderRead);
					B.ReadTexture(DepthCopy, ERHITextureState::ShaderRead);
					B.WriteTexture(OutColor, ERHITextureState::ColorAttachment);
					B.ReadBuffer(VertexGraph, ERHIBufferState::ShaderRead);
					B.ReadBuffer(IndexGraph, ERHIBufferState::IndexInput);
					B.ReadBuffer(ItemGraph, ERHIBufferState::ShaderRead);
					B.ReadBuffer(FrameGraph, ERHIBufferState::UniformRead);
					if (FroxelGraph.IsValid()) B.ReadTexture(FroxelGraph, ERHITextureState::ShaderRead);
					if (ApGraph.IsValid()) B.ReadTexture(ApGraph, ERHITextureState::ShaderRead);
					if (FallbackGraph.IsValid()) B.ReadTexture(FallbackGraph, ERHITextureState::ShaderRead);
					return [=](const FRDGPassContext& C)
					{
						auto& List = C.CommandList;
						const FRHITextureHandle ColorCopyRhi = C.GetRHITexture(ColorCopy);
						const FRHITextureHandle DepthCopyRhi = C.GetRHITexture(DepthCopy);
						const FRHITextureHandle OutRhi = C.GetRHITexture(OutColor);
						const FRHIBufferHandle VertexBuffer = C.GetRHIBuffer(VertexGraph);
						const FRHIBufferHandle IndexBuffer = C.GetRHIBuffer(IndexGraph);
						const FRHIBufferHandle ItemBuffer = C.GetRHIBuffer(ItemGraph);
						const FRHIBufferHandle FrameBuffer = C.GetRHIBuffer(FrameGraph);
						const FRHITextureHandle FroxelRhi = FroxelGraph.IsValid()
							? C.GetRHITexture(FroxelGraph)
							: C.GetRHITexture(FallbackGraph);
						const FRHITextureHandle ApRhi = ApGraph.IsValid()
							? C.GetRHITexture(ApGraph)
							: C.GetRHITexture(FallbackGraph);
						FRHIRenderingColorAttachment Attachment{};
						Attachment.Texture = OutRhi;
						Attachment.LoadOp = ERHILoadOp::Load;
						Attachment.StoreOp = ERHIStoreOp::Store;
						FRHIRenderingInfo Info{};
						Info.RenderArea = FRHIExtent2D{ Camera.Width, Camera.Height };
						Info.ColorAttachments =
							std::span<const FRHIRenderingColorAttachment>(&Attachment, 1);
						List.BeginRendering(Info);
						List.SetViewport(0.0f, 0.0f, static_cast<float>(Camera.Width),
							static_cast<float>(Camera.Height));
						List.SetScissor(0, 0, Camera.Width, Camera.Height);
						for (const FDraw& Draw : *DrawList)
						{
							const FRHIPipelineHandle Pipeline = PipeNames[Draw.PipelineIndex];
							List.BindPipeline(Pipeline);
							List.BindUniformBuffer(0, FrameBuffer);
							List.BindSampledTexture(0, ColorCopyRhi, ERHISamplerType::LinearClamp);
							List.BindSampledTexture(1, DepthCopyRhi, ERHISamplerType::LinearClamp);
							List.BindSampledTexture(2, FroxelRhi, ERHISamplerType::LinearClamp);
							List.BindSampledTexture(3, ApRhi, ERHISamplerType::LinearClamp);
							List.BindStorageBuffer(0, ItemBuffer);
							List.BindStorageBuffer(1, VertexBuffer);
							List.BindIndexBuffer(IndexBuffer, 0, true);
							const U32 ItemIndex = Draw.ItemIndex;
							List.PushConstants(Pipeline, 0, KTranslucentWorkBlockBytes, &ItemIndex);
							List.DrawIndexed(Draw.IndexCount, 1, Draw.FirstIndex, 0, 0);
						}
						List.EndRendering();
					};
				}).IsValid())
				return Reject("Translucent forward pass recording failed");
		}

		Result.CopyPasses = 1;
		Result.ForwardPasses = DrawList->empty() ? 0u : 1u;
		Result.bForwardRan = !DrawList->empty();
		Out.View = Camera.View;
		Out.Width = Camera.Width;
		Out.Height = Camera.Height;
		Out.OutColor = OutColor;
		Out.Result = Result;
		Recording = true;
		const Page::FTransferTicket RecordedTicket = Ticket;
		Graph.OnFrameSubmitted([this,SlotIndex,RecordedTicket](const FRHIFrameReceipt& Receipt)
		{
			Recording = false;
			if (!Receipt.Epoch && SlotIndex < UploadTickets.size() &&
				UploadTickets[SlotIndex].Generation == RecordedTicket.Generation)
				UploadTickets[SlotIndex] = {};
		});
		return true;
	}
};
} // namespace

std::unique_ptr<ITranslucentPass> MakeTranslucentPass()
{
	return std::make_unique<FTranslucentPass>();
}
} // namespace Maho::GpuScene
