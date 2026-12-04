# `VirtualTexture.dll` — the unified SVT + RVT virtual-texturing engine (phase ③ of the VG/VT master plan).
#
# What it owns:
#   - ONE fixed physical atlas (per layer) of `136 x 136` tiles, a multi-mip `R32_UInt` page table per
#     registered virtual texture, and a ring of `CpuToGpu` staging + feedback buffers;
#   - the SVT path: a `.mvtex` archive is addressed ONE TILE AT A TIME through
#     `IVirtualFileSystem::ReadFileRange`, uploaded with the frame-recorded (non-blocking)
#     `IRHICommandList::CopyBufferToTexture`;
#   - the RVT path: a registered `IVirtualTextureBakeProvider` produces pages on the GPU, on demand, and
#     `MarkRegionDirty` re-produces only the pages an edit touched;
#   - GPU feedback driven LRU streaming: a shader appends a page request to a persistently mapped ring,
#     the CPU drains it at the next frame boundary with zero staging and zero `WaitIdle`.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS VirtualTexture.dll`):
#   INTERFACE_DEPS  RHI.Interfaces      (`Public/VirtualTexture/IVirtualTexture.h` names `FRHITextureHandle`
#                                        / `FRHIBufferHandle` / `IRHICommandList`: header-only, no `.lib`)
#                   Render.Interfaces   (`IRenderFeature` / `IRDGBuilder` in the Private sources only)
#                   Math                (a consumer of this header very likely works in engine vectors)
#   PRIVATE_DEPS    VFS.Interfaces      (the `.mvtex` tile read; `VFS.dll` is resolved at RUN time through
#                                        `Maho::GetVFS()`, never at link time)
#                   Log.Interfaces      (the log macros resolve through the service registry)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# Independence red line: this target names NO `NanoMesh` / `GPUDriven` interface and its sources include
# no such header. The virtual-GEOMETRY plugins are equally blind to this one, so the two mechanisms can be
# installed, hot-reloaded and uninstalled in any combination.
#
# `RHI` / `Render` are configured BEFORE this directory in `Plugins/CMakeLists.txt`, so naming their
# header-only `.Interfaces` targets here is a forward reference the configure order already satisfies.
maho_add_plugin(
	NAME VirtualTexture
	TYPE Runtime
	HEADERS
		Public/VirtualTexture/IVirtualTexture.h
		Public/VirtualTexture/VirtualTextureCodec.h
	SOURCES
		Private/VirtualTextureModule.cpp
	INTERFACE_DEPS
		RHI.Interfaces
		Render.Interfaces
		Math
	PRIVATE_DEPS
		VFS.Interfaces
		Log.Interfaces
)
