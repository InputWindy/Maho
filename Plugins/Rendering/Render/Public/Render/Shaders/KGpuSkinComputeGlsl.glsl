#version 450
// Maho GPU skinning cache (task W1B.2): one dispatch -> CurrPosition, PrevPosition, CurrNormal,
// CurrTangent for every vertex of one mesh. The four SSBOs are the first four Set 0 storage slots
// (binding 12..15) and the dispatch descriptor travels as a 32-byte push constant.
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

struct GpuSkinDispatchDesc
{
	uint  VertexCount;          // vertices to skin this dispatch
	uint  BoneCount;            // entries in each bone palette
	uint  ThreadGroupSize;      // must be 64 (checked below: a mismatch is a caller bug, not UB)
	uint  bHasPreviousFrame;    // 1 = skin PrevPosition with the previous palette
	float WeightSumEpsilon;     // rescale threshold, mirrors Animation::KGpuSkinWeightSumEpsilon
	uint  FrameNumber;          // frame the CURRENT palette was sampled at
	uint  PreviousFrameNumber;  // frame the PREVIOUS palette was sampled at
	uint  Reserved;
};

struct GpuSkinSourceVertex
{
	vec4  Position;             // xyz + pad
	vec4  Normal;               // xyz + pad
	vec4  Tangent;              // xyz = tangent, w = handedness
	uvec4 PackedBoneIndices;    // x = 4 x uint8 (byte 0 = influence 0)
	vec4  BoneWeights;          // w0..w3
};

struct GpuSkinnedVertex
{
	vec4 CurrPosition;          // xyz + pad
	vec4 PrevPosition;          // xyz + pad
	vec4 CurrNormal;            // xyz + pad
	vec4 CurrTangent;           // xyz = tangent, w = handedness
};

// The four SSBOs are declared WITHOUT a block instance name on purpose: only then are the member
// identifiers (`SourceVertices`, `CurrentBoneMatrices`, ...) injected into the global scope, which is
// what lets `LoadBoneMatrix` read the palettes directly. With an instance name every access would have
// to be spelled `Instance.Member`, and glslang rejects the short form ("undeclared identifier").
layout(std430, binding = 12) readonly buffer GpuSkinSourceVertexBuffer
{
	GpuSkinSourceVertex SourceVertices[];
};

layout(std430, binding = 13) readonly buffer GpuSkinCurrentBoneMatrixBuffer
{
	vec4 CurrentBoneMatrices[];   // four column-major vec4 per bone
};

layout(std430, binding = 14) readonly buffer GpuSkinPreviousBoneMatrixBuffer
{
	vec4 PreviousBoneMatrices[];
};

layout(std430, binding = 15) writeonly buffer GpuSkinnedVertexBuffer
{
	GpuSkinnedVertex SkinnedVertices[];
};

// The per-dispatch descriptor (`GpuSkinPushConstants`, 32 B) is GENERATED:
// `Public/Render/Shaders/Blocks/GpuSkinPushConstants.block` is its only source of truth -- it owns the
// layout of the record defined above -- and the marker below sits at the EXACT position the hand-written
// `layout(push_constant) uniform GpuSkinPushConstants { GpuSkinDispatchDesc Dispatch; };` declaration
// used to occupy. `BuildGpuSkinComputeSource` (`Public/Render/GpuSkinning.h`) replaces it before the
// kernel is handed to the compiler, and the range the pipeline declares is the generated
// `KGpuSkinPushBlockBytes`, so 32 B cannot move on one side only.
//@MAHO_UBO_BLOCK@

// One palette entry as a column-major mat4, exactly like UE's `FBoneMatrix` is three/four `float4`s
// read back to back (`GpuSkinCommon.ush`). `mul(Matrix, Vector)` is then the same product the CPU
// reference computes with `FMat4::operator*(FVec4)`, because `FMat4::M` is already column-major.
mat4 LoadBoneMatrix(bool bPrevious, uint BoneIndex)
{
	uint Base = BoneIndex * 4u;
	if (bPrevious)
	{
		return mat4(PreviousBoneMatrices[Base + 0u], PreviousBoneMatrices[Base + 1u],
			PreviousBoneMatrices[Base + 2u], PreviousBoneMatrices[Base + 3u]);
	}
	return mat4(CurrentBoneMatrices[Base + 0u], CurrentBoneMatrices[Base + 1u],
		CurrentBoneMatrices[Base + 2u], CurrentBoneMatrices[Base + 3u]);
}

