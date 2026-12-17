/// Shared GPAG -> camera traversal -> depth -> HZB device fixture.
#pragma once

#include "RasterSheet.h"

#include <GpuScene/IDepthRaster.h>
#include <TextureBuilder/TextureBuilder.h>

#include <format>

namespace Maho::Test::DepthDevice
{
using namespace Maho::Test::VertexDevice;
using namespace Maho;
using namespace Maho::GpuScene;
namespace TB = Maho::TextureBuilder;
namespace GH = GeometryBuilder::Hierarchy;

using namespace Maho::Test::RasterSheet;

inline bool Filled(const std::vector<U32>& Pixels,U32 Expected)
{
	return !Pixels.empty() && std::all_of(Pixels.begin(),Pixels.end(),[=](U32 D){ return D==Expected; });
}

// Derive the extent and minimum of each clipped source rectangle directly
// from the original winners. Never use one device level to verify the next.
inline bool CorrectPyramid(U32 Width,U32 Height,const std::vector<U32>& Depth,const std::vector<U32>& Pyramid)
{
	if (!Width || !Height || Depth.size()!=U64(Width)*Height) return false;
	std::size_t Word{};
	for (U64 Side=2;; Side*=2)
	{
		for (U64 Y=0; Y<Height; Y+=Side)
			for (U64 X=0; X<Width; X+=Side)
			{
				U32 Furthest = UINT32_MAX;
				for (U64 J=Y; J<Y+Side && J<Height; ++J)
					for (U64 I=X; I<X+Side && I<Width; ++I)
					{
						const U32 Code = Depth[J*Width+I];
						Furthest = (std::min)(Furthest,Code?Code-1:0);
					}
				if (Word>=Pyramid.size() || Pyramid[Word++]!=Furthest) return false;
			}
		if (Side>=Width && Side>=Height) return Word==Pyramid.size();
	}
}

inline bool CorrectPyramid(const FDepthResult& D)
{
	return CorrectPyramid(D.Width,D.Height,D.Depth,D.Pyramid);
}

struct FFixture : FVertexDevice
{
	std::unique_ptr<IDepthRaster> Raster;
	FDepthFrame Depth;
	FDepthResult Pixels;
	U64 Sequence{};
	ERasterType RasterType = ERasterType::Hardware;
	U32 MaxPixels = 256, TaskCapacity{};
	bool ShadowCasters{}, VirtualShadowMap{};
	// Optional graph-local consumer. Its passes run before TEX8 compaction.
	FRDGPlan ConsumerPlan{};
	TUniqueFunction<bool(IRDGBuilder&,std::size_t,const FView&,const FDepthFrame&,bool)> AfterDepth;
	FRHIFrameReceipt Receipt;
	std::unique_ptr<TextureGpu::ITextureResidency> Images;
	TextureGpu::FTextureFrame Texture;
	TextureGpu::FTextureResult Feedback;
	std::vector<std::vector<std::byte>> Data;
	std::vector<TextureGpu::FPageChange> Pinned;

	// Alpha is zero on the left and one on the right. Unlike vertex
	// prefetch, the mask must pass through the real fragment sampler.
	bool RegisterTexture()
	{
		TB::FInput Input;
		Input.Width = Input.Height = 8;
		Input.StorageType = TB::EStorageType::Resident;
		Input.AddressU = Input.AddressV = TB::EAddressType::Clamp;
		std::array<std::byte,8*8*4> Image{};
		for (U32 I=0; I<64; ++I) if (I%8>=4) Image[4*I+3] = std::byte{255};
		Input.Layers = {{TB::ESemanticType::ColorSrgb,0,Image}};
		FVirtualResourceCache Cache(Temp.Get());
		auto Reader = std::make_shared<FVirtualResourceReader>();
		auto D = std::make_shared<TB::FDirectory>();
		FVirtualResourceId Id;
		std::vector<std::byte> Bytes;
		if (!TB::Build(Input,Bytes) || !TB::Identity(Input,Id) ||
			Cache.Publish(Id,Bytes)!=EVirtualResourcePublication::Published ||
			!Cache.OpenVerified(Id,*Reader) || !TB::DecodeDirectory(*Reader->GetDirectory(),*D)) return false;
		TextureGpu::FStreamResource Resource{Generation,Reader,D,{}};
		Data.resize(D->Pages.size());
		const U32 Pages = static_cast<U32>(Data.size());
		for (U32 I=0; I<Pages; ++I)
		{
			if (!Reader->ReadPage(I+1,Data[I])) return false;
			Resource.Pinned.push_back({I+1,Data[I]});
			Pinned.push_back({0,I+1,I,Generation,Data[I]});
		}
		auto* Service = GetService<TextureGpu::ITextureGpu>();
		if (!Service) return false;
		Images = Service->CreateResidency();
		return Images && Images->Initialize(std::span(&Resource,1),Pages,Pages,0,Error);
	}

