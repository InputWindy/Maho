#!/usr/bin/env python3
"""Offline Maho ShaderLibrary.bin (`MHSL` v1) builder.

Compiles every built-in runtime shader program offline via `glslangValidator`
for both Vulkan11 (SPIR-V 1.3) and Vulkan12 (SPIR-V 1.5), and writes a
deterministic `MHSL` v1 binary stamped with `KShaderRevision`.

Zero runtime shader compiler (`shaderc`, `ShaderProgramCompiler`,
`MaterialCompiler`) is needed in the engine tree or shipped binary.
"""

import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

# ── Exact C++ hash & token equivalents (`Shader/ContentHash.h`, `ShaderProgramKey.h`) ──

MASK64 = (1 << 64) - 1


def avalanche64(v: int) -> int:
    v = (v + 0x9E3779B97F4A7C15) & MASK64
    v = ((v ^ (v >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    v = ((v ^ (v >> 27)) * 0x94D049BB133111EB) & MASK64
    return (v ^ (v >> 31)) & MASK64


def define_token_from_text(text: str) -> bytes:
    data = text.encode("utf-8")
    lane_a = 0xCBF29CE484222325
    lane_b = 0x9E3779B97F4A7C15
    for b in data:
        lane_a = ((lane_a ^ b) * 0x100000001B3) & MASK64
        lane_b = ((lane_b + b + 1) * 0xC2B2AE3D27D4EB4F) & MASK64
        lane_b = (lane_b ^ (lane_b >> 27)) & MASK64
    n = len(data)
    lane_a = (lane_a ^ ((n * 0x9E3779B97F4A7C15) & MASK64)) & MASK64
    lane_b = (lane_b + ((n * 0x100000001B3) & MASK64)) & MASK64
    lane_a = avalanche64(lane_a)
    lane_b = avalanche64(lane_b)
    if lane_a == 0 and lane_b == 0:
        lane_a = 1
    return struct.pack(">QQ", lane_a, lane_b)


def append_text(h, text: str) -> None:
    b = text.encode("utf-8")
    h.update(struct.pack("<I", len(b)))
    h.update(b)


def compute_program_id_hash64(program_id: str) -> int:
    h = hashlib.sha256()
    append_text(h, "MahoProgramId")
    h.update(define_token_from_text(program_id))
    return struct.unpack(">Q", h.digest()[:8])[0]


def compute_defines_hash64(defines: list[tuple[str, str]]) -> int:
    items = sorted(
        (define_token_from_text(k), define_token_from_text(v))
        for k, v in defines
    )
    h = hashlib.sha256()
    append_text(h, "MahoDefines")
    h.update(struct.pack("<I", len(items)))
    for nt, vt in items:
        h.update(nt)
        h.update(vt)
    return struct.unpack(">Q", h.digest()[:8])[0]


def compute_program_key(
    stage: int,
    platform: int,
    compiler_abi: int,
    toolchain_digest64: int,
    glsl_bytes: bytes,
) -> tuple[int, int]:
    src_hash = hashlib.sha256(glsl_bytes).digest()[:16]
    h = hashlib.sha256()
    append_text(h, "Maho.ShaderProgram/1")
    h.update(struct.pack("<I", 1))
    h.update(struct.pack("<B", stage))
    h.update(struct.pack("<B", platform))
    h.update(struct.pack("<I", compiler_abi))
    h.update(struct.pack("<Q", toolchain_digest64))
    h.update(src_hash)
    d = h.digest()[:16]
    return struct.unpack(">QQ", d)


# ── Constants matching `ShaderPlatform.h` & `ShaderLibraryFormat.h` ──

STAGE_VERTEX = 0
STAGE_FRAGMENT = 1
STAGE_COMPUTE = 2

PLATFORM_VULKAN11 = 0
PLATFORM_VULKAN12 = 1

MHSL_MAGIC = 0x4C53484D
MHSL_VERSION = 1
MHSL_HEADER_BYTES = 64
MHSL_SECTION_BYTES = 56
MHSL_CATALOG_ENTRY_BYTES = 40
MHSL_BLOB_ENTRY_BYTES = 32

PROGRAM_TYPE_BUILTIN = 0

MARKER = "//@MAHO_UBO_BLOCK@"


def read_text(path: Path) -> str:
    raw = path.read_bytes()
    if raw.startswith(b"\xef\xbb\xbf"):
        raw = raw[3:]
    return raw.decode("utf-8").replace("\r\n", "\n").replace("\r", "\n")


def extract_generated_block_glsl(generated_header: Path) -> str:
    """Extract the `K<Prefix>BlockGlsl` raw string literal from `<Name>.generated.h`."""
    text = read_text(generated_header)
    m = re.search(
        r'BlockGlsl\s*=\s*R"([A-Za-z0-9_]*)\((.*?)\)\1";',
        text,
        re.DOTALL,
    )
    if not m:
        raise RuntimeError(f"Could not extract BlockGlsl from {generated_header}")
    return m.group(2)


def splice_blocks(
    source: str,
    blocks: list[tuple[str, str | None]],
    extra_newline: bool = False,
) -> str:
    """Replace each `//@MAHO_UBO_BLOCK@` marker in order with (block_glsl, binding_macro_or_None)."""
    out = []
    pos = 0
    for block_glsl, binding_val in blocks:
        idx = source.find(MARKER, pos)
        if idx < 0:
            raise RuntimeError(f"Expected marker {MARKER} not found in shader source")
        out.append(source[pos:idx])
        if binding_val is not None:
            out.append(f"#undef GD_UBO_BINDING\n#define GD_UBO_BINDING {binding_val}\n")
        out.append(block_glsl)
        if extra_newline:
            out.append("\n")
        pos = idx + len(MARKER)
    if source.find(MARKER, pos) >= 0:
        raise RuntimeError(f"Unconsumed marker {MARKER} remaining in shader source")
    out.append(source[pos:])
    return "".join(out)


def compile_glsl(
    glslang: str,
    source: str,
    stage: int,
    platform: int,
    debug_name: str,
    tmp_dir: Path,
) -> bytes:
    ext = {STAGE_VERTEX: "vert", STAGE_FRAGMENT: "frag", STAGE_COMPUTE: "comp"}[stage]
    target_env = "vulkan1.1" if platform == PLATFORM_VULKAN11 else "vulkan1.2"
    safe = re.sub(r"[^A-Za-z0-9_.-]", "_", debug_name)
    src_file = tmp_dir / f"{safe}.{ext}"
    spv_file = tmp_dir / f"{safe}.{target_env}.spv"
    src_file.write_bytes(source.encode("utf-8"))
    cmd = [
        glslang,
        "-V",
        "--target-env",
        target_env,
        "-S",
        ext,
        "-o",
        str(spv_file),
        str(src_file),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"glslangValidator failed for {debug_name} ({target_env}):\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\n"
            f"--- SOURCE ---\n{source[:2000]}"
        )
    spv = spv_file.read_bytes()
    if len(spv) < 4 or (len(spv) % 4) != 0:
        raise RuntimeError(f"Invalid SPIR-V size {len(spv)} for {debug_name}")
    magic = struct.unpack_from("<I", spv, 0)[0]
    if magic != 0x07230203:
        raise RuntimeError(f"Bad SPIR-V magic 0x{magic:08x} for {debug_name}")
    return spv


def build_program_list(src_root: Path, build_root: Path) -> list[tuple[str, int, str]]:
    """Assemble every built-in runtime shader program from the whitelisted plugins."""
    # Helper to load generated block headers from the build tree
    def blk(rel: str) -> str:
        p = build_root / rel
        if not p.is_file():
            raise RuntimeError(f"Missing generated UBO block header: {p}")
        return extract_generated_block_glsl(p)

    def glsl(rel: str) -> str:
        p = src_root / rel
        if not p.is_file():
            raise RuntimeError(f"Missing GLSL source: {p}")
        return read_text(p)

    programs: list[tuple[str, int, str]] = []

    # ── 1. Material Fallback (`Material.Fallback.Vertex` / `.Fragment`) ──
    mat_frame = blk("Plugins/Rendering/Material/GeneratedUboLayout/MaterialFrameConstants.generated.h")
    mat_push = blk("Plugins/Rendering/Material/GeneratedUboLayout/MaterialPushConstants.generated.h")
    mat_fb_v = splice_blocks(
        glsl("Plugins/Rendering/Material/Private/Shaders/KMaterialFallbackVertexGlsl.glsl"),
        [(mat_frame, None), (mat_push, None)],
        extra_newline=True,
    )
    mat_fb_f = splice_blocks(
        glsl("Plugins/Rendering/Material/Private/Shaders/KMaterialFallbackFragmentGlsl.glsl"),
        [(mat_frame, None)],
        extra_newline=True,
    )
    programs.append(("Material.Fallback.Vertex", STAGE_VERTEX, mat_fb_v))
    programs.append(("Material.Fallback.Fragment", STAGE_FRAGMENT, mat_fb_f))

    # ── 2. RenderKit HDR Resolve (`RenderKit.HdrResolve.Vertex` / `.Fragment`) ──
    rk_hdr_blk = blk("Plugins/Rendering/RenderKit/GeneratedUboLayout/HdrResolve.generated.h")
    pp_math = glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessMathGlsl.glsl")
    rk_v = glsl("Plugins/Rendering/RenderKit/Private/Shaders/KHdrResolveVertexShader.glsl")
    rk_ubo = splice_blocks(
        glsl("Plugins/Rendering/RenderKit/Private/Shaders/KHdrResolveUniformBlockGlsl.glsl"),
        [(rk_hdr_blk, None)],
    )
    rk_f = "#version 450\n" + pp_math + rk_ubo + glsl(
        "Plugins/Rendering/RenderKit/Private/Shaders/KHdrResolveFragmentBody.glsl"
    )
    programs.append(("RenderKit.HdrResolve.Vertex", STAGE_VERTEX, rk_v))
    programs.append(("RenderKit.HdrResolve.Fragment", STAGE_FRAGMENT, rk_f))

    # ── 3. SceneRenderer (`SceneRenderer.Mesh.Vertex` / `.Fragment`) ──
    sr_scene = blk("Plugins/Rendering/SceneRenderer/GeneratedUboLayout/MeshSceneUniform.generated.h")
    sr_push = blk("Plugins/Rendering/SceneRenderer/GeneratedUboLayout/MeshObjectPush.generated.h")
    sr_v = splice_blocks(
        glsl("Plugins/Rendering/SceneRenderer/Private/Shaders/KMeshFeatureVertexShader.glsl"),
        [(sr_scene, None), (sr_push, None)],
        extra_newline=True,
    )
    sr_f = splice_blocks(
        glsl("Plugins/Rendering/SceneRenderer/Private/Shaders/KMeshFeatureFragmentShader.glsl"),
        [(sr_scene, None)],
        extra_newline=True,
    )
    programs.append(("SceneRenderer.Mesh.Vertex", STAGE_VERTEX, sr_v))
    programs.append(("SceneRenderer.Mesh.Fragment", STAGE_FRAGMENT, sr_f))

    # Shared GPAG address and exact-column fetch for stream-out and later
    # raster/resolve programs. All source fragments have a version at byte 0.
    def geometry_part(name: str, *blocks: str) -> str:
        root = "Plugins/Rendering/GeometryGpu"
        source = glsl(f"{root}/Private/Shaders/KGeometry{name}Glsl.glsl")
        version, _, body = source.partition("\n")
        if version != "#version 450":
            raise RuntimeError(f"Geometry{name}: incompatible GLSL version")
        return splice_blocks(body, [
            (blk(f"{root}/GeneratedUboLayout/Geometry{block}.generated.h"), None)
            for block in blocks
        ])

    geometry_fetch = geometry_part("Fetch", "Directory", "Table", "Pool")
    geometry_stream = geometry_part("Stream", "Stream", "Scan")
    for kernel in ("Scan", "Args", "Decode"):
        body = geometry_part("Args", "Args") if kernel == "Args" else geometry_fetch + geometry_part(kernel)
        programs.append((f"Geometry.{kernel}", STAGE_COMPUTE, "#version 450\n" + geometry_stream + body))
    # The page table is mutable during the sparse mapping pass only.
    geometry_patch = geometry_part("Fetch", "Directory", "Patch", "Pool")
    geometry_index = geometry_part("Index")
    geometry_cut = geometry_index + geometry_part("Cut", "Links", "State")
    geometry_work = geometry_part("Work", "Stream", "Seeds", "Work")
    for kernel in ("Map", "Pages", "Install", "Demand", "Request", "Compact",
                   "Seal", "CutScan", "Witness", "Count"):
        body = geometry_part(kernel, "Indirect") if kernel == "Count" else geometry_part(kernel)
        common = (geometry_patch if kernel == "Map" else geometry_fetch) + geometry_cut + geometry_work
        programs.append((f"Geometry.{kernel}", STAGE_COMPUTE, "#version 450\n" + common + body))

    # TEX8 consumers share one exact page-table lookup, filter and feedback ABI.
    def texture_part(name: str, *blocks: str) -> str:
        root = "Plugins/Rendering/TextureGpu"
        source = glsl(f"{root}/Private/Shaders/KTexture{name}Glsl.glsl")
        version, _, body = source.partition("\n")
        if version != "#version 450":
            raise RuntimeError(f"Texture{name}: incompatible GLSL version")
        return splice_blocks(body, [
            (blk(f"{root}/GeneratedUboLayout/Texture{block}.generated.h"), None)
            for block in blocks
        ])

    texture_address = texture_part("Address", "Table", "Feedback")
    texture_patch = texture_part("Address", "Patch", "Feedback")
    texture_sample = texture_address + texture_part("Sample")
    texture_batch = texture_sample + texture_part("Batch", "Input")
    texture_prefetch = texture_batch + texture_part("Prefetch", "Prefetch")
    programs.append(("Texture.Prefetch", STAGE_COMPUTE, "#version 450\n" + texture_prefetch))
    texture_work = texture_part("Work", "Work")
    for kernel, common, body in (
        ("Map", texture_patch, texture_part("Map", "Input")),
        ("Probe", texture_batch, texture_part("Probe")),
        ("Count", texture_address, texture_part("Count", "Arguments")),
        ("Compact", texture_address, texture_part("Compact")),
    ):
        programs.append((f"Texture.{kernel}", STAGE_COMPUTE, "#version 450\n" + common + texture_work + body))

    # The shared scene reader occupies only binding 12. Resolve geometry
    # and page identities with the existing GPAG and TEX8 accessors.
    def scene_block(name: str) -> str:
        return blk(f"Plugins/Rendering/GpuScene/GeneratedUboLayout/{name}.generated.h")

    def scene_part(name: str, *blocks: str) -> str:
        root = "Plugins/Rendering/GpuScene"
        source = glsl(f"{root}/Private/Shaders/K{name}Glsl.glsl")
        version, _, body = source.partition("\n")
        if version != "#version 450":
            raise RuntimeError(f"{name}: incompatible GLSL version")
        return splice_blocks(body, [
            (scene_block(block), None)
            for block in blocks
        ])

    scene_read = scene_part("SceneAddress", "SceneTable") + scene_part("SceneRead")
    scene_write = scene_part("SceneAddress", "SceneDestination") + scene_part("SceneScatter", "SceneChanges", "SceneWork")
    programs.append(("GpuScene.Scatter", STAGE_COMPUTE, "#version 450\n" + scene_write))
    scene_inspect = splice_blocks(
        glsl("Plugins/Rendering/GpuScene/Private/Shaders/KSceneInspectGlsl.glsl").partition("\n")[2],
        [(blk("Plugins/Rendering/GeometryGpu/GeneratedUboLayout/GeometryState.generated.h"), None),
         (blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/SceneResults.generated.h"), None),
         (blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/SceneWork.generated.h"), None)],
    )
    for name, textures in (("Inspect", ""), ("InspectTextures", "#define GS_WITH_TEXTURES\n" + texture_sample)):
        programs.append((f"GpuScene.{name}", STAGE_COMPUTE,
                         "#version 450\n" + geometry_fetch + scene_read + textures + scene_inspect))

    # The virtual vertex factory exposes the same GPAG + Scene fetch in
    # position, masked and full attribute paths. The task producer needs
    # installation links at 16/17. Consumers reuse these slots for tasks
    # and products, leaving 18/19 free for TEX8.
    def vertex_part(name: str, *blocks: str) -> str:
        return scene_part(f"Vertex{name}", *(f"Vertex{block}" for block in blocks))

    vertex_layout = vertex_part("Layout")
    vertex_factory = geometry_fetch + scene_read + vertex_part("Factory")
    vertex_attributes = vertex_part("Attributes")
    vertex_work = vertex_layout + vertex_part("Domain", "Work") + vertex_part("Work")
    vertex_emit = geometry_fetch + scene_read + geometry_cut + vertex_part("Enqueue", "Queue")
    vertex_task = vertex_part("Task", "Tasks")
    vertex_consumer = vertex_work + vertex_factory + vertex_task + vertex_part("Consumer", "Results")
    vertex_full = vertex_consumer + vertex_attributes
    for name, body in (
        ("Scan", vertex_work + vertex_emit + vertex_part("Scan")),
        ("Args", vertex_work + vertex_part("Args", "Build", "Args")),
        ("Position", vertex_consumer + vertex_part("Position")),
        ("Full", vertex_full + vertex_part("Full")),
        ("FullTextures", vertex_full + "#define VF_WITH_TEXTURES\n" + texture_sample + vertex_part("Full")),
        # The main-view production path binds only the sealed task queue and
        # the product counter header; it never decodes or prefetches a vertex.
        ("Count", vertex_work + vertex_part("Count", "Build", "Args")),
    ):
        programs.append((f"GpuScene.Vertex{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # GPAG selection for one camera. The view push block extends the vertex
    # work prefix. The queue is rebound when writing indirect commands.
    view_work = vertex_layout + scene_part("VertexDomain", "ViewWork") + vertex_part("Work")
    view_transform = scene_part("ViewTransform")
    view_cull = view_work + vertex_emit + scene_part("ViewQueue", "ViewScratch") + view_transform + scene_part("ViewCulling")
    view_args = view_work + scene_part("ViewQueue", "ViewFeedback") + scene_part("ViewArgs", "VertexBuild", "VertexArgs")
    for name, body in (
        ("Instance", view_cull + scene_part("ViewInstance")),
        ("Tree", view_cull + scene_part("ViewLod") + scene_part("ViewTree")),
        ("Casters", view_cull + scene_part("ViewCasters")),
        ("Part", view_cull + scene_part("ViewPart")),
        ("Args", view_args),
    ):
        programs.append((f"GpuScene.View{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # Both raster backends use the same factory, projection and coverage.
    # Keep workgroup built-ins out of the two graphics stages.
    visibility = scene_part("Visibility")
    visibility_atomic = scene_part("VisibilityAtomic", "DepthVisibility")
    depth_work = visibility + vertex_layout + scene_part("VertexDomain", "DepthWork") + scene_part("DepthExtent")
    depth_order = (visibility + vertex_layout + scene_read + vertex_part("Work")
                   + scene_part("VertexTask", "DepthOrderTasks")
                   + scene_part("DepthTarget", "DepthOrderTarget")
                   + scene_part("DepthOrder", "DepthCommand", "DepthOrder"))
    depth_prepare = scene_part("DepthPrepare", "DepthTasks", "DepthProducts", "DepthIndices",
                               "DepthCommand", "DepthPrepare")
    depth_reduce = scene_part("DepthReduce", "DepthSource", "DepthPyramid", "DepthReduce")
    depth_common = (depth_work + vertex_factory + vertex_task + view_transform
                    + scene_part("DepthTarget", "DepthTarget") + scene_part("DepthLayout") + scene_part("DepthCommon"))
    surface_pair = scene_part("SurfacePair")
    surface_gradient = surface_pair + scene_part("SurfaceGradient")
    depth_cover = surface_gradient + scene_part("DepthCoverage")
    depth_grid = scene_part("DepthGrid")
    depth_route = depth_grid + scene_part("DepthRoute")
    depth_fragment = depth_grid + depth_cover + scene_part("DepthFragment")
    depth_compute = vertex_part("Work") + depth_route
    depth_seal = (depth_work + scene_part("DepthTarget", "DepthSealTarget") + scene_part("DepthLayout")
                  + vertex_part("Work")
                  + scene_part("DepthSeal", "DepthSealArguments"))
    depth_software = depth_compute + "#define DR_SOFTWARE\n" + depth_cover + scene_part("DepthSoftware")
    depth_textured = depth_common + "#define VF_WITH_TEXTURES\n" + texture_sample
    for name, stage, body in (
        ("Prepare", STAGE_COMPUTE, depth_work + depth_prepare),
        ("Order", STAGE_COMPUTE, depth_order),
        ("Classify", STAGE_COMPUTE, depth_common + vertex_part("Work")
         + scene_part("DepthClassify", "DepthHistory", "DepthArguments")),
        ("Reduce", STAGE_COMPUTE, depth_reduce),
        ("Vertex", STAGE_VERTEX, depth_common + depth_route + scene_part("DepthVertex")),
        ("Fragment", STAGE_FRAGMENT, visibility_atomic + depth_common + depth_fragment),
        ("FragmentTextures", STAGE_FRAGMENT, visibility_atomic + depth_textured + depth_fragment),
        ("Bin", STAGE_COMPUTE, depth_common + depth_compute + scene_part("DepthBin")),
        ("Seal", STAGE_COMPUTE, depth_seal),
        ("Software", STAGE_COMPUTE, visibility_atomic + depth_common + depth_software),
        ("SoftwareTextures", STAGE_COMPUTE, visibility_atomic + depth_textured + depth_software),
    ):
        programs.append((f"GpuScene.Depth.{name}", stage, "#version 450\n" + body))

    # The winner and its source task are bound in both stages. Geometry
    # and texture descriptors never coexist in one surface dispatch.
    receiver = scene_part("DepthReceiver")
    surface_source = (vertex_task + scene_part("SurfaceCommon", "SurfaceSource")
                      + scene_part("VisibilityRead"))
    surface_sample = scene_part("SurfaceSample")
    surface_flags = scene_part("SurfaceFlags")
    surface_production = scene_part("SurfaceProduction")
    surface_resolve = (depth_work + vertex_factory + vertex_attributes + surface_source + view_transform
                       + scene_part("DepthCommon") + surface_gradient + receiver + surface_sample + surface_flags
                       + scene_part("SurfaceResolve", "SurfaceScratch"))
    surface_consumer = depth_work + scene_read + surface_source + surface_flags
    surface_samples = scene_part("SurfaceConsume", "SurfaceRead", "SurfaceReport", "SurfacePixels")

    # Production: one full-screen compact writes only covered pixel indices
    # into the compact record buffer and emits its own indirect arguments.
    surface_compact = (depth_work + surface_source + surface_production
                       + scene_part("SurfaceCompact", "SurfaceArgs", "Surface2Report",
                                    "Surface2Pixels", "SurfaceRecordCompact"))
    # Geometry decodes the compact list once and writes the compact records.
    surface_geometry = (depth_work + vertex_factory + vertex_attributes + surface_source + view_transform
                        + scene_part("DepthCommon") + surface_gradient + surface_sample + surface_flags
                        + surface_production
                        + scene_part("SurfaceGeometry", "SurfaceRecord"))
    # Texture consumption reads only the compact records; empty roles never
    # enter the loop. The no-texture variant keeps the same role-mask ABI.
    texture_address_plain = glsl(
        "Plugins/Rendering/TextureGpu/Private/Shaders/KTextureAddressGlsl.glsl"
    ).partition("\n")[2]
    texture_address_plain = texture_address_plain.replace(MARKER + "\n", "").replace(MARKER, "")
    texture_sample_plain = glsl(
        "Plugins/Rendering/TextureGpu/Private/Shaders/KTextureSampleGlsl.glsl"
    ).partition("\n")[2].replace(MARKER + "\n", "").replace(MARKER, "")
    surface_shade = (depth_work + scene_read
                     + scene_part("SurfaceShadeBlocks", "Surface2Report", "Surface2Pixels",
                                  "SurfaceRecordCompact", "SurfaceSourceAlt")
                     + surface_production + scene_part("SurfaceShadeMain"))
    surface_shade_textures = (depth_work + scene_read
                              + scene_part("SurfaceShadeTexturesBlocks", "Surface2Report", "Surface2Pixels",
                                           "SurfaceTextureTable", "SurfaceTextureFeedback",
                                           "SurfaceSource", "SurfaceRecord")
                              + surface_production + texture_address_plain + texture_sample_plain
                              + "#define VF_WITH_TEXTURES\n" + scene_part("SurfaceShadeMain"))
    for name, body in (
        ("Resolve", surface_resolve),
        ("ResolveShadow", "#define SR_SHADOW\n" + scene_block("SurfaceDifferentials") + "\n" + surface_resolve),
        ("Consume", surface_consumer + surface_samples),
        ("ConsumeTextures", surface_consumer + "#define VF_WITH_TEXTURES\n" + texture_sample + surface_samples),
        ("Compact", surface_compact),
        ("CompactShadow", "#define SR_SHADOW\n" + scene_block("SurfaceShadowCompact") + "\n" + surface_compact),
        ("Geometry", surface_geometry),
        ("GeometryShadow", "#define SR_SHADOW\n" + scene_block("SurfaceShadowGeometry") + "\n" + surface_geometry),
        ("Shade", surface_shade),
        ("ShadeTextures", surface_shade_textures),
    ):
        programs.append((f"GpuScene.Surface.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # One light publication, then one view list, tile assignment and
    # independent receiver pass per finished depth target.
    light_scatter = scene_part("LightScatter", "SceneDestination", "SceneChanges", "SceneWork")
    programs.append(("GpuScene.LightScatter", STAGE_COMPUTE, "#version 450\n" + light_scatter))
    light_common = visibility + scene_part("LightCommon", "DepthSource", "LightTable", "LightGrid", "LightWork")
    light_common += scene_part("LightWrite")
    light_read = light_common + receiver + scene_part("LightRead") + scene_part("LightReceiver")
    for name, body in (
        ("View", light_common + scene_part("LightView")),
        ("Tiles", light_read + scene_part("LightTiles")),
        ("Consume", light_read + vertex_layout + vertex_task + scene_part("VisibilityRead")
         + scene_part("LightConsume", "LightPixels")),
    ):
        programs.append((f"GpuScene.Light.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # A downstream grid reader binds the actual resolved triangle position.
    # It reports its own errors and only reads the upstream publications.
    direct_input = scene_part("LightCommon", "DirectSurface", "LightTable", "DirectGrid", "LightWork")
    direct_common = (direct_input + scene_part("DirectInput", "DirectSurfaceReport", "DirectReport", "DirectTerms")
                     + scene_part("LightRead") + surface_pair + scene_part("DirectLight"))
    direct_loop = scene_part("DirectEvaluate")
    direct_evaluate = direct_common + direct_loop
    direct_consume = scene_part("DirectConsume", "DirectRead", "DirectPixels", "DirectResult", "LightWork")
    for name, body in (("Evaluate", direct_evaluate), ("Consume", direct_consume)):
        programs.append((f"GpuScene.Direct.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # Shadow bitsets are indexed by light slot across both direct loops.
    # Trace reads the complete resident view cut, independent of raster tasks.
    shadow_direct = "#define SH_VISIBILITY\n" + direct_common
    shadow_light = scene_part("ShadowLight") + direct_loop
    shadow_prepare = ("#define SH_PREPARE\n" + shadow_direct + scene_block("ShadowDifferentials") + "\n"
                      + scene_part("ShadowLayout", "ShadowOutput") + shadow_light)
    shadow_apply = shadow_direct + scene_part("ShadowLayout", "ShadowRead") + shadow_light
    shadow_trace = ("#define SH_TRACING\n#define vfWork lgWork\n"
                    + vertex_layout + scene_part("VertexDomain", "LightWork") + vertex_part("Work")
                    + vertex_factory + geometry_index + view_transform + scene_part("ViewQueue", "ShadowQueue")
                    + scene_part("ShadowLayout", "ShadowTarget") + surface_pair + scene_part("ShadowRay"))
    shadow_intersect = scene_part("ShadowCoverage") + scene_part("ShadowTrace")
    for name, body in (
        ("Prepare", shadow_prepare),
        ("Trace", shadow_trace + shadow_intersect),
        ("TraceTextures", shadow_trace + "#define VF_WITH_TEXTURES\n" + texture_sample + shadow_intersect),
        ("Apply", shadow_apply),
    ):
        programs.append((f"GpuScene.Shadow.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # Reuse the exact camera push layout, receiver records and shadow
    # bitset layout. Only the caster stages need the GPAG factory.
    vsm_work = ("#define vfWork lgWork\n" + scene_part("VertexDomain", "LightWork")
                + vertex_part("Work"))
    vsm_meta = vsm_work + scene_part("VsmCommon", "VsmMeta")
    vsm_page = (vsm_work + scene_part("VsmCommon", "VsmMeta") + scene_block("VsmPageMeta")
                + "\n" + scene_part("VsmPageMeta"))
    vsm_receiver = ("#define VSM_RECEIVER\n" + vsm_work + scene_part("ShadowLayout", "VsmShadow")
                    + scene_part("VsmCommon", "VsmMeta"))
    vsm_projection = vsm_receiver + scene_block("VsmDepth") + "\n"
    vsm_caster = (vertex_layout + vsm_work + vertex_factory + geometry_index
                  + view_transform + scene_part("VsmCommon", "VsmTarget"))
    vsm_cull = ("#define SH_TRACING\n#define VSM_CULL\n" + vsm_caster
                + scene_part("ViewQueue", "ShadowQueue") + scene_part("VsmCull"))
    vsm_raster = ("#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n"
                  + vsm_caster + depth_grid + scene_block("VsmPool") + "\n")
    for name, body in (
        ("Setup", vsm_projection + scene_block("VsmCache") + "\n"
         + scene_part("VsmPageMeta") + scene_part("VsmSetup")),
        ("Mark", vsm_receiver + scene_part("VsmMark")),
        ("PageUpdate", vsm_page + scene_part("VsmPageUpdate")),
        ("Count", vsm_page + scene_part("VsmCount")),
        ("PageList", vsm_page + scene_part("VsmPageList")),
        ("Allocate", vsm_page + scene_part("VsmAllocate")),
        ("Propagate", vsm_meta + scene_part("VsmPropagate")),
        ("Clear", vsm_meta + scene_block("VsmPageMeta") + "\n" + scene_part("VsmPageMeta")
         + scene_block("VsmClear") + "\n" + scene_part("VsmClear")),
        ("Cull", vsm_cull),
        ("Seal", vsm_meta + scene_block("VsmArgs") + "\n" + scene_part("VsmSeal")),
        ("Raster", vsm_raster + scene_part("VsmRaster")),
        ("RasterTextures", vsm_raster + "#define VF_WITH_TEXTURES\n" + texture_sample + scene_part("VsmRaster")),
        ("Project", vsm_projection + scene_part("VsmProject")),
    ):
        programs.append((f"GpuScene.Vsm.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # Per-bounds invalidation: binding 12 uploaded records, 13 GPAG
    # directory, 14 GPAG table, 15 persistent page metadata and 16 the
    # transient write meta. One workgroup per old/new caster record.
    vsm_invalidate = (
        scene_block("VsmInvalidations") + "\n"
        + blk("Plugins/Rendering/GeometryGpu/GeneratedUboLayout/GeometryDirectory.generated.h") + "\n"
        + blk("Plugins/Rendering/GeometryGpu/GeneratedUboLayout/GeometryTable.generated.h") + "\n"
        + scene_block("VsmCache") + "\n"
        + vsm_work
        + scene_part("VsmCommon", "VsmInvalidateMeta") + "\n"
        + scene_part("VsmPageMeta")
        + scene_part("VsmInvalidate")
    )
    programs.append(("GpuScene.Vsm.Invalidate", STAGE_COMPUTE, "#version 450\n" + vsm_invalidate))

    # Static/dynamic merge: binding 12 meta, 13 page metadata, 14 the two-slice
    # depth pool.
    vsm_merge = (
        vsm_work + scene_part("VsmCommon", "VsmMeta")
        + scene_block("VsmPageMeta") + "\n" + scene_part("VsmPageMeta")
        + scene_block("VsmDepth") + "\n" + scene_part("VsmMerge")
    )
    programs.append(("GpuScene.Vsm.Merge", STAGE_COMPUTE, "#version 450\n" + vsm_merge))

    # Local Point/Spot VSM. The face/page buffers are independent of the
    # directional clipmap. Common helpers are shared by the receiver and
    # caster programs; the target aliases keep the same vlMeta/vlDepth names
    # at binding 16/17 that the caster passes use.
    vsl_meta = vsm_work + scene_part("VsmLocalCommon", "VsmLocalMeta")
    vsl_receiver = ("#define VSL_RECEIVER\n" + vsm_work
                    + scene_part("ShadowLayout", "VsmLocalShadow")
                    + scene_part("VsmLocalCommon", "VsmLocalMeta"))
    vsl_local_caster = (vertex_layout + vsm_work + vertex_factory + geometry_index
                        + view_transform)
    vsl_setup = (vsl_receiver + scene_block("VsmLocalLights") + "\n"
                 + scene_block("VsmLocalCache") + "\n" + scene_part("VsmLocalSetup"))
    vsl_mark = vsl_receiver + scene_part("VsmLocalMark")
    vsl_project = vsl_receiver + scene_block("VsmLocalDepth") + "\n" + scene_part("VsmLocalProject")
    vsl_allocate = vsl_meta + scene_block("VsmLocalPageMeta") + "\n" + scene_part("VsmLocalAllocate")
    vsl_propagate = vsl_meta + scene_part("VsmLocalPropagate")
    vsl_clear = (vsl_meta + scene_block("VsmLocalPageMeta") + "\n"
                 + scene_block("VsmLocalDepth") + "\n" + scene_part("VsmLocalClear"))
    vsl_cull = (vsl_local_caster + scene_part("VsmLocalCommon", "VsmLocalCullTarget")
                + scene_part("VsmLocalCull"))
    vsl_seal = vsl_meta + scene_block("VsmLocalArgs") + "\n" + scene_part("VsmLocalSeal")
    vsl_raster = ("#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n"
                  + vsl_local_caster + depth_grid + scene_block("VsmLocalPool") + "\n"
                  + scene_part("VsmLocalCommon", "VsmLocalTarget"))
    vsl_merge = (vsl_meta + scene_block("VsmLocalPageMeta") + "\n"
                 + scene_block("VsmLocalDepth") + "\n" + scene_part("VsmLocalMerge"))
    for name, body in (
        ("Setup", vsl_setup),
        ("Mark", vsl_mark),
        ("Allocate", vsl_allocate),
        ("Propagate", vsl_propagate),
        ("Clear", vsl_clear),
        ("Cull", vsl_cull),
        ("Seal", vsl_seal),
        ("Raster", vsl_raster + scene_part("VsmLocalRaster")),
        ("RasterTextures", vsl_raster + "#define VF_WITH_TEXTURES\n" + texture_sample
         + scene_part("VsmLocalRaster")),
        ("Merge", vsl_merge),
        ("Project", vsl_project),
    ):
        programs.append((f"GpuScene.VsmLocal.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # Indirect and shadowed direct irradiance share the same resolved surface.
    for name, report, buffers in (
        ("Evaluate", "IndirectReport", ("IndirectSurface", "IndirectSurfaceReport", "IndirectIrradiance")),
        ("Compose", "IndirectResult", ("IndirectRead", "IndirectShadow", "IndirectShadowReport", "IndirectPixels")),
    ):
        body = scene_part("IndirectCommon", "IndirectWork", report) + scene_part(f"Indirect{name}", *buffers)
        programs.append((f"GpuScene.Indirect.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # Depth/HDR frame export for temporal consumers. The two read-only
    # publications are graph-local; the push block carries the extent and
    # the exposure scale. The storage images are supplied by the caller.
    frame_export = scene_part("FrameExport", "FrameExportDepth", "FrameExportPixels", "FrameExportWork")
    programs.append(("GpuScene.Frame.Export", STAGE_COMPUTE, "#version 450\n" + frame_export))
    # HDR export with the Wave 2A SSR/SSGI composite folded into the same pass:
    # the static Frame.Export program above stays byte-identical, and the
    # pipeline selects this variant only when both the PBR material GBuffer and
    # an SSR/SSGI signal are present.
    frame_export_reflection = (
        scene_part("MaterialGBuffer")
        + scene_part(
            "FrameExportReflection",
            "FrameExportDepth",
            "FrameExportPixels",
            "FrameExportReflectionSsr",
            "FrameExportReflectionSsgi",
            "FrameExportReflectionMaterial",
            "FrameExportReflectionWork",
        )
    )
    programs.append(("GpuScene.Frame.ExportReflection", STAGE_COMPUTE,
                     "#version 450\n" + frame_export_reflection))

    # Per-pixel screen velocity for temporal AA/TSR. The scene table (slot 0 of
    # the storage-buffer group), the vertex task queue (slot 1) and the
    # visibility depth publication (slot 2) are the same read-only records the
    # downstream resolve/reconstruct stages consume; the uniform block at
    # binding 0 carries the two unjittered view-projection matrices and the
    # snapshot/jitter row. `VisibilityRead` resolves the winning task, so the
    # depth block must be spliced before it (the block defines `drSource`).
    motion_vector = (
        scene_part("SceneAddress", "MotionVectorScene")
        + scene_part("SceneRead")
        + scene_part("VertexLayout")
        + scene_part("VertexTask", "MotionVectorTasks")
        + scene_part("Visibility")
        + scene_block("MotionVectorDepth") + "\n"
        + scene_part("VisibilityRead")
        + scene_part("MotionVector", "MotionVectorParams")
    )
    programs.append(("GpuScene.MotionVector.Export", STAGE_COMPUTE, "#version 450\n" + motion_vector))

    # GTAO and screen-space contact shadows share the reverse-Z camera and
    # report publication. Each pass adds only its own depth, surface and output
    # bindings. The bent normal and AO are finally consumed by the two
    # occlusion-aware indirect variants below.
    occlusion_common = scene_part("ScreenSpaceOcclusionCommon", "GtaoWork", "OcclusionReport",
                                  "OcclusionDepth")
    gtao_integrate = occlusion_common + scene_part("GtaoIntegrate", "OcclusionPyramid",
                                                   "OcclusionSurface", "OcclusionAoOut")
    programs.append(("GpuScene.Occlusion.GtaoIntegrate", STAGE_COMPUTE,
                     "#version 450\n" + gtao_integrate))
    gtao_denoise = occlusion_common + scene_part("GtaoDenoise", "OcclusionDenoiseSurface",
                                                 "OcclusionDenoiseIn", "OcclusionAoOut")
    programs.append(("GpuScene.Occlusion.GtaoDenoise", STAGE_COMPUTE,
                     "#version 450\n" + gtao_denoise))
    contact_common = scene_part("ScreenSpaceOcclusionCommon", "ContactShadowWork",
                                "OcclusionReport", "OcclusionDepth")
    contact_shadow = contact_common + scene_part("ContactShadow", "LightTable", "OcclusionSurface",
                                                 "OcclusionContactOut", "OcclusionLightGrid")
    programs.append(("GpuScene.Occlusion.ContactShadow", STAGE_COMPUTE,
                     "#version 450\n" + contact_shadow))

    # Occlusion-aware indirect illumination keeps the original source and only
    # enables the extra normal/AO and contact hooks. Omitting the defines
    # compiles the original programs byte-for-byte.
    evaluate_occlusion = ("#define IL_WITH_AO\n"
                          + scene_part("IndirectCommon", "IndirectOcclusionWork", "IndirectReport")
                          + scene_block("IndirectAo") + "\n"
                          + scene_part("IndirectEvaluate", "IndirectSurface", "IndirectSurfaceReport",
                                       "IndirectIrradiance"))
    programs.append(("GpuScene.Indirect.EvaluateOcclusion", STAGE_COMPUTE,
                     "#version 450\n" + evaluate_occlusion))
    compose_occlusion = ("#define IL_WITH_CONTACT\n"
                         + scene_part("IndirectCommon", "IndirectOcclusionWork", "IndirectResult")
                         + scene_block("IndirectShadowTerms") + "\n"
                         + scene_block("IndirectContact") + "\n"
                         + scene_part("IndirectCompose", "IndirectRead", "IndirectShadow",
                                      "IndirectShadowReport", "IndirectPixels"))
    programs.append(("GpuScene.Indirect.ComposeOcclusion", STAGE_COMPUTE,
                     "#version 450\n" + compose_occlusion))

    # PBR material GBuffer (Wave 2M). The material programs reuse the depth
    # camera push layout; the three depth-only history words become the two
    # runtime shading descriptors and one reserved word, so every shared
    # vertex/scene/surface-gradient helper stays byte-identical.
    material_work = (visibility + vertex_layout + scene_part("VertexDomain", "MaterialGBufferWork")
                     + scene_part("DepthExtent"))
    material_resolve = (material_work + vertex_factory + vertex_attributes + surface_source
                        + view_transform + scene_part("DepthCommon") + surface_gradient
                        + surface_sample + surface_flags
                        + scene_part("SurfaceMaterialResolve", "MaterialGBufferPixels",
                                     "MaterialGBufferTemp"))
    material_shade = (material_work + scene_read
                      + scene_part("SurfaceMaterialShadeBlocks", "MaterialGBufferTempRead",
                                   "MaterialGBufferReport", "MaterialGBufferOutput", "SurfaceSourceAlt")
                      + surface_production + scene_part("MaterialGBuffer") + scene_part("PbrBrdf")
                      + scene_part("SurfaceMaterialShadeMain"))
    material_shade_textures = (material_work + scene_read
                               + scene_part("SurfaceMaterialShadeTexturesBlocks", "MaterialGBufferTempRead",
                                            "MaterialGBufferReport", "MaterialGBufferOutput", "SurfaceSourceAlt",
                                            "MaterialGBufferTextureTable", "MaterialGBufferTextureFeedback")
                               + surface_production + scene_part("MaterialGBuffer") + scene_part("PbrBrdf")
                               + texture_address_plain + texture_sample_plain + "#define VF_WITH_TEXTURES\n"
                               + scene_part("SurfaceMaterialShadeMain"))
    for name, body in (("Resolve", material_resolve), ("Shade", material_shade),
                       ("ShadeTextures", material_shade_textures)):
        programs.append((f"GpuScene.Material.{name}", STAGE_COMPUTE, "#version 450\n" + body))

    # Material-aware direct lighting (Wave 2M). Every new program is assembled
    # independently; the legacy programs above keep their exact source text.
    # KDirectInputGlsl has three splice slots (surface report, report and the
    # third binding-17 buffer). The material prepare replaces that third slot
    # with the compact Material GBuffer so it stays at 8 SSBOs and writes no
    # DirectTerms; Direct.EvaluateMaterial owns the unoccluded terms/report.
    def direct_material_input(block: str) -> str:
        source = glsl("Plugins/Rendering/GpuScene/Private/Shaders/KDirectInputGlsl.glsl")
        version, _, body = source.partition("\n")
        if version != "#version 450":
            raise RuntimeError("DirectInputMaterial: incompatible GLSL version")
        spliced = splice_blocks(body, [
            (scene_block("DirectSurfaceReport"), None),
            (scene_block("DirectReport"), None),
            (scene_block(block), None),
        ])
        return (scene_part("LightCommon", "DirectSurface", "LightTable", "DirectGrid", "LightWork")
                + spliced + scene_part("MaterialGBuffer") + scene_part("PbrBrdf")
                + scene_part("LightRead") + surface_pair + scene_part("DirectLight"))

    def direct_material_prefix(block: str) -> str:
        return (scene_part("LightCommon", "DirectSurface", "LightTable", "DirectGrid", "LightWork")
                + scene_block(block) + "\n"
                + scene_part("MaterialGBuffer") + scene_part("PbrBrdf")
                + scene_part("DirectInput", "DirectSurfaceReport", "DirectReport", "DirectTerms")
                + scene_part("LightRead") + surface_pair + scene_part("DirectLight"))

    direct_evaluate_material = (
        "#define DL_WITH_MATERIAL\n" + direct_material_prefix("MaterialGBufferDirect") + direct_loop)
    direct_prepare_material = (
        "#define DL_WITH_MATERIAL\n#define SH_PREPARE\n#define SH_VISIBILITY\n"
        + direct_material_input("MaterialGBufferPrepare")
        + scene_block("ShadowDifferentials") + "\n"
        + scene_part("ShadowLayout", "ShadowOutput") + shadow_light)
    direct_apply_material = (
        "#define DL_WITH_MATERIAL\n#define SH_VISIBILITY\n"
        + direct_material_prefix("MaterialGBufferShadow")
        + scene_part("ShadowLayout", "ShadowRead") + shadow_light)
    for name, body in (
        ("GpuScene.Direct.EvaluateMaterial", direct_evaluate_material),
        ("GpuScene.Shadow.PrepareMaterial", direct_prepare_material),
        ("GpuScene.Shadow.ApplyMaterial", direct_apply_material),
    ):
        programs.append((name, STAGE_COMPUTE, "#version 450\n" + body))

    # Material-aware indirect lighting. EvaluateMaterial reads the compact
    # GBuffer and returns the PBR diffuse/multi-bounce plus hemisphere
    # environment specular; ComposeMaterial adds the material emissive after
    # direct + indirect light. The AO and contact variants only add their
    # existing extra bindings, keeping every program at or below 8 SSBOs.
    indirect_evaluate_material = (
        "#define IL_WITH_MATERIAL\n"
        + scene_part("IndirectCommon", "IndirectWork", "IndirectReport")
        + scene_block("MaterialGBufferIndirect") + "\n"
        + scene_part("MaterialGBuffer") + scene_part("PbrBrdf")
        + scene_part("IndirectEvaluate", "IndirectSurface", "IndirectSurfaceReport", "IndirectIrradiance"))
    indirect_evaluate_material_ao = (
        "#define IL_WITH_MATERIAL\n#define IL_WITH_AO\n"
        + scene_part("IndirectCommon", "IndirectOcclusionWork", "IndirectReport")
        + scene_block("IndirectAo") + "\n"
        + scene_block("MaterialGBufferIndirectAo") + "\n"
        + scene_part("MaterialGBuffer") + scene_part("PbrBrdf")
        + scene_part("IndirectEvaluate", "IndirectSurface", "IndirectSurfaceReport", "IndirectIrradiance"))
    indirect_compose_material = (
        "#define IL_WITH_MATERIAL\n"
        + scene_part("IndirectCommon", "IndirectWork", "IndirectResult")
        + scene_block("MaterialGBufferCompose") + "\n"
        + scene_part("MaterialGBuffer")
        + scene_part("IndirectCompose", "IndirectRead", "IndirectShadow",
                     "IndirectShadowReport", "IndirectPixels"))
    indirect_compose_material_contact = (
        "#define IL_WITH_MATERIAL\n#define IL_WITH_CONTACT\n"
        + scene_part("IndirectCommon", "IndirectOcclusionWork", "IndirectResult")
        + scene_block("IndirectShadowTerms") + "\n"
        + scene_block("IndirectContact") + "\n"
        + scene_block("MaterialGBufferComposeOcclusion") + "\n"
        + scene_part("MaterialGBuffer")
        + scene_part("IndirectCompose", "IndirectRead", "IndirectShadow",
                     "IndirectShadowReport", "IndirectPixels"))
    for name, body in (
        ("GpuScene.Indirect.EvaluateMaterial", indirect_evaluate_material),
        ("GpuScene.Indirect.EvaluateMaterialOcclusion", indirect_evaluate_material_ao),
        ("GpuScene.Indirect.ComposeMaterial", indirect_compose_material),
        ("GpuScene.Indirect.ComposeMaterialOcclusion", indirect_compose_material_contact),
    ):
        programs.append((name, STAGE_COMPUTE, "#version 450\n" + body))
    # Screen-space reflections: reset, SSR/SSGI traces and the shared temporal
    # filter. The common part declares the read-only depth, HZB, surface,
    # radiance and material blocks at slots 12..16; each trace adds its own
    # parameter uniform block and outputs. SSR samples the cubemap and BRDF LUT
    # at bindings 4 and 5.
    reflection_common = scene_part("ScreenSpaceReflectionsCommon", "ReflectionDepth",
                                   "ReflectionPyramid", "ReflectionSurface", "ReflectionRadiance",
                                   "ReflectionMaterial")
    reflection_ssr_trace = (reflection_common + scene_part("MaterialGBuffer")
                            + scene_part("SsrTrace", "SsrWork", "SsrSkySh",
                                         "SsrOutput", "SsrReport"))
    programs.append(("GpuScene.Ssr.Trace", STAGE_COMPUTE,
                     "#version 450\n" + reflection_ssr_trace))
    reflection_ssgi_trace = reflection_common + scene_part("SsgiTrace", "SsgiWork", "SsgiOutput",
                                                           "SsgiReport")
    programs.append(("GpuScene.Ssgi.Trace", STAGE_COMPUTE,
                     "#version 450\n" + reflection_ssgi_trace))
    reflection_temporal = scene_part("SsrTemporal", "SsrTemporalWork", "SsrTemporalCurrent",
                                     "SsrTemporalHistory", "SsrTemporalDepth",
                                     "SsrTemporalSurface", "SsrTemporalPrevDepth",
                                     "SsrTemporalHistoryOut", "SsrTemporalOutput",
                                     "SsrTemporalPrevDepthOut")
    programs.append(("GpuScene.Ssr.Temporal", STAGE_COMPUTE,
                     "#version 450\n" + reflection_temporal))
    reflection_reset = scene_part("SsrReset", "SsrResetReport")
    programs.append(("GpuScene.Ssr.Reset", STAGE_COMPUTE,
                     "#version 450\n" + reflection_reset))
    # ── 3b. GPU skinning + foliage wind WPO deformation ──
    # The compute kernel binds source 12, instances 13, bones 14 and the
    # unified output store 15. Every later consumer reads that store at
    # binding 18 through the shared VertexDeformRead accessor.
    vertex_deform_read = scene_part("VertexDeformRead", "VertexDeformRead18")
    vertex_deform_common = scene_part("VertexDeformCommon")
    vertex_deform_skinwpo = (
        vertex_deform_common
        + scene_part("VertexDeformCompute", "VertexDeformSource", "VertexDeformInstances",
                     "VertexDeformBones", "VertexDeformOutput", "VertexDeformWork")
    )
    programs.append(("GpuScene.VertexDeform.SkinWpo", STAGE_COMPUTE,
                     "#version 450\n" + vertex_deform_skinwpo))

    # Deformed visibility: the vertex and software programs read current local
    # positions from the deformation store. The fragment program is unchanged
    # and only the non-textured graphics pipeline is paired with it.
    depth_common_deformed = (depth_work + vertex_factory + vertex_task + view_transform
                              + scene_part("DepthTarget", "DepthTarget") + scene_part("DepthLayout")
                              + vertex_deform_read + scene_part("DepthCommon"))
    depth_vertex_deformed = ("#define VD_DEFORM\n" + depth_common_deformed + depth_route
                             + scene_part("DepthVertex"))
    programs.append(("GpuScene.Depth.VertexDeformed", STAGE_VERTEX,
                     "#version 450\n" + depth_vertex_deformed))
    depth_software_deformed = ("#define VD_DEFORM\n" + visibility_atomic + depth_common_deformed
                               + depth_compute + "#define DR_SOFTWARE\n" + depth_cover
                               + scene_part("DepthSoftware"))
    programs.append(("GpuScene.Depth.SoftwareDeformed", STAGE_COMPUTE,
                     "#version 450\n" + depth_software_deformed))

    # Deformed motion vectors: scene 12, tasks 13, depth 14, GPAG directory 15,
    # table 16, pool 17 and the deformation store 18.
    geometry_fetch_deformed = splice_blocks(
        glsl("Plugins/Rendering/GeometryGpu/Private/Shaders/KGeometryFetchGlsl.glsl").partition("\n")[2],
        [(blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/VertexDeformGeoDirectory.generated.h"), None),
         (blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/VertexDeformGeoTable.generated.h"), None),
         (blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/VertexDeformGeoPool.generated.h"), None)],
    )
    motion_vector_deformed = (
        "#define VD_DEFORM\n"
        + scene_part("SceneAddress", "MotionVectorScene")
        + scene_part("SceneRead")
        + geometry_fetch_deformed
        + scene_part("VertexLayout")
        + scene_part("VertexTask", "MotionVectorTasks")
        + scene_part("Visibility")
        + scene_block("MotionVectorDepth") + "\n"
        + scene_part("VisibilityRead")
        + vertex_deform_read
        + scene_part("MotionVectorDeformed", "MotionVectorDeformedParams")
    )
    programs.append(("GpuScene.MotionVector.ExportDeformed", STAGE_COMPUTE,
                     "#version 450\n" + motion_vector_deformed))

    # Deformed VSM caster cull/raster bind the deformation store at 18. The
    # cull expands root and cluster bounds by the per-instance margin.
    vsm_cull_deformed = ("#define VD_DEFORM\n#define SH_TRACING\n#define VSM_CULL\n" + vsm_caster
                         + scene_part("ViewQueue", "ShadowQueue") + vertex_deform_read
                         + scene_part("VsmCull"))
    programs.append(("GpuScene.Vsm.CullDeformed", STAGE_COMPUTE,
                     "#version 450\n" + vsm_cull_deformed))
    vsm_raster_deformed = ("#define VD_DEFORM\n"
                           + "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n"
                           + vsm_caster + depth_grid + scene_block("VsmPool") + "\n"
                           + vertex_deform_read + scene_part("VsmRaster"))
    programs.append(("GpuScene.Vsm.RasterDeformed", STAGE_COMPUTE,
                     "#version 450\n" + vsm_raster_deformed))

    # ── 4. Atmosphere (11 programs) ──
    at_frame = blk("Plugins/WorldFX/Atmosphere/GeneratedUboLayout/AtmosphereFrame.generated.h")
    at_lut = blk("Plugins/WorldFX/Atmosphere/GeneratedUboLayout/AtmosphereLut.generated.h")
    at_vol = blk("Plugins/WorldFX/Atmosphere/GeneratedUboLayout/AtmosphereVolume.generated.h")
    at_lut_glsl = glsl("Plugins/WorldFX/Atmosphere/Public/Atmosphere/Shaders/KAtmosphereLutGlsl.glsl")
    at_local_glsl = glsl("Plugins/WorldFX/Atmosphere/Public/Atmosphere/Shaders/KAtmosphereLocalLightGlsl.glsl")
    at_frame_glsl = splice_blocks(
        glsl("Plugins/WorldFX/Atmosphere/Public/Atmosphere/Shaders/KAtmosphereGlsl.glsl"),
        [(at_frame, "0")],
    )

    # The CONSUMER prefix, in the byte order `BuildAtmosphereGlsl` / `AtmosphereDetail::
    # KAtmosphereConsumerPrefixParts` assembles it:
    #   [Preamble "#version 450\n"] [KAtmosphereLutGlsl] [frame head] [FRAME BLOCK] [frame tail]
    #                                                                         [KAtmosphereLocalLightGlsl]
    # `KAtmosphereGlsl` is a SNIPPET of the physics: `AtmosphereApplyHeightFog` calls
    # `AtmosphereHeightFogTransmittance`, `AtmosphereSampleFroxelIntegrated` calls
    # `AtmosphereFroxelDepthCoordinate`, and the Froxel bodies call `AtmosphereHenyeyGreenstein` /
    # `AtmosphereFroxelSliceDistance` -- all of them declared in `KAtmosphereLutGlsl`. A stage that
    # prepends only the frame snippet therefore compiles to `no matching overloaded function found` at the
    # FIRST call site, not to a subtly different shader.
    at_consumer_prefix = at_lut_glsl + at_frame_glsl + at_local_glsl

    def at_lut_prog(pid: str, body_rel: str):
        body = splice_blocks(glsl(body_rel), [(at_lut, "0")])
        programs.append((pid, STAGE_COMPUTE, "#version 450\n" + at_lut_glsl + body))

    at_lut_prog("Atmosphere.Transmittance", "Plugins/WorldFX/Atmosphere/Private/Shaders/KTransmittanceBody.glsl")
    at_lut_prog("Atmosphere.MultiScattering", "Plugins/WorldFX/Atmosphere/Private/Shaders/KMultiScatteringBody.glsl")
    at_lut_prog("Atmosphere.SkyView", "Plugins/WorldFX/Atmosphere/Private/Shaders/KSkyViewBody.glsl")

    # The Camera Aerial Perspective volume declares the frame block (consumer prefix, slot 0) AND the
    # LUT block (its own body marker, slot 1), exactly like the Froxel volume kernels declare the frame
    # block plus `AtmosphereVolumeBlock`.
    at_ap_body = splice_blocks(
        glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KAerialPerspectiveBody.glsl"),
        [(at_lut, "1")],
    )
    programs.append((
        "Atmosphere.AerialPerspective",
        STAGE_COMPUTE,
        "#version 450\n" + at_consumer_prefix + at_ap_body,
    ))

    def at_vol_prog(pid: str, body_rel: str):
        body = splice_blocks(glsl(body_rel), [(at_vol, "1")])
        programs.append((pid, STAGE_COMPUTE, "#version 450\n" + at_consumer_prefix + body))

    at_vol_prog("Atmosphere.FroxelScatter", "Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelScatterBody.glsl")
    at_vol_prog("Atmosphere.FroxelTemporal", "Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelTemporalBody.glsl")
    at_vol_prog("Atmosphere.FroxelSpatial", "Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelSpatialBody.glsl")
    programs.append((
        "Atmosphere.FroxelIntegrate",
        STAGE_COMPUTE,
        "#version 450\n" + at_consumer_prefix + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelIntegrateBody.glsl"),
    ))
    programs.append((
        "Atmosphere.SkyPass.Vertex",
        STAGE_VERTEX,
        "#version 450\n" + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KSkyPassVertexBody.glsl"),
    ))
    programs.append((
        "Atmosphere.SkyPass.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + at_consumer_prefix + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KSkyPassFragmentBody.glsl"),
    ))
    programs.append((
        "Atmosphere.ApplyFog.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + at_consumer_prefix + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KApplyFogFragmentBody.glsl"),
    ))

    # The Wave 2A real-time sky IBL: capture -> cube-mip downsample -> GGX prefilter -> diffuse SH.
    # Every body declares the SAME generated `AtmosphereIblBuffer` SSBO (`buffer`, std430, binding 12)
    # at its `//@MAHO_UBO_BLOCK@` marker; the physics snippet is `KAtmosphereLutGlsl` (the SkyView UV
    # mapping the capture calls), NOT the consumer prefix (these kernels do not declare the frozen
    # frame block).
    at_ibl = blk("Plugins/WorldFX/Atmosphere/GeneratedUboLayout/AtmosphereIbl.generated.h")

    def at_ibl_prog(pid: str, body_rel: str):
        body = splice_blocks(glsl(body_rel), [(at_ibl, None)])
        programs.append((pid, STAGE_COMPUTE, "#version 450\n" + at_lut_glsl + body))

    at_ibl_prog("Atmosphere.Ibl.SkyCapture",
                "Plugins/WorldFX/Atmosphere/Private/Shaders/KAtmosphereIblCaptureBody.glsl")
    at_ibl_prog("Atmosphere.Ibl.DownsampleCube",
                "Plugins/WorldFX/Atmosphere/Private/Shaders/KAtmosphereIblDownsampleBody.glsl")
    at_ibl_prog("Atmosphere.Ibl.PrefilterSpecular",
                "Plugins/WorldFX/Atmosphere/Private/Shaders/KAtmosphereIblPrefilterBody.glsl")
    at_ibl_prog("Atmosphere.Ibl.DiffuseSh",
                "Plugins/WorldFX/Atmosphere/Private/Shaders/KAtmosphereIblDiffuseShBody.glsl")

    # ── 5. PostProcess (11 programs) ──
    pp_blk = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/PostProcessBlock.generated.h")
    pp_ups = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/UpsamplePush.generated.h")
    pp_hist = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/HistogramBuffer.generated.h")
    pp_exp = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/ExposureBuffer.generated.h")
    pp_expr = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/ExposureReadBuffer.generated.h")
    pp_taa = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/TaaBlock.generated.h")
    pp_tsr = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/TsrBlock.generated.h")
    pp_lens = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/LensBlock.generated.h")
    # WAVE 2C: the three new generated blocks.
    pp_bloom_adv = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/BloomAdvancedBlock.generated.h")
    pp_exp_adv = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/ExposureAdvancedBlock.generated.h")
    pp_color_grading = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/ColorGradingBlock.generated.h")

    pp_frame_glsl = splice_blocks(
        glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessGlsl.glsl"),
        [(pp_blk, "0")],
    )
    pp_down13 = glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KDownsample13Glsl.glsl")
    pp_up9 = glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KUpsampleTentGlsl.glsl")
    pp_taa_math = glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KTaaMathGlsl.glsl")
    pp_tsr_glsl = glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessTsrGlsl.glsl")
    pp_lens_glsl = glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessLensGlsl.glsl")

    # The CONSUMER prefix, in `PostProcessDetail::JoinParts` order:
    #   [Preamble "#version 450\n"] [KPostProcessMathGlsl] [snippet head] [PostProcessBlock] [snippet tail]
    # `KPostProcessGlsl` is a SNIPPET: its tone curves (`PostProcessToneMap`, `PostProcessLuminance`,
    # `PostProcessAces`, `PostProcessLinearToSrgb`) live in `KPostProcessMathGlsl`, which is BINDING-FREE
    # and therefore always in front of the frame snippet. A stage that prepends only the snippet fails at
    # the first call site with `no matching overloaded function found`, not with a different shader.
    pp_consumer_prefix = pp_math + pp_frame_glsl
    # The three Bloom kernels additionally call the 13-tap downsample and the tent upsample, so both
    # helpers are parts of their own -- in the order `KBloom*ProgramParts` lists them (downsample first).
    pp_bloom_prefix = pp_consumer_prefix + pp_down13 + pp_up9

    programs.append((
        "PostProcess.BloomPrefilter",
        STAGE_COMPUTE,
        "#version 450\n" + pp_bloom_prefix + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomPrefilterBody.glsl"),
    ))
    programs.append((
        "PostProcess.BloomDownsample",
        STAGE_COMPUTE,
        "#version 450\n" + pp_bloom_prefix + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomDownsampleBody.glsl"),
    ))
    programs.append((
        "PostProcess.BloomUpsample",
        STAGE_COMPUTE,
        "#version 450\n" + pp_bloom_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomUpsampleBody.glsl"),
            [(pp_ups, None)],
        ),
    ))
    programs.append((
        "PostProcess.Histogram",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KHistogramBody.glsl"),
            [(pp_hist, None)],
        ),
    ))
    programs.append((
        "PostProcess.ExposureAdapt",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KExposureAdaptBody.glsl"),
            [(pp_hist, None), (pp_exp, None)],
        ),
    ))
    programs.append((
        "PostProcess.Fullscreen.Vertex",
        STAGE_VERTEX,
        "#version 450\n" + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KFullscreenVertexBody.glsl"),
    ))
    programs.append((
        "PostProcess.ToneMap.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KToneMapFragmentBody.glsl"),
            [(pp_bloom_adv, None), (pp_expr, None)],
        ),
    ))
    programs.append((
        "PostProcess.FXAA.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + pp_consumer_prefix + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KFxaaFragmentBody.glsl"),
    ))
    # The two resolves DELIBERATELY omit `KPostProcessGlsl`: their uniform block is their own (`binding 0`),
    # so the frozen post-process block would be a redeclaration of `uPost` (see `KTaaProgramParts`).
    programs.append((
        "PostProcess.Taa",
        STAGE_COMPUTE,
        "#version 450\n" + pp_taa_math + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KTaaComputeBody.glsl"),
            [(pp_taa, "0")],
        ),
    ))
    programs.append((
        "PostProcess.Tsr",
        STAGE_COMPUTE,
        "#version 450\n" + pp_math + pp_taa_math + pp_tsr_glsl + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KTsrComputeBody.glsl"),
            [(pp_tsr, "0")],
        ),
    ))
    programs.append((
        "PostProcess.Lens",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + pp_lens_glsl + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KLensComputeBody.glsl"),
            [(pp_lens, "0")],
        ),
    ))

    # ── 6. GpuScene sorted forward translucency / Single Layer Water ──
    tl_frame = blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/TranslucentFrame.generated.h")
    tl_item = blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/TranslucentItem.generated.h")
    tl_vertex = blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/TranslucentVertex.generated.h")
    tl_work = blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/TranslucentWork.generated.h")
    tl_copy_work = blk("Plugins/Rendering/GpuScene/GeneratedUboLayout/TranslucentCopyWork.generated.h")

    def tl_part(rel: str) -> str:
        version, _, body = glsl(rel).partition("\n")
        if version != "#version 450":
            raise RuntimeError(f"{rel}: incompatible GLSL version")
        return body

    programs.append((
        "GpuScene.Translucent.Copy",
        STAGE_COMPUTE,
        "#version 450\n" + splice_blocks(
            tl_part("Plugins/Rendering/GpuScene/Private/Shaders/KTranslucentCopyGlsl.glsl"),
            [(tl_copy_work, None)]),
    ))
    programs.append((
        "GpuScene.Translucent.Vert",
        STAGE_VERTEX,
        "#version 450\n" + splice_blocks(
            tl_part("Plugins/Rendering/GpuScene/Private/Shaders/KTranslucentVertGlsl.glsl"),
            [(tl_frame, None), (tl_vertex, None)]),
    ))
    programs.append((
        "GpuScene.Translucent.Frag",
        STAGE_FRAGMENT,
        "#version 450\n" + splice_blocks(
            tl_part("Plugins/Rendering/GpuScene/Private/Shaders/KTranslucentFragGlsl.glsl"),
            [(tl_frame, None), (tl_item, None), (tl_work, None)]),
    ))
    # ── WAVE 2C: the physically-based Bloom, the UE 5.6 exposure and the ACES 32^3 LUT ──
    programs.append((
        "PostProcess.BloomPrefilterPhysical",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomPrefilterPhysicalBody.glsl"),
            [(pp_bloom_adv, None), (pp_expr, None)],
        ),
    ))
    programs.append((
        "PostProcess.BloomUpsamplePhysical",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + pp_up9 + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomUpsamplePhysicalBody.glsl"),
            [(pp_bloom_adv, None)],
        ),
    ))
    programs.append((
        "PostProcess.HistogramUe",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KHistogramUeBody.glsl"),
            [(pp_exp_adv, None), (pp_hist, None)],
        ),
    ))
    programs.append((
        "PostProcess.ExposureAdaptUe",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KExposureAdaptUeBody.glsl"),
            [(pp_exp_adv, None), (pp_hist, None), (pp_exp, None)],
        ),
    ))
    programs.append((
        "PostProcess.CombineLut",
        STAGE_COMPUTE,
        "#version 450\n" + pp_math + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KCombineLutBody.glsl"),
            [(pp_color_grading, "0")],
        ),
    ))
    programs.append((
        "PostProcess.ToneMapLut.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KToneMapLutFragmentBody.glsl"),
            [(pp_bloom_adv, None), (pp_expr, None)],
        ),
    ))
    # ── VirtualTexture (2 programs) ──
    rvt = "Plugins/Rendering/VirtualTexture"
    def rvt_part(rel: str, blocks: list[str]) -> str:
        source = glsl(f"{rvt}/{rel}")
        version, _, body = source.partition("\n")
        if version != "#version 450":
            raise RuntimeError(f"{rel}: incompatible GLSL version")
        return splice_blocks(body, [
            (blk(f"{rvt}/GeneratedUboLayout/{block}.generated.h"), None)
            for block in blocks
        ])
    programs.append((
        "VirtualTexture.BakePage", STAGE_COMPUTE,
        "#version 450\n" + rvt_part("Private/Shaders/KRvtBakePageCompute.glsl",
            ["RvtBakeParams", "RvtHeightmap", "RvtWeightmap", "RvtLayerParams"]),
    ))
    programs.append((
        "VirtualTexture.SampleAndFeedback", STAGE_COMPUTE,
        "#version 450\n" + rvt_part("Private/Shaders/KRvtSampleFeedbackCompute.glsl",
            ["RvtSampleParams", "RvtPageTable", "RvtQueries", "RvtOutputs", "RvtFeedback"]),
    ))

    return programs


def write_mhsl(
    out_path: Path,
    shader_revision: int,
    toolchain_digest64: int,
    compiler_abi: int,
    per_platform: dict[int, tuple[list[tuple[int, int, int, tuple[int, int]]], dict[tuple[int, int], tuple[int, bytes]]]],
) -> None:
    platforms = sorted(per_platform.keys())
    platform_count = len(platforms)

    # First pass: compute exact offsets
    cursor = MHSL_HEADER_BYTES + MHSL_SECTION_BYTES * platform_count
    sections_meta = []
    for plat in platforms:
        catalog_rows, blobs_map = per_platform[plat]
        # Sort catalog strictly by (IdHash, Stage, DefinesHash)
        catalog_sorted = sorted(catalog_rows, key=lambda r: (r[0], r[1], r[2]))
        # Sort blobs strictly by Key (High, Low)
        blobs_sorted = sorted(blobs_map.items(), key=lambda kv: kv[0])

        catalog_offset = cursor
        cursor += len(catalog_sorted) * MHSL_CATALOG_ENTRY_BYTES
        entries_offset = cursor
        cursor += len(blobs_sorted) * MHSL_BLOB_ENTRY_BYTES
        blob_offset = cursor

        blob_entries = []
        blob_payload = bytearray()
        for key, (stage, spv_bytes) in blobs_sorted:
            b_off = blob_offset + len(blob_payload)
            blob_entries.append((key, b_off, len(spv_bytes), PROGRAM_TYPE_BUILTIN, stage))
            blob_payload.extend(spv_bytes)

        blob_bytes = len(blob_payload)
        cursor += blob_bytes
        sections_meta.append({
            "platform": plat,
            "catalog_sorted": catalog_sorted,
            "blob_entries": blob_entries,
            "blob_payload": bytes(blob_payload),
            "catalog_offset": catalog_offset,
            "entries_offset": entries_offset,
            "blob_offset": blob_offset,
            "blob_bytes": blob_bytes,
        })

    total_bytes = cursor
    image = bytearray(total_bytes)

    # Write the header. `HeaderHash64` (offset 36) is EXCLUDED from its own digest, exactly like
    # `ShaderLibraryDetail::Hash64Excluding(header, 36u)` on the reader side:
    #     offset 0  Magic u32           offset 28 CompilerAbi u32
    #     offset 4  Version u16         offset 32 Flags u32
    #     offset 6  HeaderBytes u16     offset 36 HeaderHash64 u64   <-- excluded
    #     offset 8  PlatformCount u32   offset 44 TotalBytes u64
    #     offset 12 ShaderRevision u64  offset 52 Reserved[12]
    #     offset 20 ToolchainDigest64 u64
    # so the two hashed runs are [0..36) and [44..64) -- NOT [0..32)+[40..64), which would hash four bytes
    # of `HeaderHash64` itself and never match.
    struct.pack_into(
        "<IHHIQQIIQQ12s",
        image,
        0,
        MHSL_MAGIC,
        MHSL_VERSION,
        MHSL_HEADER_BYTES,
        platform_count,
        shader_revision,
        toolchain_digest64,
        compiler_abi,
        0,
        0,  # HeaderHash64 placeholder (offset 36, written below)
        total_bytes,
        b"\x00" * 12,
    )
    h_hdr = hashlib.sha256()
    h_hdr.update(image[0:36])
    h_hdr.update(image[44:64])
    header_hash64 = struct.unpack(">Q", h_hdr.digest()[:8])[0]
    struct.pack_into("<Q", image, 36, header_hash64)

    # Write each platform section + tables + blobs
    for idx, sec in enumerate(sections_meta):
        sec_off = MHSL_HEADER_BYTES + idx * MHSL_SECTION_BYTES
        # Write payload first so section hash can read it
        b_off = sec["blob_offset"]
        b_len = sec["blob_bytes"]
        image[b_off : b_off + b_len] = sec["blob_payload"]

        # Write catalog entries (40 B each)
        c_off = sec["catalog_offset"]
        for id_hash, stage, def_hash, (kh, kl) in sec["catalog_sorted"]:
            struct.pack_into("<QQQQB7s", image, c_off, id_hash, def_hash, kh, kl, stage, b"\x00" * 7)
            c_off += MHSL_CATALOG_ENTRY_BYTES

        # Write blob entries (32 B each)
        e_off = sec["entries_offset"]
        for (kh, kl), byte_off, byte_size, ptype, stage in sec["blob_entries"]:
            struct.pack_into("<QQQIBB2s", image, e_off, kh, kl, byte_off, byte_size, ptype, stage, b"\x00" * 2)
            e_off += MHSL_BLOB_ENTRY_BYTES

        # Write 48 non-checksum bytes of section
        struct.pack_into(
            "<B7sIIQQQQ",
            image,
            sec_off,
            sec["platform"],
            b"\x00" * 7,
            len(sec["catalog_sorted"]),
            len(sec["blob_entries"]),
            sec["catalog_offset"],
            sec["entries_offset"],
            sec["blob_offset"],
            sec["blob_bytes"],
        )
        h_sec = hashlib.sha256()
        h_sec.update(image[sec_off : sec_off + 48])
        if b_len > 0:
            h_sec.update(image[b_off : b_off + b_len])
        sec_hash64 = struct.unpack(">Q", h_sec.digest()[:8])[0]
        struct.pack_into("<Q", image, sec_off + 48, sec_hash64)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = out_path.with_suffix(out_path.suffix + ".tmp")
    tmp_out.write_bytes(image)
    os.replace(tmp_out, out_path)


def main() -> int:
    parser = argparse.ArgumentParser(description="Offline Maho ShaderLibrary.bin packer")
    parser.add_argument("--src-root", required=True)
    parser.add_argument("--build-root", required=True)
    parser.add_argument("--revision-file", required=True)
    parser.add_argument("--glslang", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()

    src_root = Path(args.src_root)
    build_root = Path(args.build_root)
    rev_hex = Path(args.revision_file).read_text(encoding="ascii").strip()
    shader_revision = int(rev_hex, 16)

    # Toolchain digest from glslangValidator version text
    ver = subprocess.run([args.glslang, "--version"], capture_output=True, text=True, check=True)
    toolchain_digest64 = struct.unpack(">Q", hashlib.sha256(ver.stdout.encode("utf-8")).digest()[:8])[0]
    compiler_abi = 0x4D484F31  # 'MHO1' offline glslangValidator ABI

    programs = build_program_list(src_root, build_root)
    empty_def_hash = compute_defines_hash64([])

    per_platform = {}
    with tempfile.TemporaryDirectory(prefix="maho_spv_") as td:
        tmp_dir = Path(td)
        for plat in (PLATFORM_VULKAN11, PLATFORM_VULKAN12):
            catalog_rows = []
            blobs_map = {}
            for pid, stage, src in programs:
                spv = compile_glsl(args.glslang, src, stage, plat, pid, tmp_dir)
                key = compute_program_key(stage, plat, compiler_abi, toolchain_digest64, src.encode("utf-8"))
                id_hash = compute_program_id_hash64(pid)
                catalog_rows.append((id_hash, stage, empty_def_hash, key))
                blobs_map[key] = (stage, spv)
            per_platform[plat] = (catalog_rows, blobs_map)

    out_path = Path(args.out)
    write_mhsl(out_path, shader_revision, toolchain_digest64, compiler_abi, per_platform)
    print(f"[MahoOfflineShaderPack] wrote {out_path} ({out_path.stat().st_size} bytes, {len(programs)} programs x 2 platforms, rev={rev_hex})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
