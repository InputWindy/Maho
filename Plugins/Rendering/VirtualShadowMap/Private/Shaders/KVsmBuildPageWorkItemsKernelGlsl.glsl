
// GENERATED: `Shaders/Blocks/VsmPageWorkParams.block` (std140, `binding 0`, 16 B: one `uvec4` whose `x`
// is `MaxPages`, the OUTPUT bound). The block is the ONE number this kernel needs from the host, and
// `VsmGpuPageWorkItems.h` pins `FVsmPageWorkItemUniforms` against the generated offsets.
//@MAHO_UBO_BLOCK@

void main()
{
  uint PageSlot = gl_GlobalInvocationID.x;

  // The OUTPUT bound first: `PageClip` / `DrawCommands` / `CasterRange` are `MaxPages` records long, so a page
  // slot beyond it would write past them. Then the GPU-side count: `RasterCount[0]` is M4-B's "pages to
  // raster this frame" and lives on the device — this pass never learns it on the host.
  uint MaxPages = U.VsmPageWorkMeta.x;
  if (PageSlot >= MaxPages)
  {
    return;
  }
  uint PageCount = VsmPageRasterCount[0];
  if (PageSlot >= PageCount)
  {
    return;
  }

  // The word is decoded by the shared codec of `VsmPageRasterPacking.h` — the same definition M4-B encodes
  // with, so the field names below (`VsmId`, `Mip`, `PageX`, `PageY`) are the ABI's own names.
  VsmPageToRaster Page = VsmDecodePageToRaster(VsmPagesToRaster[PageSlot]);

  // ── 1) The indirect dispatch arguments, accumulated ON THE GPU ─────────────────────────────────
  //
  // `EmitPageToProcess`, VirtualShadowMapPhysicalPageManagement.usf:773-779: every page contributes
  // TILES_PER_PAGE_1D (16) thread groups to the consuming 1D dispatch. The buffer must already be cleared to
  // UE's own 1D indirect clear value, `FIntVector3(0,1,1)`
  // (`CreateAndClearIndirectDispatchArgs1D`, VirtualShadowMapArray.cpp:1918 via RendererPrivateUtils.h:482-485),
  // which is what the recorder fills before this kernel runs.
  //
  // UE also uses the offset this call returns as the page's slot in the EMITTED list
  // (`OutSelectedPhysicalIndexBuffer[GroupCount >> LOG2_TILES_PER_PAGE_1D] = PhysicalPageIndex`, `:778`).
  // Maho's input list is already compact and slot-ordered (M4-B writes entry i for its i-th page), so slot i
  // IS page i. Re-addressing the list by the atomic's return value would break the single invariant the
  // consumer relies on — `PageSlot = GroupIndex >> 4` must read `VsmPagesToRaster[PageSlot]` — and Vulkan
  // specifies no order for atomics. The ACCUMULATION (the part that must be device-side and must be "+16 per
  // page") is kept verbatim; only the re-addressing is dropped, because there is nothing to re-address.
  atomicAdd(VsmPageWorkDispatchArgs[0], VSM_TILES_PER_PAGE_1D);

  // ── 2) The page clip matrix ──────────────────────────────────────────────────────────────────
  //
  // `PageClip[pageSlot] = VsmMakePageClipFromUv(PageX, PageY, Mip) * WorldToShadowUV` — the CPU reference's
  // own composition: `VsmMakePageClipFromUvForMip` in `VirtualShadowMap/VsmMath.h`, folded onto the record's
  // `WorldToShadowUV`. `VsmMakePageClipFromUv` here is the CORE function of `VirtualShadowMap/VsmShaders.h`
  // (`KVsmCoreGlsl`) — this file declares no page-clip arithmetic of its own. The vertex stage then reads this
  // ONE matrix per page and needs no per-page push constant and no per-page viewport.
  VsmPageClip[PageSlot] =
    VsmMakePageClipFromUv(Page.PageX, Page.PageY, Page.Mip) * VsmProjections[Page.VsmId].WorldToShadowUV;

  // ── 3) The per-page draw command ─────────────────────────────────────────────────────────────
  //
  // `FirstInstance = pageSlot` is what makes the page's identity survive into the vertex stage as
  // `gl_InstanceIndex`; `InstanceCount = 1` because one command designates exactly one page. The index range
  // comes from the reserved `CasterRangePerPage` (see `FVsmCasterRangePerPage`): until O6 fills it the range is
  // zero, i.e. a legal zero-work indirect draw.
  VsmCasterRangePerPage Caster = VsmCasterRange[PageSlot];
  VsmDrawIndexedCommand Command;
  Command.IndexCount = Caster.IndexCount;
  Command.InstanceCount = 1u;
  Command.FirstIndex = Caster.FirstIndex;
  Command.VertexOffset = Caster.VertexOffset;
  Command.FirstInstance = PageSlot;
  VsmDrawCommands[PageSlot] = Command;
}