	bool Start(Test::FCaseContext& Context,bool Textured=false,U32 Capacity=2,U32 MaxSamples=64,
		const GH::FHierarchy& Mesh=Quad(),const FCatalog* Custom=nullptr)
	{
		const FVirtualResourceId Dag{GH::KProducerType,GH::KVersion,
			ComputeSha256(std::as_bytes(std::span(&Session,1)))};
		if (!Open(Context,Mesh,Dag,Generation,1,Textured) || (Textured && !RegisterTexture())) return false;
		Raster = GetService<IGpuScene>()->CreateDepthRaster();
		TaskCapacity = Capacity;
		const auto Instances = Custom?static_cast<U32>(Custom->Instances.size()):2u;
		const FViewBudget Budget{Instances,Instances,0,Instances*static_cast<U32>(Directory->Nodes.size()),ShadowCasters,VirtualShadowMap};
		return Raster && Scene->Initialize(Custom?*Custom:Catalog(Textured),Instances,0,Error) &&
			Factory->InitializeView(Capacity,true,Budget,Error) &&
			Raster->Initialize(MaxPixels,true,MaxSamples,Error,Sequence?Capacity:0,RasterType,Capacity);
	}

	enum class EMode { Inspect, Production, Reject, Stale, WrongArguments };

	U64 Submit(const FBatch& Batch,FView V=Camera,EMode Mode=EMode::Inspect)
	{
		Frame = {};
		Depth = {};
		Texture = {};
		Recorded = false;
		const bool Inspect = Mode!=EMode::Production;
		Feature.Setup = [&](IRDGBuilder& G,const FFrameAdvance& Adv)
		{
			const GeometryGpu::FPageChange Pin{0,0,0,Generation,Root};
			if (!Residency->Record(G,Adv.Slot,std::span(&Pin,Installed?0:1),{},false,Frame.Geometry,Error) ||
				!Scene->Record(G,Adv.Slot,Batch,Frame.Scene,Error)) return;
			const auto Use = [&](IRDGBuilder& Builder,const TextureGpu::FTextureFrame& T)
			{
				auto View = V;
				View.TextureView = T.View;
				if (!Factory->RecordView(Builder,Adv.Slot,Frame.Scene,Frame.Geometry,T,View,Inspect,Frame.Vertices,Error))
					return false;
				auto TasksInView = Frame.Vertices;
				if (Mode==EMode::Stale) ++TasksInView.SceneSnapshot;
				if (Mode==EMode::WrongArguments) TasksInView.Arguments = TasksInView.TreeArguments;
				return Raster->Record(Builder,Adv.Slot,Frame.Scene,Frame.Geometry,T,View,TasksInView,Inspect,Depth,Error,Sequence) &&
					(!AfterDepth || AfterDepth(Builder,Adv.Slot,View,Depth,Inspect));
			};
			const auto Uploads = std::span(Pinned).first(Installed?0:Pinned.size());
			Recorded = Images ? Images->Record(G,Adv.Slot,Uploads,{},false,Texture,Error,V.View,Use) : Use(G,{});
			if (!Recorded || Mode==EMode::Reject) G.FailFrame();
		};
		auto Plan = DepthPlan(V.Width,V.Height,Sequence!=0,Inspect,RasterType,TaskCapacity);
		const auto Add = [&](FRDGPlan P)
		{
			Plan.Buffers += P.Buffers;
			Plan.Textures += P.Textures;
			Plan.Passes += P.Passes;
		};
		Add(GeometryGpu::ResidencyPlan(!Installed));
		if (Images) Add(TextureGpu::ResidencyPlan(!Installed));
		Add(ScenePlan(!Installed,true,false));
		Add(KVertexViewPlan);
		Add(ConsumerPlan);
		const U64 Epoch = Execute(&Plan);
		Receipt = Render->GetLastFrameReceipt();
		return Epoch;
	}

