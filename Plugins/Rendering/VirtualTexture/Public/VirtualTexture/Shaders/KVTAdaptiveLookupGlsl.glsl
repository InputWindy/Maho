// Maho Adaptive Virtual Texture indirection (from <VirtualTexture/VirtualTextureAdaptive.h>)
// CPU twin: VTResolveAdaptiveAddress. UE 5.6 reference: VirtualTextureCommon.ush:294-325.
const uint KVTAdaptiveOffsetMaskGLSL     = 0xfffu;
const uint KVTAdaptiveYOffsetShiftGLSL   = 12u;
const uint KVTAdaptiveMaxLevelShiftGLSL  = 24u;
const uint KVTAdaptiveMaxLevelMaskGLSL   = 0xfu;
const uint KVTAdaptiveLevelBiasShiftGLSL = 28u; // Maho extension: UE leaves bits 28..31 unused
const uint KVTAdaptiveLevelBiasMaskGLSL  = 0xfu;

// The decoded block description (the UE `VTPageTableUniform` fields this lookup rewrites).
struct FVTAdaptiveUniform
{
	uint XOffsetInPages;
	uint YOffsetInPages;
	uint MaxLevel;
	uint AdaptiveLevelBias;
	uint SizeInPages;
};

// UE: `XOffset = Packed & 0xfff`, `YOffset = (Packed >> 12) & 0xfff`, `MaxLevel = (Packed >> 24) & 0xf`.
FVTAdaptiveUniform VTDecodeAdaptiveIndirect(uint PackedDesc)
{
	FVTAdaptiveUniform Result;
	Result.XOffsetInPages    = PackedDesc & KVTAdaptiveOffsetMaskGLSL;
	Result.YOffsetInPages    = (PackedDesc >> KVTAdaptiveYOffsetShiftGLSL) & KVTAdaptiveOffsetMaskGLSL;
	Result.MaxLevel          = (PackedDesc >> KVTAdaptiveMaxLevelShiftGLSL) & KVTAdaptiveMaxLevelMaskGLSL;
	Result.AdaptiveLevelBias = (PackedDesc >> KVTAdaptiveLevelBiasShiftGLSL) & KVTAdaptiveLevelBiasMaskGLSL;
	Result.SizeInPages       = 1u << Result.MaxLevel;
	return Result;
}

// Applies one indirection cell. Returns false (and leaves every out-parameter untouched) when the cell
// holds no adaptive block, which is exactly UE's `if (PackedAdaptiveDesc != 0)` guard.
bool VTApplyAdaptivePageTableEntry(uint PackedDesc, vec2 GridPos,
	inout FVTAdaptiveUniform InOutUniform, inout vec2 UV, inout int vLevel,
	inout vec2 dUVdx, inout vec2 dUVdy)
{
	if (PackedDesc == 0u)
	{
		return false;
	}
	InOutUniform = VTDecodeAdaptiveIndirect(PackedDesc);
	const int LocalLevel = vLevel - int(InOutUniform.AdaptiveLevelBias);
	if (LocalLevel < 0 || LocalLevel >= int(InOutUniform.MaxLevel))
	{
		// The block does not store this level (its chain is shifted): stay on the dense entry.
		return false;
	}
	vLevel = LocalLevel;
	dUVdx *= float(InOutUniform.SizeInPages);
	dUVdy *= float(InOutUniform.SizeInPages);
	UV = fract(GridPos);
	return true;
}

// The complete lookup, driven by the caller's indirection texture: the two lines a material writes.
// `PageTableIndirection` must be `R32_UInt`; `CellCount` is `GetIndirectGridX/Y` of the grid desc.
void VTSampleAdaptivePageTable(usampler2D PageTableIndirection, vec2 UV, uvec2 CellCount,
	inout FVTAdaptiveUniform InOutUniform, inout vec2 InOutUV, inout int vLevel,
	inout vec2 dUVdx, inout vec2 dUVdy)
{
	const vec2 GridPos = InOutUV * vec2(CellCount);
	const ivec2 GridCoord = ivec2(floor(GridPos));
	if (GridCoord.x < 0 || GridCoord.y < 0 || GridCoord.x >= int(CellCount.x)
		|| GridCoord.y >= int(CellCount.y))
	{
		return; // outside the virtual space: the dense chain clamps, exactly like the CPU resolver
	}
	const uint PackedDesc = texelFetch(PageTableIndirection, GridCoord, 0).r;
	if (!VTApplyAdaptivePageTableEntry(PackedDesc, GridPos, InOutUniform, InOutUV, vLevel, dUVdx, dUVdy))
	{
		return; // no adaptive block: the caller keeps sampling the dense chain
	}
}
