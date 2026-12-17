/// GPU-produced UV footprints can warm a future view using the same exact
/// table and sparse demand queue as the main view. No inspection allocation.
#pragma once

#include <TextureGpu/ITextureGpu.h>

namespace Maho::TextureGpu
{
struct FTexturePrefetch
{
	static constexpr std::string_view Program = "Texture.Prefetch";
	struct FPush
	{
		U32 SnapshotLo, SnapshotHi, FirstProbe, Count;
	};

	[[nodiscard]] static FRHIComputePipelineDesc Describe(std::span<const U32> Spirv)
	{
		FRHIComputePipelineDesc Desc;
		Desc.ComputeSpirv = Spirv;
		Desc.PushConstantBytes = sizeof(FPush);
		Desc.SampledTextureBindingCount = 1;
		Desc.StorageBufferBindingCount = 8;
		Desc.DebugName = Program;
		return Desc;
	}

	/// Call inside the FTexturePasses callback with the cached pipeline and
	/// a storage buffer of FProbe records. First and Count are record indices.
	[[nodiscard]] static bool Add(IRDGBuilder& Graph,const FTextureFrame& Frame,
		FRHIComputePipelineHandle Pipeline,FRDGBufferHandle Input,U32 First,U32 Count)
	{
		if (!Pipeline.IsValid() || !Input.IsValid() || !Count || Count>64*65535 ||
			Graph.GetBufferSize(Input)/sizeof(FProbe)<U64(First)+Count) return false;
		const FPush Push{static_cast<U32>(Frame.Snapshot),static_cast<U32>(Frame.Snapshot>>32),First,Count};
		const auto T = Frame.Table, F = Frame.Feedback;
		const auto A = Frame.Pool;
		return Graph.AddPass(Program,[=](IRDGPassBuilder& Pass)->FRDGExecuteFn
		{
			Pass.ReadBuffer(Input,ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(T,ERHIBufferState::ShaderRead);
			Pass.ReadTexture(A,ERHITextureState::ShaderRead);
			Pass.WriteBuffer(F,ERHIBufferState::StorageReadWrite);
			return [=](const FRDGPassContext& C)
			{
				auto& L = C.CommandList;
				L.BindComputePipeline(Pipeline);
				L.PushComputeConstants(Pipeline,0,sizeof(Push),&Push);
				L.BindSampledTexture(0,C.GetRHITexture(A),ERHISamplerType::NearestClamp);
				L.BindStorageBuffer(0,C.GetRHIBuffer(Input));
				for (U32 I=1; I<=6; ++I) L.BindStorageBuffer(I,C.GetRHIBuffer(T));
				L.BindStorageBuffer(7,C.GetRHIBuffer(F));
				L.Dispatch((Push.Count+63)/64);
			};
		}).IsValid();
	}
};
} // namespace Maho::TextureGpu