	bool Finish(const FFrame& Work,const FDepthFrame& Ticket)
	{
		if (!Drain()) return false;
		const bool Vertices = Read(Work);
		const bool DepthOK = Raster->Ready(Ticket) && Raster->Consume(Ticket,Pixels,Error);
		const bool TextureOK = !Images || Images->Consume(Texture,Feedback,Error);
		return Vertices && DepthOK && TextureOK && Pixels.View==Result.View &&
			Pixels.Faces==Result.FullFaces && Pixels.Clusters==Result.Valid;
	}

	bool Draw(const FBatch& Batch,FView V=Camera,EMode Mode=EMode::Inspect)
	{
		if (!Submit(Batch,V,Mode)) return false;
		const bool Valid = Finish(Frame,Depth);
		if (Sequence && (Raster->CanConfirm(Depth,Receipt)!=Valid || !Raster->Confirm(Depth,Receipt,Valid)))
			return false;
		return Valid;
	}

	void Stop(Test::FCaseContext& Context)
	{
		MAHO_TEST_CHECK(Context,Drain() && Raster->Close() && (!Images || Images->Close()));
		Raster.reset();
		Images.reset();
		FVertexDevice::Stop(Context);
	}
};

// Check the *consumed* indices, not their nondeterministic append order.
// Main and deferred partition the sealed input. Every post index must
// originate in the deferred list and be visible in the new projection.
inline bool TemporalProducts(const FDepthResult& D)
{
	if (D.Depth!=D.ReferenceDepth || D.Visibility!=D.ReferenceVisibility ||
		D.Visibility.size()!=2*D.Depth.size() || D.MainVisibility.size()!=D.Visibility.size() ||
		D.RankToTask.size()!=D.Clusters || D.TaskToRank.size()!=D.Clusters || !CorrectPyramid(D) ||
		!CorrectPyramid(D.Width,D.Height,D.MainDepth,D.MainPyramid) ||
		D.ReferenceHeader[13] || D.ReferenceHeader[10]!=D.Clusters || D.ReferenceHeader[11]!=D.Faces ||
		D.ReferenceHeader[17]<D.Fragments || D.Witnesses.size()!=KDepthWitnessWords*D.Clusters ||
		D.MainTasks.size()!=D.MainArguments[1] || D.PostTasks.size()!=D.PostArguments[1] ||
		D.MainTasks.size()+D.Deferred!=D.Clusters || D.DeferredTasks.size()!=D.Deferred ||
		D.Deferred!=D.Retested || D.Culled+D.PostTasks.size()!=D.Deferred ||
		D.MainFaces+D.PostFaces+D.CulledFaces!=D.Faces) return false;
	std::vector<U32> Marks(D.Clusters);
	for (const auto I : D.MainTasks)
	{
		if (I>=D.Clusters || Marks[I] || D.Witnesses[I*KDepthWitnessWords+8] ||
			!D.Witnesses[I*KDepthWitnessWords] || D.Witnesses[I*KDepthWitnessWords]>=5) return false;
		Marks[I] = 1;
	}
	for (const auto I : D.DeferredTasks)
	{
		if (I>=D.Clusters || Marks[I] || D.Witnesses[I*KDepthWitnessWords]!=5) return false;
		const auto Retest = D.Witnesses[I*KDepthWitnessWords+8];
		if (Retest<3 || Retest>5) return false;
		Marks[I] = Retest;
	}
	for (const auto I : D.PostTasks)
	{
		if (I>=D.Clusters || (Marks[I]!=3 && Marks[I]!=4)) return false;
		Marks[I] = 1;
	}
	return static_cast<U64>(std::ranges::count(Marks,5u))==D.Culled;
}
} // namespace Maho::Test::DepthDevice
