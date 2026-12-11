// Maho VirtualTexture: page-table painter raster (from <VirtualTexture/IVirtualTexture.h>)
// Ported from UE 5.6: Engine/Shaders/Private/PageTableUpdate.usf:21-110
// (`PageTableUpdateVS` + `PageTableUpdatePS_1/2/4`). One invocation owns one update rectangle.
#ifndef KVT_TABLE_WORDS
#define KVT_TABLE_WORDS 1
#endif

// One `uint4` per update rectangle -- the stride `PageTableUpdate.usf:42` reads out of `UpdateBuffer`.
//   x = PageX | PageY << 13 | ExtentLog2 << 26,  y = Entry0,  z = Entry1,  w = reserved
// The declaration is GENERATED from `Private/Shaders/Blocks/VTUpdateList.block`: the marker below sits
// at the EXACT position this hand-written block used to occupy, and
// `SpliceVTPageTableRasterBlocks` (`IVirtualTexture.h`) replaces it when the module assembles the
// kernel. The `uvec4` row is the CPU's `FVTPageTableGpuUpdate`, so the two cannot drift.
//@MAHO_UBO_BLOCK@

#if KVT_TABLE_WORDS == 1
layout(set = 0, binding = 20, r32ui) uniform uimage2D uPageTableMip;
#else
layout(set = 0, binding = 20, rg32ui) uniform uimage2D uPageTableMip;
#endif

// `OriginX / OriginY` is the registration's block origin inside a SHARED page-table address space
// (`IVirtualTextureService::GetPageTableRegionOffset`); it is 0 for a private page table, which is the
// default, so the same kernel serves both modes.
// This PUSH CONSTANT range is GENERATED too (`Private/Shaders/Blocks/VTPageTableRasterPush.block`): the
// marker is where `layout(push_constant) uniform VTPageTableRasterPush { ... } uRasterPush;` used to sit,
// and `KVTRasterPushBlockBytes` is the very size the pipeline declares.
//@MAHO_UBO_BLOCK@

layout(local_size_x = 64) in;

const uint KVTRasterPageXMask     = 0x1FFFu; // 13 bits: every page an axis can hold (4096)
const uint KVTRasterPageYShift    = 13u;
const uint KVTRasterExtentShift   = 26u;
const uint KVTRasterExtentMask    = 0xFu;    // 4 bits: every mip a Maho chain can have

void main()
{
	// `FirstUpdate + InstanceID * QuadsPerInstance + (VertexID >> 2)` in UE; here the invocation index IS the
	// update index, so the window arithmetic is the same addition without the quad/instance decode.
	const uint UpdateIndex = uRasterPush.FirstUpdate + gl_GlobalInvocationID.x;
	if (gl_GlobalInvocationID.x >= uRasterPush.NumUpdates)
	{
		return;
	}

	const uvec4 Packed = uUpdates[UpdateIndex];
	const int PageX    = int(Packed.x & KVTRasterPageXMask);
	const int PageY    = int((Packed.x >> KVTRasterPageYShift) & KVTRasterPageXMask);
	const uint LogSize = (Packed.x >> KVTRasterExtentShift) & KVTRasterExtentMask;
	const int  Size    = int(1u << LogSize);
	const ivec2 TableSize = imageSize(uPageTableMip);

	// `vSize = 1u << vLogSize; vCorner = vPage + vSize * CornerOffset` -- one rectangle, filled here.
	for (int Y = 0; Y < Size; ++Y)
	{
		const int TargetY = PageY + Y + int(uRasterPush.OriginY);
		if (TargetY < 0 || TargetY >= TableSize.y)
		{
			continue;
		}
		for (int X = 0; X < Size; ++X)
		{
			const int TargetX = PageX + X + int(uRasterPush.OriginX);
			if (TargetX < 0 || TargetX >= TableSize.x)
			{
				continue;
			}
			// The entry was packed ONCE on the CPU by `WritePageEntry`, from the SAME shadow this rectangle
			// came from -- the GPU path can therefore never disagree with the CPU path, and the fallback
			// (a `CopyBufferToTexture` of the very same words) is a byte-identical substitute.
#if KVT_TABLE_WORDS == 1
			imageStore(uPageTableMip, ivec2(TargetX, TargetY), uvec4(Packed.y, 0u, 0u, 0u));
#else
			imageStore(uPageTableMip, ivec2(TargetX, TargetY), uvec4(Packed.y, Packed.z, 0u, 0u));
#endif
		}
	}
}