void main()
{
	uint VertexIndex = gl_GlobalInvocationID.x;
	if (VertexIndex >= Dispatch.VertexCount || Dispatch.BoneCount == 0u
		|| Dispatch.ThreadGroupSize != 64u)
	{
		return;
	}

	GpuSkinSourceVertex Source = SourceVertices[VertexIndex];
	vec3 LocalPosition = Source.Position.xyz;
	vec3 LocalNormal   = Source.Normal.xyz;
	vec4 LocalTangent  = Source.Tangent;
	bool bHasPrevious  = (Dispatch.bHasPreviousFrame != 0u);

	uint BoneIndex0 = (Source.PackedBoneIndices.x >> 0u)  & 0xFFu;
	uint BoneIndex1 = (Source.PackedBoneIndices.x >> 8u)  & 0xFFu;
	uint BoneIndex2 = (Source.PackedBoneIndices.x >> 16u) & 0xFFu;
	uint BoneIndex3 = (Source.PackedBoneIndices.x >> 24u) & 0xFFu;

	vec3  CurrPosition = vec3(0.0);
	vec3  PrevPosition = vec3(0.0);
	vec3  CurrNormal   = vec3(0.0);
	vec3  CurrTangent  = vec3(0.0);
	float TotalWeight  = 0.0;

	for (uint Influence = 0u; Influence < 4u; ++Influence)
	{
		float Weight = Source.BoneWeights[Influence];
		if (!(Weight > 0.0))
		{
			continue; // a zero / negative / NaN weight is "no influence", exactly like the CPU
		}

		uint BoneIndex = 0u;
		if (Influence == 0u)      { BoneIndex = BoneIndex0; }
		else if (Influence == 1u) { BoneIndex = BoneIndex1; }
		else if (Influence == 2u) { BoneIndex = BoneIndex2; }
		else                      { BoneIndex = BoneIndex3; }
		if (BoneIndex >= Dispatch.BoneCount)
		{
			continue; // an out-of-range bone is skipped, never read past the palette
		}

		mat4 Matrix = LoadBoneMatrix(false, BoneIndex);
		CurrPosition += (Matrix * vec4(LocalPosition, 1.0)).xyz * Weight;
		CurrNormal   += (Matrix * vec4(LocalNormal, 0.0)).xyz * Weight;
		CurrTangent  += (Matrix * vec4(LocalTangent.xyz, 0.0)).xyz * Weight;

		if (bHasPrevious)
		{
			mat4 PreviousMatrix = LoadBoneMatrix(true, BoneIndex);
			PrevPosition += (PreviousMatrix * vec4(LocalPosition, 1.0)).xyz * Weight;
		}

		TotalWeight += Weight;
	}

	if (!(TotalWeight > 0.0))
	{
		// An unweighted vertex is a rigid attachment: it follows the mesh unchanged.
		CurrPosition = LocalPosition;
		CurrNormal   = LocalNormal;
		CurrTangent  = LocalTangent.xyz;
		PrevPosition = LocalPosition;
	}
	else if (abs(TotalWeight - 1.0) > Dispatch.WeightSumEpsilon)
	{
		// Rounded importer weights would shrink the mesh; rescaling by the ACTUAL sum is the fix
		// `Animation::SkinMeshCpu` applies at exactly the same point of the computation.
		float InvWeight = 1.0 / TotalWeight;
		CurrPosition *= InvWeight;
		PrevPosition *= InvWeight;
		CurrNormal   *= InvWeight;
		CurrTangent  *= InvWeight;
	}

	if (!bHasPrevious)
	{
		// The documented "a stale bone matrix is worse than no motion at all" rule: no previous
		// palette means a ZERO motion vector, never last frame's leftover bytes.
		PrevPosition = CurrPosition;
	}

	vec3 NormalOut  = (dot(CurrNormal, CurrNormal) > 0.0) ? normalize(CurrNormal) : vec3(0.0);
	vec3 TangentOut = (dot(CurrTangent, CurrTangent) > 0.0) ? normalize(CurrTangent) : vec3(0.0);

	SkinnedVertices[VertexIndex].CurrPosition = vec4(CurrPosition, 0.0);
	SkinnedVertices[VertexIndex].PrevPosition = vec4(PrevPosition, 0.0);
	SkinnedVertices[VertexIndex].CurrNormal   = vec4(NormalOut, 0.0);
	SkinnedVertices[VertexIndex].CurrTangent  = vec4(TangentOut, LocalTangent.w);
}
